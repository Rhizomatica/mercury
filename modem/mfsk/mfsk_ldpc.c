/* Mercury MFSK LDPC — generic rate-ladder encoder + min-sum decoder.
 *
 * Copyright (C) 2022-2024 Fadi Jerji (original matrices/algorithm)
 * Copyright (C) 2026 Rhizomatica (C port)
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mfsk_ldpc.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <pthread.h>

/* --- encoder: systematic IRA (v1 cl_ldpc::encode) ----------------------- */
void mfsk_ldpc_encode(const mfsk_ldpc_code_t *c, const int *info, int *coded)
{
    int ew = c->cwidth - 1;
    for (int i = 0; i < c->K; i++)
        coded[i] = info[i] & 1;

    for (int i = 0; i < c->P; i++)
    {
        int p = 0;
        for (int j = 0; j < ew; j++)
        {
            int idx = c->Enc[i * ew + j];
            if (idx != -1) p ^= coded[idx];   /* refs earlier bits -> accumulator */
        }
        coded[c->K + i] = p & 1;
    }
}

/* --- min-sum belief-propagation decoder --------------------------------- */
#define MAXEDGE 17000   /* capacity in non-padding entries */
_Static_assert(MAXEDGE <= UINT16_MAX && MFSK_LDPC_MAXN <= UINT16_MAX, "LDPC indices fit");

/* Everything a decode writes: the code's Tanner graph (built on first use of
 * that code) and the edge messages.  Each decoder owns one -- they used to be
 * file statics shared by every caller, and two MFSK decoders running at once
 * (the call listener beside the payload decoder, or a monitor beside either)
 * overwrote each other's messages: 792 of 800 concurrent decodes of valid
 * codewords failed, against 0 of 400 one at a time. */
struct mfsk_ldpc_ws
{
    const mfsk_ldpc_code_t *code;      /* the code the graph below is for */
    uint16_t start[MFSK_LDPC_MAXN + 1]; /* edge range for each check */
    uint16_t ev[MAXEDGE];               /* edge -> variable */
    double m_vc[MAXEDGE], m_cv[MAXEDGE];
};

mfsk_ldpc_ws_t *mfsk_ldpc_ws_new(void) { return (mfsk_ldpc_ws_t *)calloc(1, sizeof(mfsk_ldpc_ws_t)); }
void mfsk_ldpc_ws_free(mfsk_ldpc_ws_t *ws) { free(ws); }

static int build_graph(mfsk_ldpc_ws_t *ws, const mfsk_ldpc_code_t *c)
{
    ws->code = NULL;
    if (c->N <= 0 || c->N > MFSK_LDPC_MAXN || c->P <= 0 || c->P > c->N ||
        c->K != c->N - c->P || c->cwidth <= 0 || c->cwidth > MAXEDGE)
        return 0;
    int ne = 0;
    for (int ch = 0; ch < c->P; ch++)
    {
        ws->start[ch] = (uint16_t)ne;
        for (int j = 0; j < c->cwidth; j++)
        {
            int v = c->C[ch * c->cwidth + j];
            if (v < 0) continue;
            if (ne == MAXEDGE || v >= c->N) return 0;
            ws->ev[ne++] = (uint16_t)v;
        }
    }
    ws->start[c->P] = (uint16_t)ne;
    ws->code = c;
    return 1;
}

static double clip_message(double x)
{
    if (x > 1e3) return 1e3;
    if (x < -1e3) return -1e3;
    return x;
}

static int decode(mfsk_ldpc_ws_t *ws, const mfsk_ldpc_code_t *c, const float *llr,
                  int *info_out, int max_iter, int final_limit)
{
    if (max_iter <= 0) return 0;
    if (ws->code != c && !build_graph(ws, c)) return 0;
    const double alpha = 0.75;
    const uint16_t *start = ws->start, *ev = ws->ev;
    const int ne = start[c->P];
    double *m_vc = ws->m_vc, *m_cv = ws->m_cv;
    /* Preserve the old per-variable accumulator's evaluation precision
     * even if each intermediate sum is now stored (notably on x87). */
    double_t total[MFSK_LDPC_MAXN];

    for (int e = 0; e < ne; e++) m_vc[e] = llr[ev[e]];

    int accepted = 0;
    for (int it = 0; it < max_iter; it++)
    {
        for (int v = 0; v < c->N; v++) total[v] = llr[v];
        for (int ch = 0; ch < c->P; ch++)
        {
            /* Normalized min-sum: all edges use one of two magnitudes. */
            int first = start[ch], end = start[ch + 1], neg = 0;
            double min1 = 1e300, min2 = 1e300;
            for (int e = first; e < end; e++)
            {
                double a = fabs(m_vc[e]);
                neg ^= m_vc[e] < 0;
                /* Insert the larger of a and the old minimum into
                 * second place, including ties for the minimum. */
                double larger = a < min1 ? min1 : a;
                min1 = a < min1 ? a : min1;
                min2 = larger < min2 ? larger : min2;
            }
            double scale = neg ? -alpha : alpha;
            double common = clip_message(scale * min1);
            double other = clip_message(scale * min2);
            for (int e = first; e < end; e++)
            {
                double v = fabs(m_vc[e]) <= min1 ? other : common;
                m_cv[e] = m_vc[e] < 0 ? -v : v;
                /* The inverted lists used to visit each variable's edges
                 * in this same check order. Do not update m_vc yet. */
                total[ev[e]] += m_cv[e];
            }
        }
        /* Never stop early on a partial result. Only the last iteration
         * can admit a near-codeword for the modem's separate CRC check. */
        int limit = it + 1 == max_iter ? final_limit : 0;
        int bad = 0;
        for (int ch = 0; ch < c->P; ch++)
        {
            int par = 0;
            for (int e = start[ch]; e < start[ch + 1]; e++)
                par ^= total[ev[e]] < 0;
            if (par && ++bad > limit) break;
        }
        accepted = bad <= limit;
        if (accepted || it + 1 == max_iter) break;
        for (int e = 0; e < ne; e++)
            m_vc[e] = clip_message(total[ev[e]] - m_cv[e]);
    }

    for (int i = 0; i < c->K; i++)
        info_out[i] = (total[i] < 0) ? 1 : 0;
    return accepted;
}

int mfsk_ldpc_decode_ws(mfsk_ldpc_ws_t *ws, const mfsk_ldpc_code_t *c, const float *llr,
                        int *info_out, int max_iter)
{
    return decode(ws, c, llr, info_out, max_iter, 0);
}

int mfsk_ldpc_candidate_ws(mfsk_ldpc_ws_t *ws, const mfsk_ldpc_code_t *c, const float *llr,
                           int *info_out, int max_iter)
{
    return decode(ws, c, llr, info_out, max_iter, c->P / 10);
}

/* For tools and tests: a workspace per calling thread, made on first use and
 * freed when the thread exits.  A long-lived decoder (the modem's) owns its
 * own instead. */
static pthread_key_t  ws_key;
static pthread_once_t ws_key_once = PTHREAD_ONCE_INIT;
static void ws_key_free(void *ws) { mfsk_ldpc_ws_free((mfsk_ldpc_ws_t *)ws); }
static void ws_key_make(void) { pthread_key_create(&ws_key, ws_key_free); }

int mfsk_ldpc_decode(const mfsk_ldpc_code_t *c, const float *llr,
                     int *info_out, int max_iter)
{
    pthread_once(&ws_key_once, ws_key_make);
    mfsk_ldpc_ws_t *ws = (mfsk_ldpc_ws_t *)pthread_getspecific(ws_key);
    if (!ws)
    {
        if (!(ws = mfsk_ldpc_ws_new())) return 0;
        pthread_setspecific(ws_key, ws);
    }
    return mfsk_ldpc_decode_ws(ws, c, llr, info_out, max_iter);
}
