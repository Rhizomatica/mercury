/*
 * acq_fold_paired — lockstep stock/folded OFDM acquisition comparison
 *
 * Feed two receivers the same deterministic noise-and-burst stream, one with
 * the stock acquisition search and one with the folded search.  The stream is
 * generated incrementally: four noise levels, then each gap and burst, then
 * the tail.  Only one shifted burst and a small sample FIFO are kept in
 * memory, so the long cases do not require a second copy of the audio.
 *
 *   usage: utils/acq_fold_paired MODE NOISE_FRAMES BURSTS SEED
 *              [--check-every K] [--verbose]
 *
 * MODE is DATAC1, DATAC3, DATAC4, DATAC13, DATAC15, DATAC16, DATAC17, or
 * QAM16C2.  NOISE_FRAMES and BURSTS have the same meanings as in the
 * acquisition stream builder; SEED is an unsigned 64-bit integer parsed with
 * strtoull base 0.  Every K-th window is checked against the double-precision
 * coarse reference (default K=8; K=0 disables periodic checks).  Differing
 * windows are always checked and printed.  --verbose also prints the periodic
 * reference checks.
 *
 * The PAIRED summary fields are: audio_s, generated stream duration; windows,
 * completed search windows; fold_used and declined, the fold instance's
 * cumulative counters; sync_off/sync_on, windows with timing_valid set;
 * differing, records that differ; near_tie and real_diff, their
 * classifications; coarse_chk, windows given the reference check;
 * coarse_diff, checked windows with a different coarse (t,f); coarse_non_tie,
 * those differences not explained by a near tie; and coarse_max_rel, the
 * largest relative coarse-metric error.  A record contains ct_est, the bits
 * of foff_est_hz and timing_mx, and timing_valid.
 *
 * A differing window is NEAR_TIE only if timing_valid agrees and every fold
 * coarse pick that differs from the double reference has reference
 * correlation at the fold pick within 1e-5 relative of the reference maximum.
 * If all fold picks equal the reference picks, the stock coarse pass is not
 * recorded, so both passes are considered.  Such a window is NEAR_TIE only
 * when a different grid point in at least one pass, within tstep/2 of the
 * stock ct_est and fine_hz of its foff_est (the fine-stage bounds), has double
 * correlation within 1e-5 relative of that pass's reference maximum.  This
 * accepts a stock coarse tie followed by a different fine result without
 * guessing which pass ran; otherwise it is REAL_DIFFERENCE.  The DIFF line
 * prints the establishing pass, grid point, and relative gap.
 *
 * The summary is the last stdout line.  Exit status is 0 only for PASS, 1 for
 * a completed comparison that fails its conditions, and 2 for usage or setup
 * errors.  There is no time source or randomness other than SEED.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freedv_api.h"
#include "freedv_api_internal.h"
#include "codec2_ofdm.h"
#include "ofdm_internal.h"

#define FS 8000
#define ACQ_PI 3.14159265358979323846
#define PEAK_AMP 4000.0

static const double noise_sigmas[4] = { 30.0, 300.0, 3000.0, 12000.0 };
static const double snrs_db[6] = { -14.0, -10.0, -6.0, -2.0, 4.0, 10.0 };
static const double foffs_hz[15] = {
    -60.0, -55.0, -52.5, -50.0, -47.3, -25.0, -2.5, 0.0,
      1.7,  22.5,  47.3,  50.0,  52.5,  55.0,  60.0
};

static double urand(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return (double)((x * 2685821657736338717ULL) >> 11) / 9007199254740992.0;
}

static double gauss(uint64_t *state)
{
    double u = urand(state);
    double v = urand(state);
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2.0 * log(u)) * cos(2.0 * ACQ_PI * v);
}

static short clamp_s16(double v)
{
    if (v >  32767.0) v =  32767.0;
    if (v < -32768.0) v = -32768.0;
    return (short)lrint(v);
}

static uint32_t f32_bits(float v)
{
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static float f32_from_bits(uint32_t u)
{
    float v = 0.0f;
    memcpy(&v, &u, sizeof(v));
    return v;
}

/* Shift a real passband burst in frequency by foff_hz using a 255-tap
 * Blackman-windowed Type-III Hilbert FIR to form the analytic signal
 * z[i] = x[i] + j * x_hat[i], then taking Re(z[i] * exp(j 2 pi foff_hz i/FS)).
 * Exploits odd-tap sparsity and antisymmetry h[m] = -h[-m]. */
static int shift_burst_hilbert(double *sig, int n, double foff_hz)
{
    enum { HILB_TAPS = 255, HILB_HALF = 127 };
    if (foff_hz == 0.0 || n <= 0) return 0;

    double h[HILB_HALF + 1];
    for (int m = 0; m <= HILB_HALF; m++) {
        if ((m & 1) == 0) {
            h[m] = 0.0;
        } else {
            int k = HILB_HALF + m;
            double w = 0.42
                     - 0.50 * cos(2.0 * ACQ_PI * (double)k / (double)(HILB_TAPS - 1))
                     + 0.08 * cos(4.0 * ACQ_PI * (double)k / (double)(HILB_TAPS - 1));
            h[m] = w * (2.0 / (ACQ_PI * (double)m));
        }
    }

    double *out = (double *)malloc(sizeof(double) * (size_t)n);
    if (out == NULL) return -1;

    for (int i = 0; i < n; i++) {
        double im = 0.0;
        for (int m = 1; m <= HILB_HALF; m += 2) {
            double xm = (i - m >= 0) ? sig[i - m] : 0.0;
            double xp = (i + m <  n) ? sig[i + m] : 0.0;
            im += h[m] * (xm - xp);
        }
        double theta = 2.0 * ACQ_PI * foff_hz * (double)i / (double)FS;
        out[i] = sig[i] * cos(theta) - im * sin(theta);
    }

    memcpy(sig, out, sizeof(double) * (size_t)n);
    free(out);
    return 0;
}

/* Build one clean burst, normalise it to PEAK_AMP, and shift it by foff_hz.
 * The payload draws, CRC, transmit calls, normalisation, and Hilbert shift
 * intentionally retain the stream builder's order and arithmetic. */
static int make_clean_shifted_burst(struct freedv *tx, double snr_db,
                                    double foff_hz, bool skip_preamble,
                                    uint64_t *rng, double **burst_out,
                                    unsigned char *payload_out,
                                    double *sigma_out)
{
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx    = freedv_get_n_tx_modem_samples(tx);
    int npre   = freedv_get_n_tx_preamble_modem_samples(tx);
    int npost  = freedv_get_n_tx_postamble_modem_samples(tx);

    if (nbytes < 2 || ntx <= 0 || npre < 0 || npost < 0)
        return -1;

    short *raw = (short *)malloc(sizeof(short) * (size_t)(npre + ntx + npost + 8));
    unsigned char *pay = (unsigned char *)malloc((size_t)nbytes);
    if (raw == NULL || pay == NULL) {
        free(raw);
        free(pay);
        return -1;
    }

    for (int i = 0; i < nbytes - 2; i++)
        pay[i] = (unsigned char)(urand(rng) * 256.0);
    uint16_t crc = freedv_gen_crc16(pay, nbytes - 2);
    pay[nbytes - 2] = (unsigned char)(crc >> 8);
    pay[nbytes - 1] = (unsigned char)(crc & 0xff);
    if (payload_out != NULL)
        memcpy(payload_out, pay, (size_t)nbytes);

    int k = 0;
    k += freedv_rawdatapreambletx(tx, raw + k);
    freedv_rawdatatx(tx, raw + k, pay);
    k += ntx;
    k += freedv_rawdatapostambletx(tx, raw + k);

    double ps = 0.0, pk = 0.0;
    for (int i = 0; i < k; i++) {
        double v = (double)raw[i];
        ps += v * v;
        if (fabs(v) > pk) pk = fabs(v);
    }
    if (k <= 0 || pk == 0.0) {
        free(pay);
        free(raw);
        return -1;
    }

    ps /= (double)k;
    double g = PEAK_AMP / pk;
    ps *= g * g;
    *sigma_out = sqrt(ps / (pow(10.0, snr_db / 10.0) * (3000.0 / (FS / 2.0))));

    int start = skip_preamble ? npre : 0;
    int len = k - start;
    if (len <= 0) {
        free(pay);
        free(raw);
        return -1;
    }

    double *sig = (double *)malloc(sizeof(double) * (size_t)len);
    if (sig == NULL) {
        free(pay);
        free(raw);
        return -1;
    }
    for (int i = 0; i < len; i++)
        sig[i] = (double)raw[start + i] * g;

    if (shift_burst_hilbert(sig, len, foff_hz) != 0) {
        free(sig);
        free(pay);
        free(raw);
        return -1;
    }

    free(pay);
    free(raw);
    *burst_out = sig;
    return len;
}

enum stream_phase {
    STREAM_NOISE,
    STREAM_BEGIN_BURST,
    STREAM_GAP,
    STREAM_BURST,
    STREAM_TAIL,
    STREAM_DONE
};

typedef struct {
    struct freedv *tx;
    uint64_t rng;
    int spf;
    int noise_frames;
    int n_bursts;

    enum stream_phase phase;
    int noise_seg;
    size_t noise_len;
    size_t noise_pos;

    int burst_idx;
    int gap_len;
    int gap_pos;
    double *clean;
    int clean_len;
    int clean_pos;
    double sigma;
    double last_sigma;
    int tail_pos;

    short *fifo;
    size_t fifo_cap;
    size_t fifo_head;
    size_t fifo_len;
    uint64_t generated;
} stream_t;

static void stream_destroy(stream_t *s)
{
    free(s->clean);
    free(s->fifo);
    if (s->tx != NULL)
        freedv_close(s->tx);
    s->clean = NULL;
    s->fifo = NULL;
    s->tx = NULL;
}

static int stream_init(stream_t *s, int mode, int noise_frames, int n_bursts,
                       uint64_t seed)
{
    memset(s, 0, sizeof(*s));
    s->rng = seed;
    s->noise_frames = noise_frames;
    s->n_bursts = n_bursts;
    s->last_sigma = 300.0;
    s->phase = STREAM_NOISE;

    s->tx = freedv_open(mode);
    if (s->tx == NULL)
        return -1;
    freedv_set_frames_per_burst(s->tx, 1);

    s->spf = ofdm_get_samples_per_frame(s->tx->ofdm);
    if (s->spf <= 0)
        return -1;

    s->noise_len = (size_t)noise_frames * (size_t)s->spf;
    /* This is also the chunk bound used by the windowed search driver. */
    s->fifo_cap = 3 * (size_t)s->spf + 64;
    s->fifo = (short *)malloc(sizeof(short) * s->fifo_cap);
    if (s->fifo == NULL)
        return -1;
    return 0;
}

/* Return 1 for a sample, 0 at end of stream, and -1 on a generation error.
 * No RNG draw occurs while merely moving between stream phases. */
static int stream_next(stream_t *s, short *out)
{
    for (;;) {
        switch (s->phase) {
        case STREAM_NOISE:
            if (s->noise_seg >= 4) {
                s->phase = STREAM_BEGIN_BURST;
                continue;
            }
            if (s->noise_pos >= s->noise_len) {
                s->noise_seg++;
                s->noise_pos = 0;
                continue;
            }
            *out = clamp_s16(noise_sigmas[s->noise_seg] * gauss(&s->rng));
            s->noise_pos++;
            s->generated++;
            return 1;

        case STREAM_BEGIN_BURST: {
            if (s->burst_idx >= s->n_bursts) {
                s->phase = STREAM_TAIL;
                s->tail_pos = 0;
                continue;
            }

            int b = s->burst_idx;
            double snr = snrs_db[b % 6];
            double foff = foffs_hz[(b * 7 + b / 6) % 15];
            bool skip_pre = (b % 7 == 6);
            int len = make_clean_shifted_burst(
                s->tx, snr, foff, skip_pre, &s->rng, &s->clean, NULL,
                &s->sigma);
            if (len < 0)
                return -1;

            s->last_sigma = s->sigma;
            s->clean_len = len;
            s->clean_pos = 0;
            s->gap_len = 2 * s->spf + ((b * 137) % s->spf) + (b & 3);
            s->gap_pos = 0;
            s->phase = STREAM_GAP;
            continue;
        }

        case STREAM_GAP:
            if (s->gap_pos >= s->gap_len) {
                s->phase = STREAM_BURST;
                continue;
            }
            *out = clamp_s16(s->sigma * gauss(&s->rng));
            s->gap_pos++;
            s->generated++;
            return 1;

        case STREAM_BURST:
            if (s->clean_pos >= s->clean_len) {
                free(s->clean);
                s->clean = NULL;
                s->burst_idx++;
                s->phase = STREAM_BEGIN_BURST;
                continue;
            }
            *out = clamp_s16(s->clean[s->clean_pos] +
                             s->sigma * gauss(&s->rng));
            s->clean_pos++;
            s->generated++;
            return 1;

        case STREAM_TAIL:
            if (s->tail_pos >= 2 * s->spf) {
                s->phase = STREAM_DONE;
                continue;
            }
            *out = clamp_s16(s->last_sigma * gauss(&s->rng));
            s->tail_pos++;
            s->generated++;
            return 1;

        case STREAM_DONE:
            return 0;
        }
    }
}

/* Fill only as far as requested.  In particular, the final partial window is
 * generated but not consumed, just as the array-based driver leaves it out. */
static int stream_fill(stream_t *s, size_t want)
{
    if (want > s->fifo_cap)
        return -1;

    if (s->fifo_head != 0) {
        if (s->fifo_len != 0)
            memmove(s->fifo, s->fifo + s->fifo_head,
                    sizeof(short) * s->fifo_len);
        s->fifo_head = 0;
    }

    while (s->fifo_len < want && s->phase != STREAM_DONE) {
        short v = 0;
        int r = stream_next(s, &v);
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        s->fifo[s->fifo_len++] = v;
    }
    return 0;
}

static void stream_pop(stream_t *s, short *dst, size_t n)
{
    memcpy(dst, s->fifo + s->fifo_head, sizeof(short) * n);
    s->fifo_head += n;
    s->fifo_len -= n;
    if (s->fifo_len == 0)
        s->fifo_head = 0;
}

/* Double-precision correlation at one coarse grid point.  Keep the arithmetic
 * identical to ref_coarse_double's inner loop. */
static double ref_corr_at_point(const struct OFDM *o, const COMP *rx,
                                const COMP *known, int t, float f)
{
    const int Npsam = o->samplesperframe;
    double w = 2.0 * ACQ_PI * (double)f / (double)o->fs;
    double d_re = cos(w);
    double d_im = sin(w);
    double p_re = 1.0, p_im = 0.0;
    double acc_re = 0.0, acc_im = 0.0;

    for (int i = 0; i < Npsam; i++) {
        double kr = (double)known[i].real;
        double ki = (double)known[i].imag;
        /* g[i] = known[i] * exp(j w i); accumulate rx[t+i] * conj(g[i]) */
        double gr = kr * p_re - ki * p_im;
        double gi = kr * p_im + ki * p_re;
        double rr = (double)rx[t + i].real;
        double ri = (double)rx[t + i].imag;
        acc_re += rr * gr + ri * gi;
        acc_im += ri * gr - rr * gi;

        double nr = p_re * d_re - p_im * d_im;
        double ni = p_re * d_im + p_im * d_re;
        p_re = nr;
        p_im = ni;
    }
    return hypot(acc_re, acc_im);
}

/* Independent double-precision brute-force coarse correlation reference on
 * the exact window &o->rxbuf[st] used by ofdm_sync_search_burst.  If fold_t/f
 * are queried, *corr_at_fold_out receives the reference |corr| at that point.
 * The float grid loop and tstep=4 deliberately match the acquisition search. */
static void ref_coarse_double(const struct OFDM *o, int st,
                              const COMP *known, int fold_t, float fold_f,
                              int *ref_t_out, float *ref_f_out,
                              double *ref_mx_out, double *ref_corr_out,
                              double *corr_at_fold_out)
{
    const int Npsam = o->samplesperframe;
    const int Nrx   = 2 * Npsam;
    const int Ncorr = Nrx - Npsam + 1;
    const int tstep = 4;
    const COMP *rx  = (const COMP *)(const void *)&o->rxbuf[st];

    double max_corr = 0.0;
    int best_t = 0;
    float best_f = 0.0f;
    double fold_corr = -1.0;

    for (float f = o->fmin; f <= o->fmax; f += o->freq_search_step) {
        double w = 2.0 * ACQ_PI * (double)f / (double)o->fs;
        double d_re = cos(w);
        double d_im = sin(w);

        for (int t = 0; t < Ncorr; t += tstep) {
            double p_re = 1.0, p_im = 0.0;
            double acc_re = 0.0, acc_im = 0.0;
            for (int i = 0; i < Npsam; i++) {
                double kr = (double)known[i].real;
                double ki = (double)known[i].imag;
                /* g[i] = known[i] * exp(j w i); accumulate rx[t+i] * conj(g[i]) */
                double gr = kr * p_re - ki * p_im;
                double gi = kr * p_im + ki * p_re;
                double rr = (double)rx[t + i].real;
                double ri = (double)rx[t + i].imag;
                acc_re += rr * gr + ri * gi;
                acc_im += ri * gr - rr * gi;

                double nr = p_re * d_re - p_im * d_im;
                double ni = p_re * d_im + p_im * d_re;
                p_re = nr;
                p_im = ni;
            }
            double c = hypot(acc_re, acc_im);
            if (c > max_corr) {
                max_corr = c;
                best_t = t;
                best_f = f;
            }
            if (t == fold_t && f == fold_f)
                fold_corr = c;
        }
    }

    double mag1 = 0.0, mag2 = 0.0;
    for (int i = 0; i < Npsam; i++) {
        double kr = (double)known[i].real;
        double ki = (double)known[i].imag;
        double rr = (double)rx[best_t + i].real;
        double ri = (double)rx[best_t + i].imag;
        mag1 += kr * kr + ki * ki;
        mag2 += rr * rr + ri * ri;
    }

    *ref_t_out = best_t;
    *ref_f_out = best_f;
    *ref_mx_out = (max_corr * max_corr) / (mag1 * mag2 + 1e-12);
    *ref_corr_out = max_corr;
    *corr_at_fold_out = fold_corr;
}

typedef struct {
    uint32_t mx_bits;
    uint32_t foff_bits;
    int32_t  ct_est;
    int32_t  timing_valid;
} win_rec_t;

static win_rec_t record_from_ofdm(const struct OFDM *o)
{
    win_rec_t r;
    r.mx_bits      = f32_bits(o->timing_mx);
    r.foff_bits    = f32_bits(o->foff_est_hz);
    r.ct_est       = (int32_t)o->ct_est;
    r.timing_valid = (int32_t)o->timing_valid;
    return r;
}

static bool records_differ(const win_rec_t *a, const win_rec_t *b)
{
    return a->mx_bits != b->mx_bits ||
           a->foff_bits != b->foff_bits ||
           a->ct_est != b->ct_est ||
           a->timing_valid != b->timing_valid;
}

typedef struct {
    int fold_t;
    float fold_f;
    float fold_mx;
    int ref_t;
    float ref_f;
    double ref_mx;
    double ref_corr;
    double ref_at_fold;
    double rel_gap;
    double rel_mx;
    bool pick_diff;
    bool near;
} coarse_pass_t;

typedef struct {
    bool available;
    int n_pass;
    coarse_pass_t pass[2];
    bool pick_diff;
    bool non_tie;
    double max_rel;
    bool tie_found;
    int tie_pass;
    int tie_t;
    float tie_f;
    double tie_rel_gap;
} coarse_check_t;

static void check_coarse(const struct OFDM *o, int st, coarse_check_t *cc)
{
    const COMP *knowns[2] = { o->tx_preamble, o->tx_postamble };

    memset(cc, 0, sizeof(*cc));
    cc->available = true;
    cc->n_pass = o->postambledetectoren ? 2 : 1;

    for (int p = 0; p < cc->n_pass; p++) {
        coarse_pass_t *cp = &cc->pass[p];
        cp->fold_t = o->acq_fold_coarse_t[p];
        cp->fold_f = o->acq_fold_coarse_f[p];
        cp->fold_mx = o->acq_fold_coarse_mx[p];

        ref_coarse_double(o, st, knowns[p], cp->fold_t, cp->fold_f,
                          &cp->ref_t, &cp->ref_f, &cp->ref_mx,
                          &cp->ref_corr, &cp->ref_at_fold);

        cp->pick_diff = (cp->fold_t != cp->ref_t ||
                         f32_bits(cp->fold_f) != f32_bits(cp->ref_f));
        cp->rel_gap = (cp->ref_corr > 0.0 && cp->ref_at_fold >= 0.0)
            ? fabs(cp->ref_corr - cp->ref_at_fold) / cp->ref_corr
            : 1.0;
        cp->near = !cp->pick_diff ||
                   (cp->ref_corr > 0.0 && cp->ref_at_fold >= 0.0 &&
                    cp->rel_gap <= 1e-5);

        if (cp->pick_diff) {
            cc->pick_diff = true;
            if (!cp->near)
                cc->non_tie = true;
        }

        if (cp->ref_mx > 0.0) {
            cp->rel_mx = fabs((double)cp->fold_mx - cp->ref_mx) / cp->ref_mx;
        } else {
            /* A nonzero fold metric with a zero reference is a defect, but
             * keep the summary finite so it remains machine-readable. */
            cp->rel_mx = (cp->fold_mx == 0.0f) ? 0.0 : 1.0;
        }
        if (cp->rel_mx > cc->max_rel)
            cc->max_rel = cp->rel_mx;
    }
}

/* With equal fold/reference picks, look for a stock coarse tie compatible
 * with the stock final record's fine-stage bounds. */
static bool find_equal_pick_tie(const struct OFDM *o, int st,
                                const win_rec_t *off, coarse_check_t *cc)
{
    const COMP *knowns[2] = { o->tx_preamble, o->tx_postamble };
    const COMP *rx = (const COMP *)(const void *)&o->rxbuf[st];
    const int Npsam = o->samplesperframe;
    const int Nrx = 2 * Npsam;
    const int Ncorr = Nrx - Npsam + 1;
    const int tstep = 4;
    const float fine_hz = (o->freq_search_fine > 0.0f)
        ? o->freq_search_fine : ceilf(o->freq_search_step / 2.0);
    const float stock_foff = f32_from_bits(off->foff_bits);
    const int stock_ct = (int)off->ct_est;

    for (int p = 0; p < cc->n_pass; p++) {
        const coarse_pass_t *cp = &cc->pass[p];
        if (cp->ref_corr <= 0.0)
            continue;

        for (float f = o->fmin; f <= o->fmax; f += o->freq_search_step) {
            if (fabsf(f - stock_foff) > fine_hz)
                continue;
            for (int t = 0; t < Ncorr; t += tstep) {
                if (abs(t - stock_ct) > tstep / 2)
                    continue;
                if (t == cp->ref_t &&
                    f32_bits(f) == f32_bits(cp->ref_f))
                    continue;

                double corr = ref_corr_at_point(o, rx, knowns[p], t, f);
                double rel_gap = fabs(cp->ref_corr - corr) / cp->ref_corr;
                if (rel_gap <= 1e-5) {
                    cc->tie_found = true;
                    cc->tie_pass = p;
                    cc->tie_t = t;
                    cc->tie_f = f;
                    cc->tie_rel_gap = rel_gap;
                    return true;
                }
            }
        }
    }
    return false;
}

static void print_record(const char *tag, const win_rec_t *r)
{
    float foff = f32_from_bits(r->foff_bits);
    float mx = f32_from_bits(r->mx_bits);
    printf("%s=(ct=%d foff=%.9g mx=%.9g valid=%d "
           "foff_bits=0x%08x mx_bits=0x%08x)",
           tag, (int)r->ct_est, (double)foff, (double)mx,
           (int)r->timing_valid, (unsigned)r->foff_bits,
           (unsigned)r->mx_bits);
}

static void print_coarse_picks(const coarse_check_t *cc)
{
    static const char *tags[2] = { "pre", "post" };
    for (int p = 0; p < cc->n_pass; p++) {
        const coarse_pass_t *cp = &cc->pass[p];
        printf(" %s={ref=(t=%d f=%.9g corr=%.9e mx=%.9e) "
               "fold=(t=%d f=%.9g mx=%.9e) ref_at_fold=%.9e "
               "rel_gap=%.3e rel_mx=%.3e}",
               tags[p], cp->ref_t, (double)cp->ref_f, cp->ref_corr,
               cp->ref_mx, cp->fold_t, (double)cp->fold_f,
               (double)cp->fold_mx, cp->ref_at_fold, cp->rel_gap,
               cp->rel_mx);
    }
}

static void print_diff_window(unsigned window, const win_rec_t *off,
                              const win_rec_t *on, bool near_tie,
                              bool checked, const coarse_check_t *cc)
{
    printf("DIFF window=%u class=%s ", window,
           near_tie ? "NEAR_TIE" : "REAL_DIFFERENCE");
    print_record("off", off);
    printf(" ");
    print_record("on", on);
    if (checked)
        print_coarse_picks(cc);
    else
        printf(" ref=unavailable(fold-not-run)");
    if (cc->tie_found) {
        printf(" tie={pass=%s t=%d f=%.9g rel_gap=%.3e}",
               cc->tie_pass == 0 ? "pre" : "post", cc->tie_t,
               (double)cc->tie_f, cc->tie_rel_gap);
    }
    printf("\n");
}

typedef struct {
    unsigned windows;
    unsigned sync_off;
    unsigned sync_on;
    unsigned differing;
    unsigned near_tie;
    unsigned real_diff;
    unsigned coarse_chk;
    unsigned coarse_diff;
    unsigned coarse_non_tie;
    double coarse_max_rel;
} paired_stats_t;

static int run_paired(const char *mode_name, int mode, int noise_frames,
                      int n_bursts, uint64_t seed, unsigned check_every,
                      bool verbose)
{
    stream_t stream;
    struct freedv *off = NULL;
    struct freedv *on = NULL;
    short *chunk_off = NULL;
    short *chunk_on = NULL;
    size_t chunk_cap = 0;
    paired_stats_t stats;
    unsigned long fold_used = 0;
    unsigned long declined = 0;
    uint64_t generated = 0;
    bool summary_ready = false;
    bool pass = false;
    int rc = 2;

    memset(&stream, 0, sizeof(stream));
    memset(&stats, 0, sizeof(stats));

    if (stream_init(&stream, mode, noise_frames, n_bursts, seed) != 0) {
        fprintf(stderr, "acq_fold_paired: could not initialise the TX stream\n");
        goto out;
    }

    off = freedv_open(mode);
    on = freedv_open(mode);
    if (off == NULL || on == NULL) {
        fprintf(stderr, "acq_fold_paired: could not open both receivers\n");
        goto out;
    }
    freedv_set_frames_per_burst(off, 1);
    freedv_set_frames_per_burst(on, 1);

    if (freedv_set_acq_fold_enable(off, 0) != 0) {
        fprintf(stderr, "acq_fold_paired: stock receiver fold-off setting "
                        "did not return the expected 0\n");
        goto out;
    }
    if (freedv_set_acq_fold_enable(on, 1) != 1) {
        fprintf(stderr, "acq_fold_paired: fold receiver fold-on setting "
                        "did not return the expected 1\n");
        goto out;
    }
    if (!on->ofdm->acq_fold_en) {
        fprintf(stderr, "acq_fold_paired: fold receiver did not enable the fold\n");
        goto out;
    }

    chunk_cap = stream.fifo_cap;
    chunk_off = (short *)malloc(sizeof(short) * chunk_cap);
    chunk_on = (short *)malloc(sizeof(short) * chunk_cap);
    if (chunk_off == NULL || chunk_on == NULL) {
        fprintf(stderr, "acq_fold_paired: could not allocate window buffers\n");
        goto out;
    }

    if (verbose) {
        fprintf(stderr, "acq_fold_paired: mode=%s noise_frames=%d bursts=%d "
                        "seed=%llu check_every=%u\n",
                mode_name, noise_frames, n_bursts,
                (unsigned long long)seed, check_every);
    }

    for (;;) {
        int nin_off = ofdm_get_nin(off->ofdm);
        int nin_on = ofdm_get_nin(on->ofdm);

        if (nin_off != nin_on) {
            /* The streams cannot be advanced independently without destroying
             * the paired comparison, so report this real difference and stop. */
            stats.differing++;
            stats.real_diff++;
            printf("DIFF window=%u class=REAL_DIFFERENCE reason=nin "
                   "off_nin=%d on_nin=%d\n",
                   stats.windows, nin_off, nin_on);
            break;
        }
        if (nin_off <= 0 || (size_t)nin_off > chunk_cap) {
            fprintf(stderr, "acq_fold_paired: invalid nin=%d at window %u\n",
                    nin_off, stats.windows);
            goto out;
        }

        if (stream_fill(&stream, (size_t)nin_off) != 0) {
            fprintf(stderr, "acq_fold_paired: stream generation failed at window %u\n",
                    stats.windows);
            goto out;
        }
        if (stream.fifo_len < (size_t)nin_off)
            break; /* The builder's final partial window is not searched. */

        stream_pop(&stream, chunk_off, (size_t)nin_off);
        memcpy(chunk_on, chunk_off, sizeof(short) * (size_t)nin_off);

        unsigned window = stats.windows;
        int st_used = on->ofdm->rxbufst + on->ofdm->m + on->ofdm->ncp +
                      on->ofdm->samplesperframe;
        unsigned long prev_fold_used = on->ofdm->acq_fold_used;

        (void)ofdm_sync_search_shorts(off->ofdm, chunk_off, 1.0f);
        (void)ofdm_sync_search_shorts(on->ofdm, chunk_on, 1.0f);

        win_rec_t rec_off = record_from_ofdm(off->ofdm);
        win_rec_t rec_on = record_from_ofdm(on->ofdm);
        bool rec_diff = records_differ(&rec_off, &rec_on);
        bool fold_ran = on->ofdm->acq_fold_used > prev_fold_used;
        bool want_check = rec_diff ||
                          (check_every != 0 && window % check_every == 0);
        coarse_check_t cc;
        bool checked = false;
        memset(&cc, 0, sizeof(cc));

        if (want_check && fold_ran) {
            check_coarse(on->ofdm, st_used, &cc);
            checked = true;
            stats.coarse_chk++;
            if (cc.pick_diff)
                stats.coarse_diff++;
            if (cc.non_tie)
                stats.coarse_non_tie++;
            if (cc.max_rel > stats.coarse_max_rel)
                stats.coarse_max_rel = cc.max_rel;
        }

        if (rec_diff) {
            stats.differing++;
            bool near_tie = false;

            if (checked && rec_off.timing_valid == rec_on.timing_valid) {
                if (cc.pick_diff) {
                    near_tie = !cc.non_tie;
                } else {
                    near_tie = find_equal_pick_tie(on->ofdm, st_used,
                                                   &rec_off, &cc);
                }
            }

            if (near_tie)
                stats.near_tie++;
            else
                stats.real_diff++;
            print_diff_window(window, &rec_off, &rec_on, near_tie,
                              checked, &cc);
        } else if (verbose && checked) {
            printf("CHECK window=%u", window);
            print_coarse_picks(&cc);
            printf("\n");
        }

        if (rec_off.timing_valid)
            stats.sync_off++;
        if (rec_on.timing_valid)
            stats.sync_on++;
        stats.windows++;

        /* A postamble hit can back rxbufst up and set nin=0.  The demodulator
         * normally consumes that state; this search-only driver restores it
         * after recording and checking the window, exactly as the test does. */
        if (off->ofdm->nin <= 0 ||
            off->ofdm->rxbufst != off->ofdm->nrxbufhistory) {
            off->ofdm->rxbufst = off->ofdm->nrxbufhistory;
            off->ofdm->nin = off->ofdm->samplesperframe;
        }
        if (on->ofdm->nin <= 0 ||
            on->ofdm->rxbufst != on->ofdm->nrxbufhistory) {
            on->ofdm->rxbufst = on->ofdm->nrxbufhistory;
            on->ofdm->nin = on->ofdm->samplesperframe;
        }
    }

    fold_used = on->ofdm->acq_fold_used;
    declined = on->ofdm->acq_fold_declined;
    generated = stream.generated;
    pass = (stats.real_diff == 0 && stats.coarse_non_tie == 0 &&
            declined == 0 && fold_used == (unsigned long)stats.windows);
    rc = pass ? 0 : 1;
    summary_ready = true;

out:
    free(chunk_off);
    free(chunk_on);
    if (off != NULL)
        freedv_close(off);
    if (on != NULL)
        freedv_close(on);
    stream_destroy(&stream);

    if (summary_ready) {
        printf("PAIRED mode=%s seed=%llu audio_s=%.0f windows=%u "
               "fold_used=%lu declined=%lu sync_off=%u sync_on=%u "
               "differing=%u near_tie=%u real_diff=%u coarse_chk=%u "
               "coarse_diff=%u coarse_non_tie=%u coarse_max_rel=%.3e "
               "result=%s\n",
               mode_name, (unsigned long long)seed,
               (double)generated / (double)FS, stats.windows,
               fold_used, declined, stats.sync_off, stats.sync_on,
               stats.differing, stats.near_tie, stats.real_diff,
               stats.coarse_chk, stats.coarse_diff, stats.coarse_non_tie,
               stats.coarse_max_rel, pass ? "PASS" : "FAIL");
    }
    return rc;
}

typedef struct {
    const char *name;
    int mode;
} mode_def_t;

static const mode_def_t mode_defs[] = {
    { "DATAC1",  FREEDV_MODE_DATAC1  },
    { "DATAC3",  FREEDV_MODE_DATAC3  },
    { "DATAC4",  FREEDV_MODE_DATAC4  },
    { "DATAC13", FREEDV_MODE_DATAC13 },
    { "DATAC15", FREEDV_MODE_DATAC15 },
    { "DATAC16", FREEDV_MODE_DATAC16 },
    { "DATAC17", FREEDV_MODE_DATAC17 },
    { "QAM16C2", FREEDV_MODE_QAM16C2 }
};

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s MODE NOISE_FRAMES BURSTS SEED "
            "[--check-every K] [--verbose]\n"
            "MODE: DATAC1 DATAC3 DATAC4 DATAC13 DATAC15 DATAC16 "
            "DATAC17 QAM16C2\n",
            prog);
}

static int parse_nonnegative_int(const char *s, int *out)
{
    char *end = NULL;
    long v;

    if (s == NULL || s[0] == '\0' || s[0] == '-')
        return -1;
    errno = 0;
    v = strtol(s, &end, 0);
    if (errno == ERANGE || end == s || end == NULL || *end != '\0' ||
        v < 0 || v > INT_MAX)
        return -1;
    *out = (int)v;
    return 0;
}

static int parse_nonnegative_uint(const char *s, unsigned *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || s[0] == '\0' || s[0] == '-')
        return -1;
    errno = 0;
    v = strtoul(s, &end, 0);
    if (errno == ERANGE || end == s || end == NULL || *end != '\0' ||
        v > UINT_MAX)
        return -1;
    *out = (unsigned)v;
    return 0;
}

static int parse_seed(const char *s, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;

    if (s == NULL || s[0] == '\0' || s[0] == '-')
        return -1;
    errno = 0;
    v = strtoull(s, &end, 0);
    if (errno == ERANGE || end == s || end == NULL || *end != '\0')
        return -1;
    *out = (uint64_t)v;
    return 0;
}

int main(int argc, char **argv)
{
    const mode_def_t *selected = NULL;
    int noise_frames = 0;
    int n_bursts = 0;
    uint64_t seed = 0;
    unsigned check_every = 8;
    bool verbose = false;

    if (argc < 5) {
        usage(argv[0]);
        return 2;
    }

    for (size_t i = 0; i < sizeof(mode_defs) / sizeof(mode_defs[0]); i++) {
        if (strcmp(argv[1], mode_defs[i].name) == 0) {
            selected = &mode_defs[i];
            break;
        }
    }
    if (selected == NULL ||
        parse_nonnegative_int(argv[2], &noise_frames) != 0 ||
        parse_nonnegative_int(argv[3], &n_bursts) != 0 ||
        parse_seed(argv[4], &seed) != 0) {
        usage(argv[0]);
        return 2;
    }

    for (int i = 5; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--check-every") == 0) {
            if (i + 1 >= argc ||
                parse_nonnegative_uint(argv[i + 1], &check_every) != 0) {
                usage(argv[0]);
                return 2;
            }
            i++;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    return run_paired(selected->name, selected->mode, noise_frames, n_bursts,
                      seed, check_every, verbose);
}
