/* rx_notch -- automatic notch for steady carriers in captured audio.
 *
 * A carrier inside the passband (a broadcast heterodyne, a birdie, someone
 * tuning) does more than cover the OFDM carriers under it: it captures the
 * demodulator's frequency tracker, which sums the pilots of all carriers, and
 * above about the signal's own level it stops acquisition altogether.  This
 * module finds lines that stay on one frequency for a second, measures the
 * frequency to a fraction of a hertz, and removes each with a narrow notch,
 * before any decoder sees the audio (docs/RX-NOTCH-FINDINGS.md).
 *
 * Nothing Mercury transmits stays on one frequency that long except the ATU
 * tuning carrier (TUNE), which nothing needs to decode: a station tuning up on
 * the channel is notched like any other carrier, and a notch is released 2 s
 * after its line has gone.
 *
 * Two limits worth knowing.  A line is engaged only after a full second of
 * history (RX_NOTCH_HIST spectra), so a carrier that appears in the middle of
 * a session costs about one second of audio, usually the frame on the air
 * then.  And at most RX_NOTCH_MAX (4) lines are cancelled: a new line takes
 * the first free slot, found lowest frequency first, and a fifth line gets
 * none even if it is stronger than one of the four.
 *
 * Only the decoders get the notched audio.  The channel-busy detector and
 * the waterfall must keep seeing carriers (a steady carrier is someone on the
 * channel), so the caller keeps the captured audio as it was and passes the
 * notch a separate output buffer (rx_notch_process_into()).
 *
 * All state is in the rx_notch_t: one per audio stream, no globals.  No
 * dependencies beyond libm, so it is unit-testable alone.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RX_NOTCH_H
#define RX_NOTCH_H

#include <stdbool.h>
#include <stdint.h>

#define RX_NOTCH_NFFT   1024  /* 128 ms at 8 kHz: 7.8 Hz bins                  */
#define RX_NOTCH_HOP    512   /* a spectrum every 64 ms                        */
#define RX_NOTCH_HIST   16    /* spectra a line must persist through: 1 s      */
#define RX_NOTCH_MAX    4     /* simultaneous notches                          */
#define RX_NOTCH_NBINS  (RX_NOTCH_NFFT / 2 + 1)

/* One line's canceller: an oscillator at the line's frequency and the line's
 * complex envelope, tracked by a one-pole average.  A change of frequency
 * changes only the oscillator's phase step, never the phase or the envelope,
 * so following a drifting line costs no transient (docs/RX-NOTCH-FINDINGS.md). */
typedef struct {
    bool   active;
    float  f_hz;              /* the frequency being notched                   */
    int    miss;              /* consecutive spectra without the line          */
    double phi, dphi;         /* oscillator phase and step, radians            */
    double alpha;             /* the envelope average's weight per sample      */
    double rate;              /* the frequency lock's integrator, rad/sample   */
    double a_re, a_im;        /* complex envelope of the line                  */
    double p_re, p_im;        /* the envelope at the previous spectrum         */
} rx_notch_filter_t;

typedef struct {
    bool   on;
    int    fs;

    float  frame[RX_NOTCH_NFFT];           /* the last NFFT input samples      */
    int    fill;                           /* samples since the last spectrum  */
    uint64_t nsamp;

    float  hist[RX_NOTCH_HIST][RX_NOTCH_NBINS];  /* per-spectrum power         */
    float  ph[RX_NOTCH_NBINS];             /* phase of the previous spectrum   */
    float  dph_re[RX_NOTCH_NBINS];         /* averaged phase advance per hop,  */
    float  dph_im[RX_NOTCH_NBINS];         /*   as a vector                    */
    int    hpos, hcount;

    float  hann[RX_NOTCH_NFFT];            /* the spectrum's window, once      */

    rx_notch_filter_t n[RX_NOTCH_MAX];
    uint64_t engaged, released;            /* counters                         */
} rx_notch_t;

/* A notch on the heap (the struct is about 43 kB), or NULL when on is false:
 * off, nothing is allocated, and a caller that holds NULL calls nothing.
 * Also NULL if the allocation fails. */
rx_notch_t *rx_notch_new(bool on, int fs);
void rx_notch_free(rx_notch_t *s);

/* For a caller that owns the storage.  on = false: rx_notch_process() leaves
 * the buffer alone. */
void rx_notch_init(rx_notch_t *s, bool on, int fs);

/* No delay.  in is read and never written; out gets the notched audio (out
 * may be in, for in place).  Returns the number of notches active after the
 * call.  s == NULL or off: out is a copy of in (nothing is written when out is
 * in). */
int rx_notch_process_into(rx_notch_t *s, const int16_t *in, int16_t *out, int n);

/* In place: rx_notch_process_into(s, x, x, n). */
int rx_notch_process(rx_notch_t *s, int16_t *x, int n);

/* One canceller on its own, for tests: start a line at f_hz with its envelope
 * from the last n samples of hist (n >= 1), then cancel it sample by sample.
 * The frequency lock that rx_notch_process() adds on top is not applied. */
void rx_notch_line_start(rx_notch_filter_t *f, double f_hz, int fs, const float *hist, int n);
double rx_notch_line_run(rx_notch_filter_t *f, double x);

/* The frequencies being notched; returns how many (at most max). */
int rx_notch_active(const rx_notch_t *s, float *f_hz, int max);

#endif
