/* rx_blanker -- impulse noise blanker for captured audio (rx_blanker.h).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "rx_blanker.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define B   RX_BLANKER_BLOCK
#define D   RX_BLANKER_DELAY
#define L   RX_BLANKER_HIST
#define LA  RX_BLANKER_LOOKAHEAD
#define ENV 3                    /* the envelope: max |x| within +-ENV samples */

/* median |x| of a Gaussian, in sigmas */
#define MEDIAN_ABS_SIGMA 0.6745f

/* The defaults; MERCURY_NB_* override them for the bench. */
#define K_SIGMA_DEFAULT  5.0f
#define K_LOW_DEFAULT    2.5f
#define JUMP_DEFAULT     2.0f
#define EXT_DEFAULT      48      /* 6 ms */

static float envf(const char *name, float dflt)
{
    const char *s = getenv(name);
    return (s && *s) ? (float)atof(s) : dflt;
}

rx_blanker_t *rx_blanker_new(bool on)
{
    if (!on) return NULL;
    rx_blanker_t *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->k_sigma  = envf("MERCURY_NB_K", K_SIGMA_DEFAULT);
    b->k_low    = envf("MERCURY_NB_KLOW", K_LOW_DEFAULT);
    b->jump     = envf("MERCURY_NB_JUMP", JUMP_DEFAULT);
    b->max_ext  = (int)envf("MERCURY_NB_EXT", EXT_DEFAULT);
    if (b->max_ext > D - (LA + 1) * B) b->max_ext = D - (LA + 1) * B;
    return b;
}

void rx_blanker_free(rx_blanker_t *b)
{
    free(b);
}

static int cmpf(const void *a, const void *c)
{
    float x = *(const float *)a, y = *(const float *)c;
    return (x > y) - (x < y);
}

static float median(float *v, int n)
{
    qsort(v, (size_t)n, sizeof *v, cmpf);
    return (n & 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

static inline float ax(const rx_blanker_t *b, uint64_t i)
{
    return fabsf((float)b->hist[i & (L - 1)]);
}

/* max |x| within +-ENV of i, over the samples received so far */
static float env_at(const rx_blanker_t *b, uint64_t i)
{
    float m = 0;
    for (int k = -ENV; k <= ENV; k++) {
        uint64_t j = i + (uint64_t)k;
        if (k < 0 && i < (uint64_t)-k) continue;
        if (j >= b->n) continue;
        float a = ax(b, j);
        if (a > m) m = a;
    }
    return m;
}

/* zero[]: 0 passes, 1 blanked (an impulse or its ring), FLUSHED from before
 * a flush (zero out, not counted as blanked). */
#define FLUSHED 2

static inline void mark(rx_blanker_t *b, uint64_t i)
{
    if (!b->zero[i & (L - 1)]) b->zero[i & (L - 1)] = 1;
}

/* Block j has come in, so block k = j - LA is judged: its floor, then its
 * impulses, each marked with the stretch around it that rings over the low
 * threshold.  Its LA successors are in by now, which is what tells a level
 * change (all raised) from an impulse's ring or a crash (fewer). */
static void block_done(rx_blanker_t *b, uint64_t j)
{
    float a[B];
    uint64_t sj = j * B;
    for (int i = 0; i < B; i++) a[i] = ax(b, sj + (uint64_t)i);
    b->med[j % (LA + 1)] = median(a, B);
    if (j < LA) return;
    uint64_t k = j - LA, s = k * B;
    float m = b->med[k % (LA + 1)];

    if (b->rcount == 0) {
        for (int i = 0; i < RX_BLANKER_RING; i++) b->ring[i] = m;
        b->rcount = RX_BLANKER_RING;
        b->ref = m;
    } else if (m > b->jump * b->ref) {
        float lvl = b->jump * b->ref;
        bool all = true;
        for (int q = 1; q <= LA; q++) all = all && b->med[(k + (uint64_t)q) % (LA + 1)] > lvl;
        if (all) {
            /* a level change: a frame starting, a fade coming up */
            b->level_blocks++;
            for (int i = 0; i < RX_BLANKER_RING; i++) b->ring[i] = m;
            b->rpos = 0;
            b->ref = m;
        }
        /* else a ring raised it: kept out of the floor */
    } else {
        b->ring[b->rpos] = m;
        b->rpos = (b->rpos + 1) % RX_BLANKER_RING;
        float t[RX_BLANKER_RING];
        memcpy(t, b->ring, sizeof t);
        b->ref = median(t, RX_BLANKER_RING);
    }
    float sigma = b->ref / MEDIAN_ABS_SIGMA;
    float hi = b->k_sigma * sigma, lo = b->k_low * sigma;
    if (hi < 1.0f) hi = 1.0f;
    if (lo < 1.0f) lo = 1.0f;

    uint64_t first_out = b->n > D ? b->n - D : 0;   /* not yet sent out */
    for (int i = 0; i < B; i++) {
        uint64_t c = s + (uint64_t)i;
        if (ax(b, c) <= hi) continue;
        if (c == 0 || !b->zero[(c - 1) & (L - 1)]) b->impulses++;
        mark(b, c);
        for (uint64_t q = c, e = 0; q > first_out && e < (uint64_t)b->max_ext; e++) {
            q--;
            if (env_at(b, q) <= lo) break;
            mark(b, q);
        }
        for (uint64_t q = c + 1, e = 0; q < b->n && e < (uint64_t)b->max_ext; q++, e++) {
            if (env_at(b, q) <= lo) break;
            mark(b, q);
        }
    }
}

void rx_blanker_process(rx_blanker_t *b, int16_t *x, int cnt)
{
    if (!b) return;
    for (int k = 0; k < cnt; k++) {
        uint64_t n = b->n;
        b->hist[n & (L - 1)] = x[k];
        b->zero[n & (L - 1)] = 0;
        b->n = n + 1;
        if (b->n % B == 0) block_done(b, b->n / B - 1);
        /* out goes the sample D behind */
        if (n >= D) {
            uint64_t o = n - D;
            uint8_t z = b->zero[o & (L - 1)];
            if (z) { x[k] = 0; if (z != FLUSHED) b->blanked++; }
            else x[k] = b->hist[o & (L - 1)];
        } else {
            x[k] = 0;
        }
    }
}

void rx_blanker_flush(rx_blanker_t *b)
{
    if (!b) return;
    /* Every sample not yet out: the last D in (fewer at the start). */
    uint64_t first_out = b->n > D ? b->n - D : 0;
    for (uint64_t i = first_out; i < b->n; i++)
        b->zero[i & (L - 1)] = FLUSHED;
}
