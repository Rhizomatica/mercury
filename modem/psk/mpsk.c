/* mpsk -- few-carrier differential QPSK rungs; see mpsk.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "mpsk.h"

#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freedv_api.h"                  /* freedv_gen_crc16 */
#include "ldpc_codes.h"
#include "mpdecode_core.h"
#include "ldpc_flat.h"
#include "kiss_fftr.h"

/* Three layouts (carriers, symbols, markers, pulse) at 100 baud: 3 wide
 * carriers with the one-symbol pulse, 6 and 8 narrower ones with the RRC.  Codes: rate ~1/2, sized to the data
 * cells: N = 2 x nc x (nsym - 1 - nmark). */
const mpsk_level_t mpsk_levels[] = {
    { "psk3", 3, { 900, 1500, 2100 }, 375, 12, 0, "H_IRA_2172_1080", 20.0 },
    { "psk6", 6, { 700, 1020, 1340, 1660, 1980, 2300 }, 354, 6, 2, "H_IRA_4164_2072", 20.0 },
    { "psk8", 8, { 702, 930, 1158, 1386, 1614, 1842, 2070, 2298 }, 351, 5, 2, "H_IRA_5520_2752", 20.0 },
    /* The short control frame: 14 bytes and the CRC in 1.42 s, rate 0.2.
     * Its 133 symbols score lower than a long frame's on the same S/N, so
     * its search takes a lower threshold: at 20 it found only 23 of 80
     * bursts at -4 dB on white noise, at 12 every one from -8, with 57
     * detections and no decode in 600 s of noise (each a 1.4 s decode
     * attempt).  24 markers a carrier (8 lost 1 dB at the 50 % point under
     * CCIR Poor). */
    { "pskc", 3, { 900, 1500, 2100 }, 133, 24, 0, "H_IRA_648_128", 12.0 },
};
const int mpsk_nlevels = (int)(sizeof(mpsk_levels) / sizeof(mpsk_levels[0]));

#define LPF_N   161                  /* 8 kHz decimating filter, delay 80 = 16 x DEC */

/* A PSK3 or PSKC retry follows one carrier at a time. Scratch stays off the
 * receiver thread's stack and is reused across carriers and frames. */
#define PHASES 16
#define TONE_N 1024
struct phase_lock {
    kiss_fft_cfg fft;
    kiss_fft_cpx in[TONE_N], out[3][TONE_N];
    double complex rot[3], step;
};

struct phase_retry {
    struct phase_lock *lock;
    double complex ref[PHASES], z[400];
    double power[401], obs[400][PHASES], forward[400][PHASES], prior[400][4];
    float post[];                             /* LDPC posterior, N bits       */
};

struct mpsk {
    int dbg_t; double dbg_chi;                /* last lock (debug)            */
    struct phase_retry *retry;
    const mpsk_level_t *lv;
    int lvi;
    struct LDPC ldpc;
    int N, K, nbytes;
    double complex ph[MPSK_MAXC][400];        /* scrambling phasor per symbol */
    unsigned char pil[MPSK_MAXC][400];        /* marker ("no change") symbols */
    int cell[MPSK_MAXC][400];                 /* data cell index, or -1       */
    int ncell;
    int *perm;                                /* coded-bit interleaver        */
    double *txp; int ntxp;                    /* TX pulse at 8 kHz            */
    double mf[160]; int nmf;                  /* matched filter at 1600 Hz    */
    double lpf[LPF_N];
    int st[MPSK_MAXC];                        /* TX stagger, 8 kHz samples    */
    int stmax;                                /* the largest, receiver samples */
    int flush;
    /* TX scratch, sized once: a frame's samples, its codeword, and the
     * clipping filter's spectrum and FFT plans */
    int ntx, nclip;
    unsigned char *tib, *tpb, *tcw;
    double *tacc; double complex *tbb;
    kiss_fftr_cfg clip_fw, clip_bw;
    kiss_fft_cpx *clip_H, *clip_X; float *clip_t;
    /* streaming receiver (mpsk_rx) */
    double complex nco[MPSK_MAXC], nrot[MPSK_MAXC];
    double complex u[MPSK_MAXC][2 * LPF_N];   /* mixed input, doubled ring    */
    double complex y[MPSK_MAXC][2 * 160];     /* decimated, doubled ring      */
    double complex *zr[MPSK_MAXC], *dr[MPSK_MAXC], *d4[MPSK_MAXC];
    double complex ref[MPSK_MAXC][400];
    int np, nd, upos, zmask;
    /* sample counts since the reset: 64 bits, as a 32-bit long (Windows)
     * would wrap after 75 h of audio and leave the receiver deaf */
    int64_t nin, ny, zn, nextT, bT;
    double best;
    float decoded_snr;
    float *llr; uint8_t *cw;
    uint16_t seed; int accept_plain, seeded;
};

/* Gray QPSK: v = 2 b0 + b1. */
static const double complex CST[4] = { 1.0, I, -I, -1.0 };

static uint32_t xs32(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return *s = x; }


/* The pulse at sps samples a symbol: a raised cosine one symbol long, or
 * the root raised cosine (roll-off 1) over +/- span symbols. */
static int pulse(int sps, int span, double *h)
{
    int n = 0;
    if (!span) {
        double t = sps / 2.0;
        for (int i = -sps / 2; i <= sps / 2; i++) {
            double x = i / t;
            h[n++] = i == 0 ? 1.0 : fabs(fabs((double)i) - t / 2.0) < 1e-9 ? 0.5
                   : sin(M_PI * x) * cos(M_PI * x) / (x * M_PI * (1.0 - 4.0 * x * x));
        }
    } else {
        double t = sps;
        int half = sps * span;
        for (int i = -half; i <= half; i++) {
            double x = i / t;
            h[n++] = i == 0 ? 4.0 / M_PI
                   : fabs(fabs((double)i) - t / 4.0) < 1e-9
                       ? (1.0 / sqrt(2.0)) * ((1.0 + 2.0 / M_PI) * sin(M_PI / 4.0) + (1.0 - 2.0 / M_PI) * cos(M_PI / 4.0))
                       : 4.0 * x * cos(2.0 * M_PI * x) / (M_PI * x * (1.0 - 16.0 * x * x));
        }
    }
    return n;
}


static void rx_free(mpsk_t *m);
static int  rx_alloc(mpsk_t *m);
static void tx_free(mpsk_t *m);
static int  tx_alloc(mpsk_t *m);

mpsk_t *mpsk_open(int level)
{
    if (level < 0 || level >= mpsk_nlevels) return NULL;
    mpsk_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->lvi = level;
    m->lv = &mpsk_levels[level];
    const mpsk_level_t *l = m->lv;
    if (l->nsym > 400 || l->nc > MPSK_MAXC) { free(m); return NULL; }
    int ci = -1;
    for (int i = 0; i < ldpc_codes_num(); i++)
        if (!strcmp(ldpc_codes[i].name, l->code)) ci = i;
    if (ci < 0) { free(m); return NULL; }
    ldpc_codes_setup(&m->ldpc, (char *)l->code);
    if (!ldpc_flat_attach(&m->ldpc)) { free(m); return NULL; }
    m->N = m->ldpc.CodeLength;
    m->K = m->N - m->ldpc.NumberParityBits;
    m->nbytes = m->K / 8;

    /* Scrambling, markers and data cells.  Markers evenly spread over
     * symbols 2..nsym-1, each carrier's offset by a share of the spacing. */
    for (int c = 0; c < l->nc; c++) {
        uint32_t s = 0x9E3779B9u ^ (uint32_t)(level * 131 + c * 7919 + 1);
        for (int k = 0; k < l->nsym; k++) {
            /* Sixteen phases, not four: the search's data term correlates the
             * fourth power of each product with that of the scrambling, and a
             * QPSK scrambling phase to the fourth is 1 -- the data term then
             * ignored the scrambling, scored any window mostly over the frame
             * about as high as the right one, and under CCIR Moderate psk8
             * locked 20-29 symbols early, 3 frames in 30 at +14 dB. */
            m->ph[c][k] = cexp(I * 2.0 * M_PI * (double)(xs32(&s) & 15) / 16.0);
            m->pil[c][k] = 0;
            m->cell[c][k] = -1;
        }
        for (int j = 0; j < l->nmark; j++) {
            int k = 2 + (int)(((j + 0.5 + (double)c / l->nc) * (l->nsym - 2)) / l->nmark);
            if (k >= l->nsym) k -= l->nsym - 2;
            m->pil[c][k] = 1;
        }
    }
    /* Data cells frequency first, so a carrier's fade spreads over the code. */
    m->ncell = 0;
    for (int k = 1; k < l->nsym; k++)
        for (int c = 0; c < l->nc; c++)
            if (!m->pil[c][k]) m->cell[c][k] = m->ncell++;
    if (2 * m->ncell != m->N) { mpsk_close(m); return NULL; }
    m->perm = malloc(sizeof(int) * (size_t)m->N);
    if (!m->perm) { mpsk_close(m); return NULL; }
    /* A fixed pseudo-random permutation.  An arithmetic one (i p mod N) put a
     * fade's run of symbols on a regular pattern of codeword positions, and
     * the repeat-accumulate code failed about one frame in twenty with 3 %
     * raw errors under CCIR Moderate, where frames with 7 % decoded. */
    for (int i = 0; i < m->N; i++) m->perm[i] = i;
    uint32_t ps = 0x2545F491u ^ (uint32_t)m->N;
    for (int i = m->N - 1; i > 0; i--) {
        int j = (int)(xs32(&ps) % (uint32_t)(i + 1));
        int t = m->perm[i]; m->perm[i] = m->perm[j]; m->perm[j] = t;
    }

    m->txp = malloc(sizeof(double) * (size_t)(2 * MPSK_SPS * (l->rrc_span ? l->rrc_span : 1) + 2));
    if (!m->txp) { mpsk_close(m); return NULL; }
    m->ntxp = pulse(MPSK_SPS, l->rrc_span, m->txp);
    m->nmf = pulse(MPSK_RSPS, l->rrc_span, m->mf);
    double sum = 0.0;
    for (int i = 0; i < m->nmf; i++) sum += m->mf[i];
    for (int i = 0; i < m->nmf; i++) m->mf[i] /= sum;
    m->flush = l->rrc_span ? 2 * l->rrc_span : 1;

    /* Decimating filter: half the carrier spacing (the closest pair). */
    double sp = 1e9;
    for (int c = 1; c < l->nc; c++) if (l->fc[c] - l->fc[c - 1] < sp) sp = l->fc[c] - l->fc[c - 1];
    double fcut = (l->nc > 1 ? sp / 2.0 : 300.0) / MPSK_FS;
    if (fcut * MPSK_FS > 350.0) fcut = 350.0 / MPSK_FS;
    double hs = 0.0;
    for (int i = 0; i < LPF_N; i++) {
        double n = i - (LPF_N - 1) / 2.0;
        double h = n == 0 ? 2.0 * fcut : sin(2.0 * M_PI * fcut * n) / (M_PI * n);
        h *= 0.54 - 0.46 * cos(2.0 * M_PI * i / (LPF_N - 1));
        m->lpf[i] = h;
        hs += h;
    }
    for (int i = 0; i < LPF_N; i++) m->lpf[i] /= hs;

    /* Staggered symbol clocks, which lower the peak of the sum: about a
     * third of a symbol apart for three carriers, else half a symbol on
     * every other one, in whole receiver samples. */
    for (int c = 0; c < l->nc; c++)
        m->st[c] = l->nc == 3 ? (int[]){ 0, 25, 55 }[c] : (c & 1) ? MPSK_SPS / 2 : 0;   /* multiples of DEC */
    m->stmax = 0;
    for (int c = 0; c < l->nc; c++) if (m->st[c] / MPSK_DEC > m->stmax) m->stmax = m->st[c] / MPSK_DEC;
    /* The search's references: marker products against the scrambling, the
     * data's fourth powers against its fourth power. */
    m->np = m->nd = 0;
    for (int c = 0; c < l->nc; c++)
        for (int k = 1; k < l->nsym; k++) {
            double complex q = m->ph[c][k] * conj(m->ph[c][k - 1]), q2 = q * q;
            m->ref[c][k] = m->pil[c][k] ? q : q2 * q2;
            if (m->pil[c][k]) m->np++; else m->nd++;
        }
    m->llr = malloc(sizeof(float) * (size_t)m->N);
    m->cw = malloc((size_t)m->N);
    if (!m->llr || !m->cw || tx_alloc(m) || rx_alloc(m)) { mpsk_close(m); return NULL; }
    int psk3 = !strcmp(l->name, "psk3");
    if (psk3 || !strcmp(l->name, "pskc")) {
        /* Optional: keep differential reception if memory is tight. */
        m->retry = malloc(sizeof(*m->retry) + sizeof(float) * (size_t)m->N);
        if (m->retry) {
            for (int j = 0; j < PHASES; j++)
                m->retry->ref[j] = cexp(-I * 2.0 * M_PI * j / PHASES);
            struct phase_lock *lock = psk3 ? malloc(sizeof(*lock)) : NULL;
            if (lock && !(lock->fft = kiss_fft_alloc(TONE_N, 0, NULL, NULL))) {
                free(lock);
                lock = NULL;
            }
            m->retry->lock = lock;
        }
    }
    mpsk_rx_reset(m);
    return m;
}

void mpsk_close(mpsk_t *m)
{
    if (!m) return;
    free(m->perm);
    free(m->txp);
    if (m->retry && m->retry->lock) {
        kiss_fft_free(m->retry->lock->fft);
        free(m->retry->lock);
    }
    free(m->retry);
    free(m->llr); free(m->cw);
    tx_free(m);
    rx_free(m);
    ldpc_flat_detach(&m->ldpc);
    free(m);
}

const mpsk_level_t *mpsk_level(const mpsk_t *m) { return m->lv; }
int mpsk_level_index(const char *name)
{
    for (int i = 0; i < mpsk_nlevels; i++) if (!strcmp(mpsk_levels[i].name, name)) return i;
    return -1;
}
int mpsk_frame_bytes(const mpsk_t *m) { return m->nbytes; }

int mpsk_tx_samples(const mpsk_t *m)
{
    return (MPSK_LEAD + m->lv->nsym + m->flush) * MPSK_SPS + m->ntxp + MPSK_SPS;
}

/* Peak reduction.  Normalised to its own peak, a frame of three carriers
 * goes out 3.8 dB under a steady carrier at the same peak.  Clipping it
 * CLIP_DB, then band-passing it to the carriers' band (which removes the
 * clipping's splatter and lets part of the peaks grow back), CLIP_ROUNDS
 * times, brings it to 1.4 dB under: 2.4 dB more power at the same peak, with
 * nothing above -80 dB outside 300-2700 Hz.  The receiver loses little of
 * it to the in-band distortion (psk3, 90 % delivered, carrier S/N: white
 * noise -0.7 -> -3.0 dB, CCIR Poor +4.0 -> +1.8).  The filter is the last
 * step, so the result is band-limited whatever the radio does with it. */
#define CLIP_DB      2.0
#define CLIP_ROUNDS  6
#define CLIP_TAPS    129             /* odd */
#define CLIP_MARGIN  400.0           /* Hz each side of the outer carriers */

/* The filter runs as a product of spectra: one FFT each way a round against
 * 129 multiplies a sample (8x less work), on a length that holds the whole
 * convolution, so nothing wraps.  Its spectrum and the plans are made once,
 * in mpsk_open: a frame is always ntx samples. */
static int tx_alloc(mpsk_t *m)
{
    const mpsk_level_t *l = m->lv;
    m->ntx = mpsk_tx_samples(m);
    int N = 1;
    while (N < m->ntx + CLIP_TAPS) N <<= 1;
    m->nclip = N;
    m->tib = malloc((size_t)m->K);
    m->tpb = malloc((size_t)(m->N - m->K));
    m->tcw = malloc((size_t)m->N);
    m->tacc = malloc(sizeof(double) * (size_t)m->ntx);
    m->tbb = malloc(sizeof(double complex) * (size_t)m->ntx);
    m->clip_fw = kiss_fftr_alloc(N, 0, NULL, NULL);
    m->clip_bw = kiss_fftr_alloc(N, 1, NULL, NULL);
    m->clip_t = calloc((size_t)N, sizeof(float));
    m->clip_X = malloc(sizeof(kiss_fft_cpx) * (size_t)(N / 2 + 1));
    m->clip_H = malloc(sizeof(kiss_fft_cpx) * (size_t)(N / 2 + 1));
    if (!m->tib || !m->tpb || !m->tcw || !m->tacc || !m->tbb ||
        !m->clip_fw || !m->clip_bw || !m->clip_t || !m->clip_X || !m->clip_H)
        return -1;
    const int hc = CLIP_TAPS / 2;
    double f1 = (l->fc[0] - CLIP_MARGIN) / MPSK_FS, f2 = (l->fc[l->nc - 1] + CLIP_MARGIN) / MPSK_FS;
    for (int i = 0; i < CLIP_TAPS; i++) {
        double t = i - hc, w = 0.54 - 0.46 * cos(2.0 * M_PI * i / (CLIP_TAPS - 1));
        double h = w * (t == 0 ? 2.0 * (f2 - f1)
                               : (sin(2.0 * M_PI * f2 * t) - sin(2.0 * M_PI * f1 * t)) / (M_PI * t));
        m->clip_t[i] = (float)(h / N);                  /* 1/N: the inverse is unscaled */
    }
    kiss_fftr(m->clip_fw, m->clip_t, m->clip_H);
    return 0;
}

static void tx_free(mpsk_t *m)
{
    free(m->tib); free(m->tpb); free(m->tcw); free(m->tacc); free(m->tbb);
    free(m->clip_t); free(m->clip_X); free(m->clip_H);
    kiss_fftr_free(m->clip_fw); kiss_fftr_free(m->clip_bw);
}

static void tx_clip(mpsk_t *m, double *x, int n)
{
    const int N = m->nclip, hc = CLIP_TAPS / 2;
    float *t = m->clip_t;
    kiss_fft_cpx *X = m->clip_X;
    const kiss_fft_cpx *H = m->clip_H;
    const double over = pow(10.0, CLIP_DB / 20.0);
    for (int r = 0; r < CLIP_ROUNDS; r++) {
        double pk = 0.0;
        for (int i = 0; i < n; i++) if (fabs(x[i]) > pk) pk = fabs(x[i]);
        if (pk <= 0.0) break;
        double lim = pk / over;                    /* the peak, CLIP_DB down */
        for (int i = 0; i < n; i++) t[i] = (float)(x[i] > lim ? lim : x[i] < -lim ? -lim : x[i]);
        for (int i = n; i < N; i++) t[i] = 0.0f;
        kiss_fftr(m->clip_fw, t, X);
        for (int k = 0; k <= N / 2; k++) {
            kiss_fft_cpx a = X[k], b = H[k];
            X[k].r = a.r * b.r - a.i * b.i;
            X[k].i = a.r * b.i + a.i * b.r;
        }
        kiss_fftri(m->clip_bw, X, t);
        for (int i = 0; i < n; i++) x[i] = t[i + hc];       /* the filter's delay */
    }
}

int mpsk_modulate(mpsk_t *m, uint8_t *frame, int16_t *out, double peak)
{
    uint16_t crc = freedv_gen_crc16(frame, m->nbytes - 2);
    frame[m->nbytes - 2] = (uint8_t)(crc >> 8);
    frame[m->nbytes - 1] = (uint8_t)crc;
    return mpsk_modulate_raw(m, frame, out, peak);
}

int mpsk_modulate_raw(mpsk_t *m, const uint8_t *frame, int16_t *out, double peak)
{
    const mpsk_level_t *l = m->lv;
    unsigned char *ib = m->tib, *pb = m->tpb, *cw = m->tcw;
    for (int i = 0; i < m->K; i++) ib[i] = (frame[i >> 3] >> (7 - (i & 7))) & 1;
    encode(&m->ldpc, ib, pb);
    memcpy(cw, ib, (size_t)m->K);
    memcpy(cw + m->K, pb, (size_t)(m->N - m->K));

    int n = m->ntx;
    double *acc = m->tacc;
    double complex *bb = m->tbb;
    memset(acc, 0, sizeof(double) * (size_t)n);
    uint32_t s = 0xC0FFEEu ^ (uint32_t)m->lvi;
    for (int c = 0; c < l->nc; c++) {
        memset(bb, 0, sizeof(double complex) * (size_t)n);
        int nsy = MPSK_LEAD + l->nsym;
        double complex d = CST[xs32(&s) & 3];
        for (int i = 0; i < nsy; i++) {
            double complex x;
            if (i < MPSK_LEAD) {
                x = CST[xs32(&s) & 3];
            } else {
                int k = i - MPSK_LEAD;
                if (k == 0) d = CST[xs32(&s) & 3];
                else if (!m->pil[c][k]) {
                    int j = m->cell[c][k];
                    d *= CST[2 * cw[m->perm[2 * j]] + cw[m->perm[2 * j + 1]]];
                }
                x = d * conj(m->ph[c][k]);
            }
            int base = m->st[c] + i * MPSK_SPS;
            for (int t = 0; t < m->ntxp; t++) bb[base + t] += x * m->txp[t];
        }
        double w = 2.0 * M_PI * l->fc[c] / MPSK_FS;
        for (int i = 0; i < n; i++) acc[i] += creal(bb[i] * cexp(I * w * i));
    }
    tx_clip(m, acc, n);
    double pk = 0.0;
    for (int i = 0; i < n; i++) if (fabs(acc[i]) > pk) pk = fabs(acc[i]);
    double g = pk > 0 ? peak / pk : 0.0;
    for (int i = 0; i < n; i++) out[i] = (int16_t)lrint(acc[i] * g);
    return n;
}

/* The receiver streams.  Each carrier is mixed down once per input sample,
 * low-pass filtered and decimated to 1600 Hz (16 samples a symbol), matched
 * filtered, and kept in a ring (z) with its differential products (df) and
 * their fourth powers (d4).  The frame search scores one new start position
 * per receiver sample: chi(T) = |A|^2/np + |B|^2/nd, A the markers' products
 * against the scrambling, B the data's fourth powers against its fourth
 * power.  A start whose score passes the level's chi_min and is not beaten for two symbols
 * is decoded (and one sample either side, for timing). PSK3 also tries
 * weaker scores with a common frequency peak; see phase_lock. */
#define RX_LAG   (2 * MPSK_RSPS)

static double complex unitc(double complex v) { double a = cabs(v); return a > 1e-30 ? v / a : 0; }

/* Transpose just the two search histories. A hypothesis always reads
 * one sample phase per carrier, so its symbols are now adjacent.
 * The sample ring and samples per symbol are both powers of two. */
_Static_assert((MPSK_RSPS & (MPSK_RSPS - 1)) == 0, "power-of-two symbol period");
static inline int search_index(const mpsk_t *m, int64_t sample)
{
    unsigned slot = (unsigned)(sample & m->zmask);
    unsigned symbols = (m->zmask + 1) / MPSK_RSPS;
    return (int)((slot % MPSK_RSPS) * symbols + slot / MPSK_RSPS);
}

static void rx_free(mpsk_t *m)
{
    for (int c = 0; c < MPSK_MAXC; c++) {
        free(m->zr[c]); free(m->dr[c]); free(m->d4[c]);
        m->zr[c] = m->dr[c] = m->d4[c] = NULL;
    }
}

static int rx_alloc(mpsk_t *m)
{
    const mpsk_level_t *l = m->lv;
    int need = (l->nsym + 4) * MPSK_RSPS + m->stmax + 2 * RX_LAG + 8, sz = 1;
    while (sz < need) sz <<= 1;
    m->zmask = sz - 1;
    for (int c = 0; c < l->nc; c++) {
        m->zr[c] = calloc((size_t)sz, sizeof(double complex));
        m->dr[c] = calloc((size_t)sz, sizeof(double complex));
        m->d4[c] = calloc((size_t)sz, sizeof(double complex));
        if (!m->zr[c] || !m->dr[c] || !m->d4[c]) return -1;
    }
    return 0;
}

void mpsk_rx_reset(mpsk_t *m)
{
    const mpsk_level_t *l = m->lv;
    for (int c = 0; c < l->nc; c++) {
        m->nco[c] = 1.0;
        m->nrot[c] = cexp(-I * 2.0 * M_PI * l->fc[c] / MPSK_FS);
        memset(m->u[c], 0, sizeof(m->u[c]));
        memset(m->y[c], 0, sizeof(m->y[c]));
    }
    m->nin = 0; m->ny = 0; m->zn = 0;
    m->upos = 0;
    m->nextT = MPSK_RSPS; m->best = -1.0; m->bT = -1;
}

#define ZI(a, c, i) (m->a[c][(i) & m->zmask])

static double tone_power(const struct phase_lock *p, int i)
{
    double sum = 0;
    for (int c = 0; c < 3; c++) {
        kiss_fft_cpx z = p->out[c][i];
        sum += z.r * z.r + z.i * z.i;
    }
    return sum;
}

/* A steady PSK3 path has one common residual frequency after the marker
 * correction. Unscramble and raise to the fourth power to remove the
 * QPSK symbols. Bound the weight of loud symbols and downweight nulls.
 * The carriers can have unrelated phases, so add powers, not voltages. */
static int phase_lock(mpsk_t *m, int64_t T, double complex r, double g)
{
    struct phase_lock *p = m->retry->lock;
    if (!p) return 0;
    const int n = m->lv->nsym;
    double energy[3] = {0};
    for (int c = 0; c < 3; c++) {
        int64_t start = T + m->st[c] / MPSK_DEC;
        double complex rot = 1.0 / sqrt(g);
        for (int k = 0; k < n; k++) {
            double complex z = ZI(zr, c, start + (int64_t)k * MPSK_RSPS) * m->ph[c][k] * rot;
            double complex q = z * z / (creal(z * conj(z)) + 0.5);
            q *= q;
            energy[c] += creal(q * conj(q));
            p->in[k].r = (float)creal(q);
            p->in[k].i = (float)cimag(q);
            rot *= r;
        }
        memset(&p->in[n], 0, (TONE_N - n) * sizeof(*p->in));
        kiss_fft(p->fft, p->in, p->out[c]);
    }
    double peak = 0;
    int bin = 0;
    for (int i = 0; i < TONE_N; i++) {
        double power = tone_power(p, i);
        if (power > peak) { peak = power; bin = i; }
    }
    /* Compare the peak with the mean bin power (Parseval). */
    if (3 * peak <= 23 * (energy[0] + energy[1] + energy[2])) return 0;
    /* A narrow interferer in one channel can also make a peak. Look
     * for evidence of the same shift on at least two carriers. */
    int support = 0;
    for (int c = 0; c < 3; c++) {
        kiss_fft_cpx z = p->out[c][bin];
        double power = z.r * z.r + z.i * z.i;
        if (power > 3.0 * energy[c] && power > 0.1 * peak) support++;
    }
    if (support < 2) return 0;
    double left = tone_power(p, (bin + TONE_N - 1) % TONE_N);
    double right = tone_power(p, (bin + 1) % TONE_N);
    double offset = 0.5 * (right - left) / (2 * peak - left - right + 1e-12);
    double step = 2.0 * M_PI / (4 * TONE_N);
    int signed_bin = bin < TONE_N / 2 ? bin : bin - TONE_N;
    p->step = cexp(-I * step * (signed_bin + offset));
    /* The FFT measures phase at the integer bin. Refer the interpolated
     * frequency to the same phase at the centre of the frame. A constant
     * quarter-turn ambiguity cancels in the differential steps. */
    for (int c = 0; c < 3; c++) {
        kiss_fft_cpx z = p->out[c][bin];
        double angle = 0.25 * atan2(z.i, z.r) - offset * step * (n - 1) * 0.5;
        p->rot[c] = cexp(-I * angle);
    }
    return 1;
}

/* The differential products see two noisy observations per decision.
 * On a failed PSK3 or PSKC word, use the whole sequence instead. Remove the
 * frequency offset from the markers; estimate the slowly fading amplitude
 * over eleven symbols. The observation likelihood is relative to the
 * best possible phase, with a floor so an outlier cannot kill every path. */
static void phase_observations(mpsk_t *m, int c, int64_t T, double complex r, double g,
                               double s2, int locked)
{
    struct phase_retry *p = m->retry;
    int n = m->lv->nsym;
    int64_t start = T + m->st[c] / MPSK_DEC;
    double complex rot = 1.0 / sqrt(g);
    if (locked) { rot *= p->lock->rot[c]; r *= p->lock->step; }
    p->power[0] = 0;
    for (int k = 0; k < n; k++) {
        p->z[k] = ZI(zr, c, start + (int64_t)k * MPSK_RSPS) * m->ph[c][k] * rot;
        rot *= r;
        p->power[k + 1] = p->power[k] + creal(p->z[k] * conj(p->z[k]));
    }
    for (int k = 0; k < n; k++) {
        int lo = k < 5 ? 0 : k - 5, hi = k + 6 > n ? n : k + 6;
        if (locked) { lo = 0; hi = n; }
        double amp = sqrt(fmax(0.01, (p->power[hi] - p->power[lo]) / (hi - lo) - s2));
        double peak = cabs(p->z[k]);
        for (int j = 0; j < PHASES; j++) {
            if (locked && j % (PHASES / 4)) { p->obs[k][j] = 0; continue; }
            double dot = creal(p->z[k] * p->ref[j]);
            p->obs[k][j] = exp(fmax(-40.0, 2.0 * amp * (dot - peak) / s2));
        }
    }
}

/* Phase can drift a bin either way between symbols, in addition to
 * the differential QPSK step. Both recursions normalise at each step. */
static void phase_spread(double *out, const double *in)
{
    for (int j = 0; j < PHASES; j++)
        out[j] = in[j] + 0.11 * (in[(j + 1) % PHASES] + in[(j + PHASES - 1) % PHASES]);
}

static double clip_llr(double x) { return fmin(5.0, fmax(-5.0, x)); }

/* Forward-backward (BCJR) on the carrier's phase. Feed back only the
 * LDPC decoder's extrinsic information, damped and clipped: its input
 * already came from these observations. A marker permits only step 0. */
static void phase_llrs(mpsk_t *m, int c)
{
    static const int step[4] = { 0, PHASES / 4, 3 * PHASES / 4, PHASES / 2 };  /* CST */
    struct phase_retry *p = m->retry;
    int n = m->lv->nsym;
    double a[PHASES], back[PHASES];
    for (int j = 0; j < PHASES; j++) p->forward[0][j] = p->obs[0][j];
    for (int k = 1; k < n; k++) {
        int cell = m->cell[c][k];
        double *q = p->prior[k];
        q[0] = 1.0;
        q[1] = q[2] = 0.0;
        if (cell >= 0) {
            int i = m->perm[2 * cell], h = m->perm[2 * cell + 1];
            q[1] = exp(-clip_llr(0.8 * (p->post[h] - m->llr[h])));
            q[2] = exp(-clip_llr(0.8 * (p->post[i] - m->llr[i])));
        }
        q[3] = q[1] * q[2];
        phase_spread(a, p->forward[k - 1]);
        double sum = 0.0;
        for (int j = 0; j < PHASES; j++) {
            double w = 0.0;
            for (int v = 0; v < 4; v++) w += a[(j + PHASES - step[v]) % PHASES] * q[v];
            p->forward[k][j] = p->obs[k][j] * w;
            sum += p->forward[k][j];
        }
        for (int j = 0; j < PHASES; j++) p->forward[k][j] /= sum;
    }

    for (int j = 0; j < PHASES; j++) back[j] = 1.0;
    for (int k = n - 1; k >= 1; k--) {
        const double *q = p->prior[k];
        for (int j = 0; j < PHASES; j++) back[j] *= p->obs[k][j];
        phase_spread(a, back);
        double d[4] = {0}, sum = 0.0;
        for (int j = 0; j < PHASES; j++) {
            double w = 0.0;
            for (int v = 0; v < 4; v++) {
                double b = a[(j + step[v]) % PHASES];
                d[v] += p->forward[k - 1][j] * b;
                w += b * q[v];
            }
            back[j] = w;
            sum += w;
        }
        for (int j = 0; j < PHASES; j++) back[j] /= sum;
        int cell = m->cell[c][k];
        if (cell < 0) continue;
        /* Marginalise over the other bit, excluding the bit's own prior. */
        double l0 = log((d[0] + q[1] * d[1]) / (d[2] + q[1] * d[3]));
        double l1 = log((d[0] + q[2] * d[2]) / (d[1] + q[2] * d[3]));
        m->llr[m->perm[2 * cell]]     = (float)clip_llr(l0);
        m->llr[m->perm[2 * cell + 1]] = (float)clip_llr(l1);
    }
}

/* Decode the frame starting at z index T.  1 with frame[] filled and its CRC
 * good (seeded or, if allowed, plain). */
static int decode_at(mpsk_t *m, int64_t T, uint8_t *frame, float *snr_db, int weak, int allow_lock)
{
    const mpsk_level_t *l = m->lv;
    const int R = MPSK_RSPS;
    double complex acc = 0;
    static __thread double complex ds[MPSK_MAXC][400];
    static __thread double pw[MPSK_MAXC][400];            /* |z|^2 of each symbol      */
    for (int c = 0; c < l->nc; c++) {
        int64_t b0 = T + m->st[c] / MPSK_DEC;
        pw[c][0] = creal(ZI(zr, c, b0) * conj(ZI(zr, c, b0)));
        for (int k = 1; k < l->nsym; k++) {
            double complex a = ZI(zr, c, b0 + (int64_t)k * R) * m->ph[c][k];
            double complex b = ZI(zr, c, b0 + (int64_t)(k - 1) * R) * m->ph[c][k - 1];
            ds[c][k] = a * conj(b);
            pw[c][k] = creal(a * conj(a));
            if (m->pil[c][k]) acc += unitc(ds[c][k]);
        }
    }
    double complex r = unitc(conj(acc));
    double g = 0.0; int ng = 0;
    for (int c = 0; c < l->nc; c++) for (int k = 1; k < l->nsym; k++) { ds[c][k] *= r; g += cabs(ds[c][k]); ng++; }
    g = g / ng + 1e-30;
    if (weak && !phase_lock(m, T, r, g)) return 0;
    /* Soft bits for differential detection through a fade.  A product
     * z_k z*_(k-1) carries the signal |h|^2 and noise whose variance is
     * s2 (|z_k|^2 + |z_(k-1)|^2): each symbol's noise times the other
     * symbol.  So each product gets its own noise, and is compared with
     * the constellation at its own amplitude sqrt(|z_k|^2 |z_(k-1)|^2).
     * s2 comes from the markers: the part of their products across the
     * expected phase is noise alone, half of its variance.  One noise for
     * the whole frame (with the constellation at unit size) left strong
     * symbols overconfident and failed frames with 3 % raw errors under
     * CCIR Moderate; the phase-only deviation from |d| gave half the
     * noise on white noise, and the soft bits were twice too confident. */
    for (int c = 0; c < l->nc; c++)
        for (int k = 0; k < l->nsym; k++) { if (k) ds[c][k] /= g; pw[c][k] /= g; }
    int nm = 0;
    double s2 = 0.0;
    for (int c = 0; c < l->nc; c++)
        for (int k = 1; k < l->nsym; k++)
            if (m->pil[c][k]) {
                double q = cimag(ds[c][k]), e = pw[c][k] + pw[c][k - 1];
                if (e > 1e-9) { s2 += 2.0 * q * q / e; nm++; }
            }
    s2 = nm ? s2 / nm : 1.0;
    if (s2 < 1e-4) s2 = 1e-4;
    if (snr_db) *snr_db = (float)(10.0 * log10(1.0 / s2));
    float *llr = m->llr;
    /* Soft bits clipped at 5: a few confidently wrong bits (3-5 of 4164)
     * sank frames with 0.5 % raw errors that decode clipped (psk6, AWGN:
     * 35/40 at +11 dB unclipped, 40/40 from +9 clipped; 3-5 alike). */
    for (int c = 0; c < l->nc; c++)
        for (int k = 1; k < l->nsym; k++) {
            int j = m->cell[c][k];
            if (j < 0) continue;
            double nvk = s2 * (pw[c][k] + pw[c][k - 1]) + 1e-9;
            double amp = sqrt(pw[c][k] * pw[c][k - 1]);
            double dv[4];
            for (int v = 0; v < 4; v++) { double complex e = ds[c][k] - amp * CST[v]; dv[v] = creal(e * conj(e)); }
            /* bit b0: v in {0,1} -> 0, {2,3} -> 1; b1: v even -> 0, odd -> 1 */
            double l0 = (fmin(dv[2], dv[3]) - fmin(dv[0], dv[1])) / nvk;
            double l1 = (fmin(dv[1], dv[3]) - fmin(dv[0], dv[2])) / nvk;
            llr[m->perm[2 * j]] = (float)clip_llr(l0);
            llr[m->perm[2 * j + 1]] = (float)clip_llr(l1);
        }
    uint8_t *cw = m->cw;
    int pcc = 0;
    /* Idle control listeners stay differential. Ordinary PSK3 detections
     * still get the drifting passes even without a session seed. */
    float *post = m->retry && (allow_lock || !strcmp(l->name, "psk3")) ? m->retry->post : NULL;
    ldpc_flat_decode(m->ldpc.flat, &m->ldpc, cw, llr, &pcc, post);
    if (post && pcc != m->ldpc.NumberParityBits && cabs(r) > 0) {
        /* Bound the extra work on a miss. Keep the original iteration
         * budget for the first pass at every timing hypothesis. */
        struct LDPC retry = m->ldpc;
        if (retry.max_iter > 25) retry.max_iter = 25;
        /* Regular candidates get both drifting-phase passes first.
         * Weak ones already had to show a narrow fourth-power peak.
         * For a locked retry, use a conservative fixed noise variance
         * in the normalised observations: the few markers are noisy
         * here and a near-zero estimate overconfident. */
        int drifting = weak ? 0 : 2;
        /* A short control word gets just the drifting passes. A fixed
         * variance in the normalised samples keeps a low marker estimate
         * from making both retries overconfident near the PSKC cliff. */
        double drift_noise = !strcmp(l->name, "pskc") ? 0.45 : s2;
        int passes = drifting + (allow_lock && m->retry->lock ? 5 : 0);
        for (int i = 0; i < passes && pcc != retry.NumberParityBits; i++) {
            if (!weak && i == drifting && !phase_lock(m, T, r, g)) break;
            int locked = i >= drifting;
            for (int c = 0; c < l->nc; c++) {
                phase_observations(m, c, T, r, g, locked ? 0.4 : drift_noise, locked);
                phase_llrs(m, c);
            }
            ldpc_flat_decode(m->ldpc.flat, &retry, cw, llr, &pcc, post);
        }
    }
    memset(frame, 0, (size_t)m->nbytes);
    for (int i = 0; i < m->K; i++) if (cw[i]) frame[i >> 3] |= (uint8_t)(1 << (7 - (i & 7)));
    if (pcc != m->ldpc.NumberParityBits) return 0;
    uint16_t crc = freedv_gen_crc16(frame, m->nbytes - 2);
    uint16_t got = (uint16_t)(frame[m->nbytes - 2] << 8 | frame[m->nbytes - 1]);
    if (m->seed && (uint16_t)(crc ^ m->seed) == got) m->seeded = 1;
    else if ((!m->seed || m->accept_plain) && crc == got) m->seeded = 0;
    else return 0;

    /* With a verified codeword every differential step is known. Undo it:
     * the adjacent-symbol correlation measures signal power (the magnitude
     * removes any common frequency offset). The excess in the two symbols'
     * average power is noise. A changing path also adds to that excess. */
    /* A click hits several carriers together. Reject a symbol time only
     * for excess error, not excess power: a peak in a fade is useful.
     * The markers have already removed the common phase step. */
    static __thread double complex col_corr[400];
    static __thread double col_power[400];
    double error = 0;
    for (int k = 1; k < l->nsym; k++) {
        col_corr[k] = 0;
        col_power[k] = 0;
        for (int c = 0; c < l->nc; c++) {
            int j = m->cell[c][k];
            int step = j < 0 ? 0 : 2 * cw[m->perm[2 * j]] + cw[m->perm[2 * j + 1]];
            col_corr[k] += ds[c][k] * conj(CST[step]);
            col_power[k] += 0.5 * (pw[c][k] + pw[c][k - 1]);
        }
        error += col_power[k] - creal(col_corr[k]);
    }

    /* Drop errors above five times the mean. Recompute the mean once
     * if a large impulse might have hidden smaller ones. Apply the same
     * mask to both sums so the SNR still refers to the same samples. */
    double complex corr = 0;
    double total = 0;
    int kept = l->nsym - 1;
    for (int pass = 0; pass < 2; pass++) {
        double limit = fmax(1e-12, 5.0 * error / kept);
        int prev = kept;
        corr = 0;
        total = 0;
        kept = 0;
        for (int k = 1; k < l->nsym; k++) {
            if (col_power[k] - creal(col_corr[k]) > limit) continue;
            corr += col_corr[k];
            total += col_power[k];
            kept++;
        }
        if (kept == prev || !kept) break;
        error = total - creal(corr);
    }
    double signal = cabs(corr);
    m->decoded_snr = (float)(10.0 * log10(fmax(signal, 1e-12) / fmax(total - signal, 1e-12)));
    return 1;
}

/* One receiver sample (z index j) arrived: its products, and the search at
 * the newest start that fits. */
static int rx_step(mpsk_t *m, uint8_t *frame, int *found, float *snr_db, int allow_lock)
{
    const mpsk_level_t *l = m->lv;
    const int R = MPSK_RSPS;
    int64_t j = m->zn - 1;
    int pos = search_index(m, j);
    for (int c = 0; c < l->nc; c++) {
        double complex v = j >= R ? unitc(ZI(zr, c, j) * conj(ZI(zr, c, j - R))) : 0;
        double complex v2 = v * v;
        m->dr[c][pos] = v;
        m->d4[c][pos] = v2 * v2;
    }
    int64_t T = j - m->stmax - (int64_t)(l->nsym - 1) * R;
    if (T < m->nextT) return 0;
    double complex A = 0, B = 0;
    int mask = m->zmask / R;
    for (int c = 0; c < l->nc; c++) {
        int first = search_index(m, T + m->st[c] / MPSK_DEC);
        const double complex *a = m->dr[c] + (first & ~mask);
        const double complex *b = m->d4[c] + (first & ~mask);
        for (int k = 1; k < l->nsym; k++) {
            int i = (first + k) & mask;
            if (m->pil[c][k]) A += a[i] * m->ref[c][k];
            else              B += b[i] * m->ref[c][k];
        }
    }
    double chi = creal(A * conj(A)) / m->np + creal(B * conj(B)) / m->nd;
    if (chi > m->best) { m->best = chi; m->bT = T; }
    double threshold = allow_lock && m->retry && m->retry->lock ? 10.0 : l->chi_min;
    if (m->best < threshold || T < m->bT + RX_LAG) {
        if (m->best < threshold && T > m->bT + RX_LAG) { m->best = -1.0; m->bT = -1; }
        return 0;
    }
    /* A sub-threshold candidate is not a detection unless decoded. */
    int weak = m->best < l->chi_min;
    float estimate = 0;
    int ok = 0;
    for (int tryi = 0; !ok && tryi < 3; tryi++)
        ok = decode_at(m, m->bT + (tryi == 1 ? -1 : tryi == 2 ? 1 : 0), frame, &estimate, weak, allow_lock);
    if (!weak || ok) {
        if (found) *found = 1;
        if (snr_db) *snr_db = estimate;
        m->dbg_t = (int)m->bT; m->dbg_chi = m->best;
    }
    m->nextT = ok ? m->bT + (int64_t)l->nsym * R : m->bT + RX_LAG;
    m->best = -1.0; m->bT = -1;
    return ok;
}

static int receive(mpsk_t *m, const int16_t *in, int n, uint8_t *frame, int *found, float *snr_db, int allow_lock)
{
    const mpsk_level_t *l = m->lv;
    int got = 0;
    for (int i = 0; i < n; i++) {
        double x = (double)in[i];
        int p = m->upos;
        for (int c = 0; c < l->nc; c++) {
            double complex u = x * m->nco[c];
            m->u[c][p] = m->u[c][p + LPF_N] = u;       /* doubled ring */
            m->nco[c] *= m->nrot[c];
        }
        m->upos = (p + 1) % LPF_N;
        m->nin++;
        if ((m->nin & 1023) == 0) for (int c = 0; c < l->nc; c++) m->nco[c] /= cabs(m->nco[c]);
        /* an output every DEC samples, once the filter is full */
        if (m->nin < LPF_N || (m->nin - LPF_N) % MPSK_DEC) continue;
        int yp = m->ny % m->nmf;
        for (int c = 0; c < l->nc; c++) {
            const double complex *w = m->u[c] + m->upos;   /* oldest first */
            double complex a = 0;
            for (int t = 0; t < LPF_N; t++) a += w[t] * m->lpf[t];
            m->y[c][yp] = m->y[c][yp + m->nmf] = a;
        }
        m->ny++;
        if (m->ny < m->nmf) continue;
        int y0 = m->ny % m->nmf;                          /* oldest of the last nmf */
        for (int c = 0; c < l->nc; c++) {
            const double complex *w = m->y[c] + y0;
            double complex a = 0;
            for (int t = 0; t < m->nmf; t++) a += w[t] * m->mf[t];
            ZI(zr, c, m->zn) = a;
        }
        m->zn++;
        if (!got && rx_step(m, frame, found, snr_db, allow_lock)) got = 1;
    }
    return got;
}

int mpsk_rx(mpsk_t *m, const int16_t *in, int n, uint8_t *frame, int *found, float *snr_db)
{
    /* A normal PSK3 detection still gets its two drifting-phase retries.
     * Reserve the lower threshold and locked passes for a session or an
     * offline buffer: searching noise at the lower threshold is costly. */
    return receive(m, in, n, frame, found, snr_db, m->seed != 0);
}

int mpsk_demod(mpsk_t *m, const int16_t *in, int n, uint8_t *frame, int *found, float *snr_db)
{
    if (found) *found = 0;
    mpsk_rx_reset(m);
    return receive(m, in, n, frame, found, snr_db, 1);
}

void mpsk_set_crc_seed(mpsk_t *m, uint16_t seed, int accept_plain) { m->seed = seed; m->accept_plain = accept_plain; }
int  mpsk_rx_seeded(const mpsk_t *m) { return m->seeded; }
float mpsk_rx_decoded_snr(const mpsk_t *m) { return m->decoded_snr; }

/* Debug: the codeword of frame[] (its CRC as mpsk_modulate writes it) and the
 * receiver's last soft bits. */
int mpsk_debug_codeword(mpsk_t *m, uint8_t *frame, uint8_t *cwout)
{
    uint16_t crc = freedv_gen_crc16(frame, m->nbytes - 2);
    frame[m->nbytes - 2] = (uint8_t)(crc >> 8);
    frame[m->nbytes - 1] = (uint8_t)crc;
    unsigned char *ib = m->tib, *pb = m->tpb;
    for (int i = 0; i < m->K; i++) ib[i] = (frame[i >> 3] >> (7 - (i & 7))) & 1;
    encode(&m->ldpc, ib, pb);
    memcpy(cwout, ib, (size_t)m->K);
    memcpy(cwout + m->K, pb, (size_t)(m->N - m->K));
    return m->N;
}
const float *mpsk_debug_llr(const mpsk_t *m) { return m->llr; }

/* Debug: raw errors of the last frame by carrier and by eighth of the frame. */
void mpsk_debug_errmap(const mpsk_t *m, const uint8_t *cw, char *out, int cap)
{
    const mpsk_level_t *l = m->lv;
    int ec[MPSK_MAXC] = {0}, et[8] = {0}, big = 0;
    for (int c = 0; c < l->nc; c++)
        for (int k = 1; k < l->nsym; k++) {
            int j = m->cell[c][k];
            if (j < 0) continue;
            for (int b = 0; b < 2; b++) {
                int i = m->perm[2 * j + b];
                float L = m->llr[i];
                if ((L < 0) != (cw[i] != 0)) { ec[c]++; et[k * 8 / l->nsym]++; if (fabsf(L) > 4) big++; }
            }
        }
    int o = snprintf(out, (size_t)cap, "by carrier:");
    for (int c = 0; c < l->nc; c++) o += snprintf(out + o, (size_t)(cap - o), " %d", ec[c]);
    o += snprintf(out + o, (size_t)(cap - o), " | by eighth:");
    for (int t = 0; t < 8; t++) o += snprintf(out + o, (size_t)(cap - o), " %d", et[t]);
    snprintf(out + o, (size_t)(cap - o), " | confident wrong (|llr|>4, clipped at 5): %d", big);
}

/* Debug: where the last search locked, and the z index frame symbol 0 of
 * carrier 0 has when the frame starts at input sample off. */
int mpsk_debug_lock(const mpsk_t *m, int off, double *chi)
{
    if (chi) *chi = m->dbg_chi;
    int s0 = off + MPSK_LEAD * MPSK_SPS + (m->ntxp - 1) / 2;
    int expect = (s0 - (LPF_N - 1) / 2) / MPSK_DEC - (m->nmf - 1) / 2;
    return m->dbg_t - expect;
}
