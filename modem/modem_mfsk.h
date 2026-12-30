/* MFSK modem backend — non-coherent 32-MFSK weak-signal mode behind the
 * modem_backend_t vtable.
 *
 * This is backend #2: a burst codec (preamble + LDPC-coded MFSK payload +
 * postamble) that reaches ~10 dB below the OFDM data modes.  It presents the
 * same frame contract as FreeDV (opaque payload + 2-byte CRC16 in/out, bytes
 * returned only on CRC-valid) so the datalink layer is unchanged; internally
 * the RX side keeps its own sliding sample window and runs the non-coherent
 * preamble correlator + energy demod + LDPC decode.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_MODEM_MFSK_H
#define MERCURY_MODEM_MFSK_H

#include "modem_backend.h"

/* Mode integer for the MFSK fringe mode.  Chosen well clear of the FreeDV
 * mode enum (which currently tops out at QAM16C2=25) so it can never collide
 * with a codec2 mode; backend_for_mode() routes it to the MFSK backend. */
#define MERCURY_MODE_MFSK 100
/* 500 Hz geometries of the same burst (same code, frame and patterns' tone
 * lists):
 *   102  16 tones at 31.25 Hz (4 bits a 40 ms symbol), measurement only
 *   103  32 tones at 15.625 Hz (5 bits an 80 ms symbol), the floor of a
 *        BW500 session (arq_floor_mode) */
#define MERCURY_MODE_MFSK_N16 102
#define MERCURY_MODE_MFSK_N32 103
/* A 2 kHz geometry: 32 tones at 62.5 Hz (5 bits a 20 ms symbol), 531..2469
 * Hz -- the floor's burst in half its airtime, rung 1 of the BW2300 and
 * BW2750 ladders (between the floor and the OFDM rungs). */
#define MERCURY_MODE_MFSK_W2 104
/* 16 tones at 125 Hz (4 bits a 10 ms symbol: an 8 ms FFT of 64 points and a
 * 2 ms guard) on MFSK2K's band, with the rate-10/16 code: 125 bytes in
 * 4.08 s, 30.6 B/s raw where MFSK2K carries 15.2.  Level 2 of the FSK ladder
 * (arq:fsk_ladder; carousel.c, car_set_ladder). Through the real modem (300
 * bursts a point) it delivered 27.1 / 23.5 / 16.7 / 9.7 B/s at 0 / -1 / -2 /
 * -3 dB SNR3k under CCIR Poor, where MFSK2K delivered 14.9 / 14.8 / 14.6 /
 * 14.4; on white noise 96 % at -6 dB, under 1 % at -7 (acquisition: rate 1/2
 * stops within 1 dB of it). It held a 0-100 Hz frequency offset (25-30/30)
 * and a 0.999-1.001 sound-card clock (27-29/30). */
#define MERCURY_MODE_MFSK_W4 108

/* The short connect frames: a CALL or an
 * ACCEPT, 14 bytes and the CRC, on a rate-1/5 code (mfsk_ldpc_4_20, N=640)
 * where the floor pads them to its 100-byte frame at rate 1/2.  The floor's
 * geometry, preamble and patterns, a burst 2.4 times shorter:
 *   106  the 1 kHz floor's (5.44 s)
 *   107  the 500 Hz floor's (10.88 s)
 * Through the real modem (utils/mfsk_channel_sweep.sh, Watterson poor, 30
 * bursts a point) 106 decoded 22/30 at -10 dB SNR3k where the floor's frame
 * decoded 2, and 107 21/30 at -14 dB where the 500 Hz one decoded none.  A
 * long decoder still decodes a long burst right after a short one, and the
 * other way (20/20 each, -6 dB AWGN). */
#define MERCURY_MODE_MFSK_SC     106
#define MERCURY_MODE_MFSK_N32_SC 107

/* A short connect frame's mode. */
static inline int mercury_mode_is_mfsk_sc(int mode)
{
    return mode == MERCURY_MODE_MFSK_SC || mode == MERCURY_MODE_MFSK_N32_SC;
}

/* The floor whose geometry an MFSK mode has: a short connect frame's is its
* floor's, every other mode's its own. */
static inline int mercury_mode_mfsk_geom(int mode)
{
    return mode == MERCURY_MODE_MFSK_SC ? 100 : mode == MERCURY_MODE_MFSK_N32_SC ? 103 : mode;
}

/* Any of the MFSK backend's modes. */
static inline int mercury_mode_is_mfsk(int mode)
{
    return mode == MERCURY_MODE_MFSK || mode == MERCURY_MODE_MFSK_N16 || mode == MERCURY_MODE_MFSK_N32 ||
           mode == MERCURY_MODE_MFSK_W2 || mode == MERCURY_MODE_MFSK_W4 || mercury_mode_is_mfsk_sc(mode);
}

extern const modem_backend_t modem_backend_mfsk;

/* ---- Pattern ACK (Welch-Costas tone burst) helpers ----
 * A pattern ACK is a short tone burst — no preamble, no LDPC.  The datalink
 * layer (ARQ) emits one via send_pattern_ack() and detects incoming ones in
 * the RX baseband.  pattern_kind: 0 = plain ACK, 1 = ACK+TURN (break). */

/* The patterns at an MFSK mode's geometry (MERCURY_MODE_MFSK, the default,
 * _N16 or _N32), with its global lists until a session binds its own: a
 * session's floor sets it before its seed.  Safe while patterns are sent and
 * detected: each call works on one geometry, and a window that was detecting
 * at another starts over. */
void mfsk_pattern_set_geometry(int mode);
int  mfsk_pattern_geometry(void);

/* Number of pattern symbols (for buffer sizing / airtime). */
int mfsk_pattern_nsymb(void);

/* Max int16 passband samples a pattern TX produces (buffer sizing). */
int mfsk_pattern_max_tx_samples(void);

/* Generate the pattern as int16 passband; returns the sample count. */
int mfsk_pattern_tx(int16_t *out, int pattern_kind);

/* Bind the ACK and BREAK patterns to a session: from now on mfsk_pattern_tx()
 * sends, and the detectors look for, the session's lists (mfsk_session_patterns
 * of key), so another station's patterns -- every station's were the same --
 * are not taken for the peer's.  Key 0: the global lists.  Returns whether
 * session lists are in use. */
bool mfsk_pattern_set_session(uint32_t key);

/* Where the peer's patterns arrive: its carrier offset in Hz as this receiver
 * hears it (positive: above nominal), as its MFSK frames measured it.  The
 * detectors search +/-2.5 tone bins around it -- 78 Hz at the floor's 31.25 Hz
 * spacing, ~90 Hz with the half bin either side; 39 Hz, ~45, at the 500 Hz
 * floor's 15.625 Hz (MFSK_N32, BW500) -- where every MFSK frame decoder
 * searches +/-94 Hz and decodes to ~100.  Centred on 0, a link
 * 90-100 Hz off moved data and lost every pattern (on air, N3JXB and KG9NI,
 * 2026-11-23: about 100 Hz apart, 0 of 13 patterns heard).  0: centred, as
 * before.  Taken by every window at its next chunk. */
void  mfsk_pattern_set_rx_offset(float hz);
float mfsk_pattern_rx_offset(void);
/* The same with explicit lists (ack_pattern_len tones each; NULL: global). */
void mfsk_pattern_set_lists(const int *ack, const int *brk);

/* Detect a pattern ACK in an int16 passband chunk.  Returns 1 on a match and
 * sets *is_break (1 = break/ACK+TURN, 0 = plain ACK); 0 if none. */
int mfsk_pattern_detect(const int16_t *pb, int n, int *is_break);

/* ----------------------------------------------------------------------
 * Streaming detection, for a pattern arriving as a stream of chunks.
 *
 * mfsk_pattern_detect() scores every candidate start of a buffer with an FFT
 * per symbol under it, so its cost grows with the square of the window; run on
 * every chunk it once cost 4.5 s of CPU per second of audio, and then, paced
 * to a scan per burst, still about 7 % of real time, so it ran only inside
 * ACK windows.  The window now downmixes and filters each sample once and
 * feeds mfsk_stream_det (mfsk_sync.h), which does one FFT per step and scores
 * by lookup: the same scores, found as the audio arrives.
 *
 * A burst is reported once, as it ends (a few steps after its last symbol).
 * ---------------------------------------------------------------------- */
/* A pattern the window found: ACK, BREAK, or a NAV header of class k
 * (MFSK_PAT_NAV(k)); `start` is its first sample, counted from the window's
 * last reset (or creation), so a caller that knows the sample count of its
 * own last chunk knows how long ago it began. */
#define MFSK_PAT_ACK     0
#define MFSK_PAT_BREAK   1
#define MFSK_PAT_NAV(k)  (2 + (k))
typedef struct {
    int       kind;
    long long start;
    int       score;
} mfsk_pattern_ev_t;

struct mfsk_stream_det;
typedef struct {
    struct mfsk_stream_det *det;   /* created on the first push */
    const void *geom;              /* ...at this geometry (mfsk_pattern_set_geometry) */
    double  hist_re[64], hist_im[64]; /* the low-pass filter's last inputs, downmixed */
    int     hist_pos;
    long long n;                   /* samples pushed since the reset */
    unsigned gen;                  /* the pattern lists it scores (mfsk_pattern_set_session) */
    /* Events wait PAT_HOLD samples before they are reported, so that of
     * several overlapping ones -- a pattern can cross-read as another list,
     * at its threshold, a few steps apart -- only the strongest is. */
    mfsk_pattern_ev_t pend[8];
    long long pend_due[8];
    int     npend;
    long long last_start;          /* the last event reported, and its score */
    int     last_score;
    /* The rotation that brings a peer off frequency back to the tones the
     * detector expects (mfsk_pattern_set_rx_offset): its phasor and step. */
    float   rot_hz;
    double  rot_re, rot_im, rot_dre, rot_dim;
} mfsk_pattern_window_t;

/* Push `n` samples; up to maxev events are written.  Returns how many. */
int  mfsk_pattern_window_events(mfsk_pattern_window_t *w, const int16_t *pcm, int n,
                                mfsk_pattern_ev_t *ev, int maxev);
/* Samples pushed since the reset (the clock `start` runs on). */
long long mfsk_pattern_window_samples(const mfsk_pattern_window_t *w);

/* The NAV header of class k (mfsk.h), int16 passband; returns the sample
 * count (mfsk_pattern_max_tx_samples()). */
int  mfsk_nav_tx(int16_t *out, int cls);

/* Push `n` samples; returns 1 when an ACK or BREAK is found (is_break set),
 * ignoring NAV headers.  Never fails hard: without memory it cannot detect. */
int  mfsk_pattern_window_push(mfsk_pattern_window_t *w, const int16_t *pcm, int n,
                              int *is_break);

/* Discard buffered audio.  Call when a NEW pattern becomes due: the window
 * holds over a second, and a burst left unmatched by the previous exchange --
 * the gate closed first, or the scan had not come round -- would otherwise be
 * found by the next scan and reported as THIS frame's ACK, advancing the
 * sender past a frame the peer never received. */
void mfsk_pattern_window_reset(mfsk_pattern_window_t *w);

/* Free the window's buffer (safe on a zeroed or already-freed window). */
void mfsk_pattern_window_free(mfsk_pattern_window_t *w);

/* The carrier hits carrier sense made (preamble starts, in input samples; the last 16,
 * oldest first), for the tests.  Returns how many were written to out (the latest `max`
 * of them if there are more). */
int mfsk_carrier_hits(void *ctx, long *out, int max);

/* Hold a carrier at an input sample, as a phantom hit would be (for the tests). */
void mfsk_carrier_plant(void *ctx, long input_sample);

#endif /* MERCURY_MODEM_MFSK_H */
