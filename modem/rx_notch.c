/* rx_notch -- automatic notch for steady carriers.  See rx_notch.h.
 *
 * Detection, on the audio as captured (never on the notched output, where a
 * removed line could not be seen to still be there):
 *
 *  - a Hann-windowed 1024-point spectrum every 64 ms;
 *  - per bin, the MINIMUM power over the last second of spectra.  Noise and
 *    modulated signals fluctuate from spectrum to spectrum, so their minimum
 *    falls far below their mean; a steady line's does not.  A line that is on
 *    for part of the second (an MFSK tone, a burst's pilots) has a minimum of
 *    nearly nothing;
 *  - a bin is a line when its minimum is a local peak and stands NOTCH_ON_DB
 *    above the mean power of its neighbourhood (the 8 bins on each side
 *    beyond the window's main lobe).  A carrier 9 dB below an OFDM signal of
 *    1.7 kHz stands 14 dB above the signal's density in a 7.8 Hz bin, and
 *    below that level a carrier does no harm (DATAC1 at +5 dB lost no frame
 *    to a carrier 9 dB under the signal; docs/RX-NOTCH-FINDINGS.md);
 *  - its frequency: the bin's phase advances by 2 pi f H / fs from one
 *    spectrum to the next.  The advance, averaged as a vector over about
 *    half a second (a leaky average of RX_NOTCH_HIST / 2 = 8 hops), gives f
 *    to a small fraction of a hertz; the bin number resolves the ambiguity
 *    of fs / RX_NOTCH_HOP (15.625 Hz).
 *
 * Removal: a canceller, not a filter with coefficients.  Per line an
 * oscillator at the line's frequency demodulates the input; a one-pole average
 * (NOTCH_BW_HZ wide at -3 dB, the same as the second-order notch it replaced)
 * gives the line's complex envelope; the line is rebuilt from the envelope and
 * subtracted.  Narrow, because inside an OFDM signal the canceller also takes
 * that slice out of the carrier it falls on.
 *
 * Why not a notch biquad that is re-coefficiented as the line moves: its state
 * holds the carrier, and a coefficient change turns that state into a
 * transient.  Every 64 ms, on a carrier drifting 0.5 Hz/s, that left the
 * carrier only ~10 dB down under a burst instead of 40 (review of PR #703:
 * DATAC17 lost 33 of 40 frames at 3.3 dB with the notch on, none with it off).
 * Here following moves only the oscillator's phase step; the phase and the
 * envelope are continuous, so there is no transient.
 *
 * The frequency lock: every spectrum, the envelope's rotation since the last
 * one is the oscillator's frequency error, and a small proportional-integral
 * loop on it keeps the oscillator on a drifting line (the FFT estimate lags a
 * drift by half a second).  The FFT estimate seeds the oscillator and takes it
 * back if it ever strays by more than NOTCH_RESEED_HZ.  A notch is released
 * when its line has been absent for NOTCH_RELEASE spectra.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "rx_notch.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NOTCH_ON_DB    10.0f  /* to engage: minimum over the neighbourhood mean */
#define NOTCH_HOLD_DB   4.0f  /* to stay engaged                                */
#define NOTCH_BW_HZ     6.0   /* -3 dB width                                    */
#define NOTCH_RELEASE  32     /* spectra without the line: 2 s                  */
#define NOTCH_GUARD     3     /* bins each side that belong to the line itself  */
#define NOTCH_SPAN      8     /* bins each side, beyond the guard, for the mean */
#define NOTCH_FMIN_HZ 150.0f  /* nothing below or above the passband is touched */
/* Upper edge of the widest signal Mercury receives: DATAC17W and QAM16C2W
 * (BW2750's top rungs, modem/freedv/ofdm_mode.c), 44 carriers 62.5 Hz apart
 * from 125 to 2812.5 Hz, half a spacing more for the outer carrier's edge
 * (2843.75), and 50 Hz more for the radios' frequency offset.  A line above
 * this cannot be in anyone's way, and the band edge above it is empty, so a
 * faint spur there only looked like a line (review of PR #703: one at 3500 Hz,
 * 94 dB under a carrier, 23 dB over the empty edge, took a notch slot). */
#define NOTCH_FMAX_HZ 2900.0f
/* A line must also stand NOTCH_FLOOR_DB over the median power of the bins in
 * NOTCH_FLOOR_LO..HI (where the signals are): the neighbourhood test has no
 * absolute level, so a spur 90 dB under a strong carrier passed it wherever
 * the spectrum around it was empty.  The median, not the mean, so a strong
 * carrier does not lift the floor. */
#define NOTCH_FLOOR_DB  6.0f
#define NOTCH_FLOOR_LO_HZ 400.0f
#define NOTCH_FLOOR_HI_HZ 2400.0f
#define NOTCH_RESEED_HZ 2.0   /* oscillator this far from the FFT estimate: reseed */
#define NOTCH_FLL_P     0.5   /* frequency lock, proportional gain per spectrum   */
#define NOTCH_FLL_I     0.1   /* and integral gain                                */
#define NOTCH_SEED_LEN  512   /* samples that seed a new line's envelope          */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* In-place radix-2 FFT, n a power of two. */
static void notch_fft(float *re, float *im, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / len;
        float wr = (float)cos(ang), wi = (float)sin(ang);
        for (int i = 0; i < n; i += len) {
            float cr = 1.0f, ci = 0.0f;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = i + k + len / 2;
                float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
                float t = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = t;
            }
        }
    }
}

void rx_notch_init(rx_notch_t *s, bool on, int fs)
{
    memset(s, 0, sizeof(*s));
    s->on = on;
    s->fs = fs > 0 ? fs : 8000;
    for (int i = 0; i < RX_NOTCH_NFFT; i++)
        s->hann[i] = 0.5f - 0.5f * (float)cos(2.0 * M_PI * i / RX_NOTCH_NFFT);
}

rx_notch_t *rx_notch_new(bool on, int fs)
{
    if (!on)
        return NULL;
    rx_notch_t *s = malloc(sizeof(*s));
    if (s)
        rx_notch_init(s, true, fs);
    return s;
}

void rx_notch_free(rx_notch_t *s)
{
    free(s);
}

int rx_notch_active(const rx_notch_t *s, float *f_hz, int max)
{
    int n = 0;
    if (!s)
        return 0;
    for (int i = 0; i < RX_NOTCH_MAX; i++)
        if (s->n[i].active) {
            if (n < max && f_hz) f_hz[n] = s->n[i].f_hz;
            n++;
        }
    return n;
}

static void line_set_freq(rx_notch_filter_t *f, double f_hz, int fs)
{
    f->dphi = 2.0 * M_PI * f_hz / fs;
    f->f_hz = (float)f_hz;
}

void rx_notch_line_start(rx_notch_filter_t *f, double f_hz, int fs, const float *hist, int n)
{
    memset(f, 0, sizeof(*f));
    line_set_freq(f, f_hz, fs);
    /* the one-pole average of this weight has the -3 dB width NOTCH_BW_HZ once
     * the line is subtracted: the old second-order notch's 1 - r */
    f->alpha = M_PI * NOTCH_BW_HZ / fs;
    /* the envelope: the mean of x e^-j phi over the last n samples, the last
     * at phase 0, so the line starts cancelled and not 1/alpha samples late */
    double re = 0.0, im = 0.0;
    for (int i = 0; i < n; i++) {
        double ph = -f->dphi * (n - 1 - i);
        re += hist[i] * cos(ph);
        im -= hist[i] * sin(ph);
    }
    f->a_re = f->p_re = re / n;
    f->a_im = f->p_im = im / n;
    f->active = true;
}

double rx_notch_line_run(rx_notch_filter_t *f, double x)
{
    f->phi += f->dphi;
    if (f->phi > M_PI) f->phi -= 2.0 * M_PI;
    double c = cos(f->phi), s = sin(f->phi);
    f->a_re += f->alpha * (x * c - f->a_re);
    f->a_im += f->alpha * (-x * s - f->a_im);
    return x - 2.0 * (f->a_re * c - f->a_im * s);
}

/* Minimum of bin k over the history. */
static float min_hold(const rx_notch_t *s, int k)
{
    float m = s->hist[0][k];
    for (int h = 1; h < RX_NOTCH_HIST; h++)
        if (s->hist[h][k] < m) m = s->hist[h][k];
    return m;
}

/* Mean power of the neighbourhood of bin k, over the history. */
static float neighbourhood(const rx_notch_t *s, int k)
{
    double acc = 0.0;
    int cnt = 0;
    for (int d = NOTCH_GUARD + 1; d <= NOTCH_GUARD + NOTCH_SPAN; d++)
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            int q = k + sgn * d;
            if (q < 1 || q >= RX_NOTCH_NBINS - 1) continue;
            for (int h = 0; h < RX_NOTCH_HIST; h++) acc += s->hist[h][q];
            cnt += RX_NOTCH_HIST;
        }
    return cnt ? (float)(acc / cnt) : 0.0f;
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* The line's frequency from the averaged phase advance of bin k. */
static double line_freq(const rx_notch_t *s, int k)
{
    double hop_hz = (double)s->fs / RX_NOTCH_HOP; /* the advance wraps every this many Hz */
    double frac = atan2((double)s->dph_im[k], (double)s->dph_re[k]) / (2.0 * M_PI);
    double centre = (double)k * s->fs / RX_NOTCH_NFFT;
    double f = frac * hop_hz;
    f += hop_hz * floor((centre - f) / hop_hz + 0.5);
    return f;
}

static void spectrum(rx_notch_t *s)
{
    float re[RX_NOTCH_NFFT], im[RX_NOTCH_NFFT];
    /* frame is a ring whose oldest sample is at nsamp mod NFFT */
    int start = (int)(s->nsamp % RX_NOTCH_NFFT);
    for (int i = 0; i < RX_NOTCH_NFFT; i++) {
        re[i] = s->frame[(start + i) % RX_NOTCH_NFFT] * s->hann[i];
        im[i] = 0.0f;
    }
    notch_fft(re, im, RX_NOTCH_NFFT);
    float *p = s->hist[s->hpos];
    for (int k = 0; k < RX_NOTCH_NBINS; k++) {
        p[k] = re[k] * re[k] + im[k] * im[k];
        float ph = (float)atan2((double)im[k], (double)re[k]);
        if (s->hcount > 0) {
            float d = ph - s->ph[k];
            /* a leaky vector average over about half a second (8 hops) */
            s->dph_re[k] += ((float)cos((double)d) - s->dph_re[k]) / (RX_NOTCH_HIST / 2);
            s->dph_im[k] += ((float)sin((double)d) - s->dph_im[k]) / (RX_NOTCH_HIST / 2);
        }
        s->ph[k] = ph;
    }
    s->hpos = (s->hpos + 1) % RX_NOTCH_HIST;
    if (s->hcount < RX_NOTCH_HIST + 1) s->hcount++;
    if (s->hcount <= RX_NOTCH_HIST) return; /* not a full second yet */

    int kmin = (int)(NOTCH_FMIN_HZ * RX_NOTCH_NFFT / s->fs);
    int kmax = (int)(NOTCH_FMAX_HZ * RX_NOTCH_NFFT / s->fs);
    if (kmin < NOTCH_GUARD + 1) kmin = NOTCH_GUARD + 1;
    if (kmax > RX_NOTCH_NBINS - NOTCH_GUARD - 2) kmax = RX_NOTCH_NBINS - NOTCH_GUARD - 2;
    float on_ratio = powf(10.0f, NOTCH_ON_DB / 10.0f);
    float hold_ratio = powf(10.0f, NOTCH_HOLD_DB / 10.0f);
    double bin_hz = (double)s->fs / RX_NOTCH_NFFT;

    /* the floor: the median, over the signals' band, of each bin's mean power */
    float floor_pw;
    {
        float tmp[RX_NOTCH_NBINS];
        int lo = (int)(NOTCH_FLOOR_LO_HZ / bin_hz), hi = (int)(NOTCH_FLOOR_HI_HZ / bin_hz), cnt = 0;
        for (int k = lo; k <= hi && k < RX_NOTCH_NBINS; k++) {
            float acc = 0.0f;
            for (int h = 0; h < RX_NOTCH_HIST; h++) acc += s->hist[h][k];
            tmp[cnt++] = acc / RX_NOTCH_HIST;
        }
        qsort(tmp, (size_t)cnt, sizeof(float), cmp_float);
        floor_pw = cnt ? tmp[cnt / 2] * powf(10.0f, NOTCH_FLOOR_DB / 10.0f) : 0.0f;
    }

    /* the notches already engaged: is the line still there, and where */
    for (int i = 0; i < RX_NOTCH_MAX; i++) {
        rx_notch_filter_t *f = &s->n[i];
        if (!f->active) continue;
        int k0 = (int)(f->f_hz / bin_hz + 0.5), best = -1;
        float bm = 0.0f;
        for (int k = k0 - 1; k <= k0 + 1; k++) {
            if (k < kmin || k > kmax) continue;
            float m = min_hold(s, k);
            if (m > bm) { bm = m; best = k; }
        }
        if (best >= 0 && bm > hold_ratio * neighbourhood(s, best)) {
            f->miss = 0;
            /* follow it: the envelope turned by this much since the last
             * spectrum because the oscillator is off the line by this much */
            double dth = atan2(f->a_im * f->p_re - f->a_re * f->p_im, f->a_re * f->p_re + f->a_im * f->p_im);
            f->p_re = f->a_re;
            f->p_im = f->a_im;
            double err = dth / RX_NOTCH_HOP; /* rad per sample */
            f->rate += NOTCH_FLL_I * err;
            f->dphi += NOTCH_FLL_P * err + f->rate;
            f->f_hz = (float)(f->dphi * s->fs / (2.0 * M_PI));
            double fn = line_freq(s, best);
            if (fabs(fn - f->f_hz) > NOTCH_RESEED_HZ) { /* lost it */
                line_set_freq(f, fn, s->fs);
                f->rate = 0.0;
            }
        } else {
            /* keep the reference one hop old even while the line is not
             * seen, so the next turn measured is over one hop, not several
             * divided by one (review of upstream PR 703) */
            f->p_re = f->a_re;
            f->p_im = f->a_im;
            if (++f->miss >= NOTCH_RELEASE) {
                f->active = false;
                s->released++;
            }
        }
    }

    /* new lines */
    for (int k = kmin; k <= kmax; k++) {
        float m = min_hold(s, k);
        if (m <= min_hold(s, k - 1) || m < min_hold(s, k + 1)) continue;
        float nb = neighbourhood(s, k);
        if (!(m > on_ratio * nb) || nb <= 0.0f || m < floor_pw) continue;
        double f_hz = line_freq(s, k);
        if (fabs(f_hz - k * bin_hz) > bin_hz) continue; /* the phase and the peak disagree */
        bool have = false;
        for (int i = 0; i < RX_NOTCH_MAX; i++)
            if (s->n[i].active && fabs(s->n[i].f_hz - f_hz) < 3.0 * bin_hz) have = true;
        if (have) continue;
        for (int i = 0; i < RX_NOTCH_MAX; i++)
            if (!s->n[i].active) {
                /* seed it from the samples before the newest, which the
                 * canceller is about to process itself */
                float seed[NOTCH_SEED_LEN];
                for (int q = 0; q < NOTCH_SEED_LEN; q++)
                    seed[q] = s->frame[(s->nsamp - 1 - NOTCH_SEED_LEN + q) % RX_NOTCH_NFFT];
                rx_notch_line_start(&s->n[i], f_hz, s->fs, seed, NOTCH_SEED_LEN);
                s->engaged++;
                break;
            }
    }
}

int rx_notch_process_into(rx_notch_t *s, const int16_t *in, int16_t *out, int n)
{
    if (!s || !s->on) {
        if (out != in && n > 0)
            memcpy(out, in, sizeof(int16_t) * (size_t)n);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        float x = (float)in[i];
        /* the last NFFT samples, as a ring */
        s->frame[s->nsamp % RX_NOTCH_NFFT] = x;
        s->nsamp++;
        if (++s->fill >= RX_NOTCH_HOP && s->nsamp >= RX_NOTCH_NFFT) {
            spectrum(s);
            s->fill = 0;
        }
        /* With no notch engaged y stays the input sample, bit for bit. */
        double y = x;
        for (int q = 0; q < RX_NOTCH_MAX; q++) {
            rx_notch_filter_t *f = &s->n[q];
            if (!f->active) continue;
            y = rx_notch_line_run(f, y);
        }
        if (y > 32767.0) y = 32767.0;
        if (y < -32768.0) y = -32768.0;
        out[i] = (int16_t)lrint(y);
    }
    return rx_notch_active(s, NULL, 0);
}

int rx_notch_process(rx_notch_t *s, int16_t *x, int n)
{
    return rx_notch_process_into(s, x, x, n);
}
