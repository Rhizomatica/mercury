/* OFDM framing for the Mercury MFSK mode — pure-C port of v1 cl_ofdm subset.
 *
 * Copyright (C) 2022-2024 Fadi Jerji (original C++ implementation)
 * Copyright (C) 2026 Rhizomatica (C port)
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mfsk_ofdm.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>

void ofdm_frame_init(ofdm_frame_t *o, int Nfft, int Nc, double gi, int start_shift)
{
    o->Nfft = Nfft;
    o->Nc = Nc;
    o->Ngi = (int)(Nfft * gi);
    o->start_shift = start_shift;
}

/* Every smaller radix-2 stage uses a stride through the same roots.
 * Share them between the concurrent call listener and payload decoders. */
enum { FFT_MAX = 1024 };
static pthread_once_t fft_once = PTHREAD_ONCE_INIT;
static double complex roots[FFT_MAX / 2];
static unsigned short reversed[FFT_MAX];

static void init_fft(void)
{
    /* Reverse ten bits. Smaller transforms look up i * (FFT_MAX/n). */
    for (int k = 1; k < FFT_MAX; k++)
        reversed[k] = (reversed[k / 2] >> 1) + (k & 1) * (FFT_MAX / 2);
    for (int k = 0; k < FFT_MAX / 2; k++)
    {
        double angle = 2 * M_PI * k / FFT_MAX;
        roots[k] = cos(angle) - I * sin(angle);
    }
}

/* Same radix-2 butterflies, bottom up. Bit-reversed input replaces the
 * recursive even/odd copies (a 1024-complex scratch array per level). */
static void rfft(const double complex *in, double complex *v, int n, int inverse)
{
    assert(n > 0 && n <= FFT_MAX && (n & (n - 1)) == 0);
    if (n == 1) { v[0] = in[0]; return; }
    pthread_once(&fft_once, init_fft);
    int stride = FFT_MAX / n, len = 2;
    if (in == v)
    {
        for (int i = 1; i < n; i++)
        {
            int j = reversed[i * stride];
            if (i < j)
            {
                double complex t = v[i];
                v[i] = v[j];
                v[j] = t;
            }
        }
    }
    else
    {
        /* Adjacent outputs take inputs half a transform apart. Combine
         * bit reversal and the first (unity root) stage as we copy. */
        for (int i = 0; i < n; i += 2)
        {
            int j = reversed[i * stride];
            double complex a = in[j], b = in[j + n / 2];
            v[i] = a + b;
            v[i + 1] = a - b;
        }
        len = 4;
    }

    for (; len <= n; len *= 2)
    {
        int half = len / 2, step = FFT_MAX / len;
        for (int base = 0; base < n; base += len)
            for (int m = 0; m < half; m++)
            {
                double complex w = roots[m * step];
                double complex even = v[base + m];
                double complex odd = (inverse ? conj(w) : w) * v[base + m + half];
                v[base + m] = even + odd;
                v[base + m + half] = even - odd;
            }
    }
}

void ofdm_fft(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    rfft(in, out, o->Nfft, 0);
    const double scale = 1.0 / o->Nfft;   /* exact: power of two */
    for (int i = 0; i < o->Nfft; i++) out[i] *= scale;
}

void ofdm_ifft(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    rfft(in, out, o->Nfft, 1);                                         /* unnormalized */
}

void ofdm_zero_padder(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    int Nfft = o->Nfft, Nc = o->Nc, ss = o->start_shift;
    for (int j = 0; j < Nc/2; j++) out[j + Nfft - Nc/2] = in[j];
    for (int j = 0; j < ss; j++) out[j] = 0;
    for (int j = Nc/2 + ss; j < Nfft - Nc/2; j++) out[j] = 0;
    for (int j = Nc/2; j < Nc; j++) out[j - Nc/2 + ss] = in[j];
}

void ofdm_zero_depadder(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    int Nfft = o->Nfft, Nc = o->Nc, ss = o->start_shift;
    for (int j = 0; j < Nc/2; j++) out[j] = in[j + Nfft - Nc/2];
    for (int j = Nc/2; j < Nc; j++) out[j] = in[j - Nc/2 + ss];
}

void ofdm_gi_adder(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    int Nfft = o->Nfft, Ngi = o->Ngi;
    for (int j = 0; j < Nfft; j++) out[j + Ngi] = in[j];
    for (int j = 0; j < Ngi; j++) out[j] = in[j + Nfft - Ngi];
}

void ofdm_gi_remover(const ofdm_frame_t *o, const double complex *in, double complex *out)
{
    for (int j = 0; j < o->Nfft; j++) out[j] = in[j + o->Ngi];
}
