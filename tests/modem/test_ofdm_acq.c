/*
 * OFDM burst acquisition: FFT search must equal the brute-force search
 *
 * The joint timing/frequency search in ofdm.c used to evaluate every
 * (frequency hypothesis, timing offset) pair with a direct dot product, and on
 * an idle receiver that measured 90 % of all RX CPU (issue #162).  It is now
 * computed as an FFT cross-correlation, which is the same quantity by a
 * different route.
 *
 * "Same quantity by a different route" is exactly the kind of claim that
 * rots.  Acquisition is what sets the fringe floor for every DATAC mode, so a
 * fast path that silently picks a different peak — or picks the right peak
 * only on clean signals — would cost sensitivity where we can least afford it
 * and would not show up in any functional test.
 *
 * So: run the real modem over the same audio twice, once with each path, and
 * require the outcomes to match exactly.  freedv_set_acq_fft_enable() exists
 * for this.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "freedv_api.h"

#define FS 8000

static uint64_t s_rng;
static double urand(void)
{
    s_rng = s_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)((s_rng >> 11) & 0x1FFFFFFFFFFFFFULL) / (double)0x20000000000000ULL;
}
static double gauss(void)
{
    double u1 = urand(), u2 = urand();
    if (u1 < 1e-300) u1 = 1e-300;
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

void setUp(void)    { s_rng = 0xACC0; }
void tearDown(void) { }

/* One burst (preamble, a frame of random payload with its CRC, postamble) of
 * `mode`, scaled clear of the int16 rail, with noise for `snr_db` (SNR3k)
 * added.  Returns its length; *sigma is the noise's, for the audio around it. */
static int make_burst(int mode, double snr_db, unsigned seed, short **out, double *sigma,
                      unsigned char *expected, int delay, double ratio)
{
    struct freedv *tx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    freedv_set_frames_per_burst(tx, 1);

    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx    = freedv_get_n_tx_modem_samples(tx);
    int npre   = freedv_get_n_tx_preamble_modem_samples(tx);
    int npost  = freedv_get_n_tx_postamble_modem_samples(tx);
    short *burst = malloc(sizeof(short) * (size_t)(npre + ntx + npost + 8));
    unsigned char *payload = malloc((size_t)nbytes);
    TEST_ASSERT_NOT_NULL(burst);

    s_rng = seed;
    for (int i = 0; i < nbytes - 2; i++)
        payload[i] = (unsigned char)(urand() * 256.0);
    unsigned short crc = freedv_gen_crc16(payload, nbytes - 2);
    payload[nbytes - 2] = (unsigned char)(crc >> 8);
    payload[nbytes - 1] = (unsigned char)(crc & 0xff);
    if (expected) memcpy(expected, payload, (size_t)nbytes);

    int k = 0;
    k += freedv_rawdatapreambletx(tx, burst + k);
    freedv_rawdatatx(tx, burst + k, payload);
    k += ntx;
    k += freedv_rawdatapostambletx(tx, burst + k);

    /* Mix the echo before measuring burst power. Walk backwards so each
     * delayed sample still comes from the original waveform. */
    if (delay > 0) {
        for (int i = k - 1; i >= 0; i--) {
            double echo = i >= delay ? ratio * burst[i - delay] : 0;
            burst[i] = (short)lrint((burst[i] + echo) / (1.0 + ratio));
        }
    }

    /* Normalise then add noise, so signal+noise cannot clip the int16 rail —
     * clipping would make the two paths differ for a reason unrelated to the
     * search (see utils/acquire_vs_decode). */
    double ps = 0.0, pk = 0.0;
    for (int i = 0; i < k; i++) {
        ps += (double)burst[i] * burst[i];
        if (fabs((double)burst[i]) > pk) pk = fabs((double)burst[i]);
    }
    ps /= k;
    double g = 4000.0 / pk;
    for (int i = 0; i < k; i++) burst[i] = (short)lrint(burst[i] * g);
    ps *= g * g;

    *sigma = sqrt(ps / (pow(10.0, snr_db / 10.0) * (3000.0 / (FS / 2.0))));
    for (int i = 0; i < k; i++) {
        double v = burst[i] + *sigma * gauss();
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        burst[i] = (short)lrint(v);
    }
    free(payload);
    freedv_close(tx);
    *out = burst;
    return k;
}

static short noise_sample(double sigma)
{
    double v = sigma * gauss();
    if (v >  32767.0) v =  32767.0;
    if (v < -32768.0) v = -32768.0;
    return (short)lrint(v);
}

/* Push one noisy burst through a decoder and report what happened.
 * acquired: reached full sync.  delivered: frame out with the CRC intact. */
static void run_path(int mode, bool fft_en, double snr_db, unsigned seed,
                     int *acquired, int *delivered, float *snr_est, int delay, double ratio)
{
    struct freedv *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(rx, 1);
    freedv_set_acq_fft_enable(rx, fft_en);

    short *burst;
    double sigma;
    int nbytes = freedv_get_bits_per_modem_frame(rx) / 8;
    unsigned char expected[nbytes];
    int k = make_burst(mode, snr_db, seed, &burst, &sigma, expected, delay, ratio);
    int n = k;
    unsigned char *out = malloc((size_t)nbytes + 8);
    TEST_ASSERT_NOT_NULL(out);

    freedv_set_sync(rx, FREEDV_SYNC_UNSYNC);
    int pos = 0, sync = 0, got = 0;
    while (pos < k + n) {
        int nin = freedv_nin(rx);
        short chunk[8192];
        if (nin < 0 || nin > (int)(sizeof(chunk) / sizeof(chunk[0]))) break;
        for (int i = 0; i < nin; i++)
            chunk[i] = pos + i < k ? burst[pos + i] : noise_sample(sigma);
        pos += nin;
        int nb = (int)freedv_rawdatarx(rx, out, chunk);
        int st = freedv_get_rx_status(rx);
        if (st & FREEDV_RX_SYNC) sync = 1;
        if (nb > 0 && !(st & FREEDV_RX_BIT_ERRORS)) {
            TEST_ASSERT_EQUAL_INT(nbytes, nb);
            TEST_ASSERT_EQUAL_MEMORY(expected, out, nbytes - 2);
            int sync_i;
            if (snr_est) freedv_get_modem_stats(rx, &sync_i, snr_est);
            got = 1;
        }
    }

    *acquired = sync;
    *delivered = got;
    free(burst); free(out);
    freedv_close(rx);
}

static void run_one(int mode, bool fft_en, double snr_db, unsigned seed,
                    int *acquired, int *delivered, float *snr_est)
{
    run_path(mode, fft_en, snr_db, seed, acquired, delivered, snr_est, 0, 0);
}

/* Across modes and down to where acquisition is genuinely failing, the two
 * paths must agree burst for burst -- including on the bursts that FAIL.
 * Agreeing only where the signal is strong would prove nothing: the whole
 * question is whether the fast search holds up at the fringe. */
void test_acq_fft_matches_brute_force(void)
{
    const int modes[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15,
                          FREEDV_MODE_DATAC4,  FREEDV_MODE_DATAC3 };
    const double snrs[] = { -4.0, -9.0, -11.0, -13.0 };

    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        for (unsigned s = 0; s < sizeof(snrs) / sizeof(snrs[0]); s++) {
            for (unsigned trial = 0; trial < 4; trial++) {
                unsigned seed = 0x5EED + trial * 977u + s * 31u + m * 7u;
                int a_fft, d_fft, a_bf, d_bf;
                run_one(modes[m], true,  snrs[s], seed, &a_fft, &d_fft, NULL);
                run_one(modes[m], false, snrs[s], seed, &a_bf,  &d_bf, NULL);

                char msg[128];
                snprintf(msg, sizeof(msg),
                         "mode idx %u, SNR %.0f dB, trial %u: acquisition differs",
                         m, snrs[s], trial);
                TEST_ASSERT_EQUAL_INT_MESSAGE(a_bf, a_fft, msg);
                TEST_ASSERT_EQUAL_INT_MESSAGE(d_bf, d_fft, msg);
            }
        }
    }
}

/* A receiver left synced part-way into a burst -- a payload decoder switched
 * away to another mode mid-frame, then switched back -- resumes demodulating
 * that frame with whatever audio comes next.  When the next real burst starts
 * within the rest of the stale frame, its preamble goes by unseen.  On air
 * that lost a DATAC17 round the recording decodes at SNR 7.3: the round came
 * 0.8 s after the receiver moved to its rung.  The modem now unsyncs a
 * decoder that holds a sync when it binds it (rx_decoder_bind_mode), as here.
 *
 * Burst A is cut 30 % in, then burst B after `gap` of noise.  B must arrive
 * after the unsync in every case, down to no gap at all (UNSYNC zeroes rxbuf,
 * which once starved acquisition) -- and, without it, be lost in at least
 * one, or this test would not be testing anything. */
static int stale_then_burst(int mode, unsigned seed, bool unsync, int gap)
{
    struct freedv *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(rx, 1);
    short *a, *b;
    double sa, sb;
    int ka = make_burst(mode, 10.0, seed, &a, &sa, NULL, 0, 0);
    int kb = make_burst(mode, 10.0, seed + 1, &b, &sb, NULL, 0, 0);
    int cut = ka * 3 / 10, tail = FS * 2;
    int total = cut + gap + kb + tail;
    short *audio = malloc(sizeof(short) * (size_t)total);
    TEST_ASSERT_NOT_NULL(audio);
    for (int i = 0; i < total; i++) {
        int j = i - cut - gap;
        audio[i] = i < cut ? a[i] : j >= 0 && j < kb ? b[j] : noise_sample(sb);
    }
    unsigned char *out = malloc((size_t)freedv_get_bits_per_modem_frame(rx) / 8 + 8);
    int pos = 0, got = 0;
    bool rebound = false;
    while (pos < total) {
        if (!rebound && pos >= cut) {           /* the receiver comes back to this mode */
            int held = 0;
            freedv_get_modem_stats(rx, &held, NULL);
            if (unsync && held) freedv_set_sync(rx, FREEDV_SYNC_UNSYNC);
            rebound = true;
        }
        int nin = freedv_nin(rx);
        if (nin < 0 || pos + nin > total) break;
        int nb = (int)freedv_rawdatarx(rx, out, audio + pos);
        pos += nin;
        if (pos > cut + gap && nb > 0 && !(freedv_get_rx_status(rx) & FREEDV_RX_BIT_ERRORS))
            got = 1;
    }
    free(a); free(b); free(audio); free(out);
    freedv_close(rx);
    return got;
}

void test_unsync_after_a_stale_sync_finds_the_next_burst(void)
{
    const int modes[] = { FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17 };
    const int gaps[] = { 0, FS * 8 / 10 };   /* none, and the on-air turnaround */
    int lost_without = 0;
    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        for (unsigned g = 0; g < sizeof(gaps) / sizeof(gaps[0]); g++) {
            unsigned seed = 0x57A1E + g * 131u + m * 17u;
            char msg[96];
            snprintf(msg, sizeof(msg), "mode idx %u, gap %d: burst lost after the unsync", m, gaps[g]);
            TEST_ASSERT_TRUE_MESSAGE(stale_then_burst(modes[m], seed, true, gaps[g]), msg);
            lost_without += !stale_then_burst(modes[m], seed, false, gaps[g]);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(lost_without > 0, "a stale sync never lost the burst: the test proves nothing");
}

/* A postamble sync backs rxbufst up to the start of its packet, np frames
 * into the past.  An UNSYNC then (the modem does one on rebind, and one on the
 * payload decoder after every control frame, #223) used to leave it there:
 * the search went on over audio ~4 s old, and the next postamble backed it up
 * again, below rxbuf -- the SIGSEGV PR #455's sweep hit at threshold 0.25.
 *
 * Burst A without its preamble, so only its postamble can find it; UNSYNC as
 * soon as that sync holds; then burst B after `gap` of noise.  B must come out
 * within a second of its end. */
static int postamble_unsync_then_burst(int mode, unsigned seed, int gap, int *held_seen)
{
    struct freedv *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(rx, 1);
    short *a, *b;
    double sa, sb;
    int ka = make_burst(mode, 10.0, seed, &a, &sa, NULL, 0, 0);
    int kb = make_burst(mode, 10.0, seed + 1, &b, &sb, NULL, 0, 0);
    int skip = freedv_get_n_tx_preamble_modem_samples(rx);
    int la = ka - skip, tail = FS * 6;
    int total = la + gap + kb + tail;
    short *audio = malloc(sizeof(short) * (size_t)total);
    TEST_ASSERT_NOT_NULL(audio);
    for (int i = 0; i < total; i++) {
        int j = i - la - gap;
        audio[i] = i < la ? a[skip + i] : j >= 0 && j < kb ? b[j] : noise_sample(sb);
    }
    unsigned char *out = malloc((size_t)freedv_get_bits_per_modem_frame(rx) / 8 + 8);
    int pos = 0, got_at = -1;
    bool unsynced = false;
    *held_seen = 0;
    while (pos < total) {
        int nin = freedv_nin(rx);
        if (nin < 0 || pos + nin > total) break;  /* a postamble sync asks for 0 */
        int nb = (int)freedv_rawdatarx(rx, out, audio + pos);
        pos += nin;
        int st = freedv_get_rx_status(rx);
        if (!unsynced && (st & (FREEDV_RX_TRIAL_SYNC | FREEDV_RX_SYNC))) {
            *held_seen = 1;
            freedv_set_sync(rx, FREEDV_SYNC_UNSYNC);
            unsynced = true;
            continue;
        }
        if (unsynced && got_at < 0 && pos > la + gap && nb > 0 && !(st & FREEDV_RX_BIT_ERRORS))
            got_at = pos;
    }
    free(a); free(b); free(audio); free(out);
    freedv_close(rx);
    return got_at >= 0 && got_at <= la + gap + kb + FS;
}

void test_unsync_after_a_postamble_sync_finds_the_next_burst(void)
{
    const int modes[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC3 };
    const int gaps[] = { FS * 8 / 10, FS * 2 };
    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        for (unsigned g = 0; g < sizeof(gaps) / sizeof(gaps[0]); g++) {
            int held;
            char msg[96];
            int ok = postamble_unsync_then_burst(modes[m], 0x9057 + g * 131u + m * 17u, gaps[g], &held);
            snprintf(msg, sizeof(msg), "mode idx %u, gap %d: the postamble never synced", m, gaps[g]);
            TEST_ASSERT_TRUE_MESSAGE(held, msg);
            snprintf(msg, sizeof(msg), "mode idx %u, gap %d: next burst late or lost", m, gaps[g]);
            TEST_ASSERT_TRUE_MESSAGE(ok, msg);
        }
    }
}

/* Two bursts of two packets. Lose the first preamble: the postamble
 * recovers packet 1, but must not keep the receiver synced through
 * packet 2's preamble. There is no external reset between bursts. */
void test_postamble_ends_a_multi_packet_burst(void)
{
    struct freedv *tx = freedv_open(FREEDV_MODE_QAM16C2);
    struct freedv *rx = freedv_open(FREEDV_MODE_QAM16C2);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(tx, 2);
    freedv_set_frames_per_burst(rx, 2);
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int pre = freedv_get_n_tx_preamble_modem_samples(tx);
    int data = freedv_get_n_tx_modem_samples(tx);
    int post = freedv_get_n_tx_postamble_modem_samples(tx);
    TEST_ASSERT_TRUE(nbytes > 2 && pre > 0 && data > 0 && post > 0);
    int gap = FS / 5;
    int total = 2 * (pre + 2 * data + post) + gap + 2 * FS;
    short *audio = calloc((size_t)total, sizeof(*audio));
    TEST_ASSERT_NOT_NULL(audio);
    unsigned char payload[4][nbytes], out[nbytes + 8];
    int pos = 0;
    for (int b = 0; b < 2; b++) {
        if (b) freedv_rawdatapreambletx(tx, audio + pos);
        pos += pre;
        for (int i = 0; i < 2; i++) {
            unsigned char *p = payload[2 * b + i];
            for (int j = 0; j < nbytes - 2; j++) p[j] = (unsigned char)(urand() * 256.0);
            uint16_t crc = freedv_gen_crc16(p, nbytes - 2);
            p[nbytes - 2] = (unsigned char)(crc >> 8);
            p[nbytes - 1] = (unsigned char)crc;
            freedv_rawdatatx(tx, audio + pos, p);
            pos += data;
        }
        pos += freedv_rawdatapostambletx(tx, audio + pos);
        if (!b) pos += gap;
    }
    freedv_close(tx);

    int next = 1, stalled = 0;
    bool rewound = false;
    for (pos = 0; pos < total;) {
        int nin = freedv_nin(rx);
        TEST_ASSERT_TRUE(nin >= 0);
        if (pos + nin > total) break;
        if (nin) {
            stalled = 0;
        } else {
            rewound = true;
            stalled++;
            TEST_ASSERT_TRUE(stalled <= data / pre + 1);
        }
        int nb = (int)freedv_rawdatarx(rx, out, audio + pos);
        pos += nin;
        if (!nb || (freedv_get_rx_status(rx) & FREEDV_RX_BIT_ERRORS)) continue;
        TEST_ASSERT_TRUE(next < 4);
        TEST_ASSERT_EQUAL_INT(nbytes, nb);
        TEST_ASSERT_EQUAL_MEMORY(payload[next], out, nbytes - 2);
        next++;
    }
    free(audio);
    freedv_close(rx);
    TEST_ASSERT_TRUE(rewound);
    TEST_ASSERT_EQUAL_INT(4, next);
}

/* A 1 ms echo, 2 dB below the direct path, changes the pilot
 * envelope. Check both this path and flat AWGN at the same S/N. */
void test_datac1_burst_meter(void)
{
    for (int delay = 0; delay <= 8; delay += 8) {
        float sum = 0;
        for (unsigned i = 0; i < 6; i++) {
            int acquired, delivered;
            float db = 0;
            run_path(FREEDV_MODE_DATAC1, true, 18.0, 0xD1F1 + 977u * i,
                     &acquired, &delivered, &db, delay, pow(10.0, -2.0 / 20));
            TEST_ASSERT_TRUE(delivered);
            sum += db;
        }
        TEST_ASSERT_FLOAT_WITHIN(1.0f, 18.0f, sum / 6);
    }
}

/* SNR3k from burst RMS power, not a tone at the same peak. DATAC1's
 * two-pilot mean heard the preamble here but lost the payload. Check
 * the SNR delivered with the decoded frame, not the one at first sync. */
void test_datac1_at_zero_db(void)
{
    int received = 0;
    float sum = 0.0f;
    for (unsigned trial = 0; trial < 8; trial++) {
        int acquired, delivered;
        float db = 0.0f;
        run_one(FREEDV_MODE_DATAC1, true, 0.0, 0x5EED + 977u * trial,
                &acquired, &delivered, &db);
        if (delivered) {
            received++;
            sum += db;
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(7, received);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 0.0f, sum / received);
}

static void check_pilot_snr(int mode, float target)
{
    int received = 0;
    float sum = 0.0f;
    for (unsigned trial = 0; trial < 8; trial++) {
        int acquired, delivered;
        float db = 0.0f;
        run_one(mode, true, target, 0xDADA + 701u * trial,
                &acquired, &delivered, &db);
        if (delivered) {
            received++;
            sum += db;
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(7, received);
    TEST_ASSERT_FLOAT_WITHIN(0.6f, target, sum / received);
}

void test_qam16c2_pilot_paths(void)
{
    check_pilot_snr(FREEDV_MODE_QAM16C2, 8.5f);
    check_pilot_snr(FREEDV_MODE_QAM16C2, 19.0f);
}

void test_qam16c2w_pilot_paths(void)
{
    check_pilot_snr(FREEDV_MODE_QAM16C2W, 9.5f);
    check_pilot_snr(FREEDV_MODE_QAM16C2W, 19.0f);
}

/* A 3.5 ms echo inside the 4 ms cyclic prefix. The five-carrier
 * smoother alone finds each preamble but loses every payload. */
static void check_datac17_echo(int mode)
{
    int received = 0;
    for (unsigned trial = 0; trial < 6; trial++) {
        int acquired, delivered;
        run_path(mode, true, 8.0, 0x7654u + 577u * trial,
                 &acquired, &delivered, NULL, 28, 0.8);
        received += delivered;
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(5, received);
}

void test_datac17_pilot_residual(void)
{
    check_datac17_echo(FREEDV_MODE_DATAC17);
    check_pilot_snr(FREEDV_MODE_DATAC17, 3.0f);
    check_pilot_snr(FREEDV_MODE_DATAC17, 17.0f);
}

void test_datac17w_pilot_residual(void)
{
    check_datac17_echo(FREEDV_MODE_DATAC17W);
    check_pilot_snr(FREEDV_MODE_DATAC17W, 3.5f);
    check_pilot_snr(FREEDV_MODE_DATAC17W, 17.0f);
}

static void check_echo_meter(int mode, int delay, double relative_db,
                             double target, float min_reading)
{
    float sum = 0;
    int hits = 0;
    for (unsigned i = 0; i < 8; i++) {
        int acquired, delivered;
        float db = 0;
        run_path(mode, true, target, 0xD167 + 977u * i, &acquired,
                 &delivered, &db, delay, pow(10.0, relative_db / 20));
        if (delivered) {
            TEST_ASSERT_LESS_OR_EQUAL_FLOAT(25.0f, db);
            sum += db;
            hits++;
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(7, hits);
    TEST_ASSERT_GREATER_THAN_FLOAT(min_reading, sum / hits);
}

/* With a 0.75 ms echo the old meter read below the 11.5 dB
 * threshold for trying QAM16, despite a 16 dB verified burst. */
void test_datac17_short_echo_meter(void)
{
    const int modes[] = { FREEDV_MODE_DATAC17, FREEDV_MODE_DATAC17W };
    for (int i = 0; i < 2; i++) {
        check_echo_meter(modes[i], 6, -2, 16, 13);
        check_echo_meter(modes[i], 6, -2, 24, 18);
        check_echo_meter(modes[i], 1, -2, 24, 19);
    }
}

/* A 3 ms echo 18 dB down has less than 2% of the direct path's
 * power. Check the meter near the fit cutoff: an otherwise strong
 * burst should still clear each bandwidth's line for trying 16-QAM. */
void test_datac17_weak_echo_meter(void)
{
    check_echo_meter(FREEDV_MODE_DATAC17, 24, -18, 19, 11.5f);
    check_echo_meter(FREEDV_MODE_DATAC17W, 24, -18, 19, 13.5f);
}

/* Two strong, close paths can pull the first delay away from its
 * true value. A weak path on a good link should not look like noise
 * and keep the peer below the 18 dB threshold for trying 64-QAM. */
void test_qam16_close_paths(void)
{
    check_echo_meter(FREEDV_MODE_QAM16C2, 8, -0.5, 13, 8);
    check_echo_meter(FREEDV_MODE_QAM16C2W, 8, -0.5, 13, 8);
}

/* A strong delayed path leaves deep notches in 16-QAM. Overconfident
 * LLRs there can cost an otherwise recoverable LDPC word. */
void test_qam16_two_ms_echo(void)
{
    int hits = 0;
    for (unsigned i = 0; i < 16; i++) {
        int acquired, delivered;
        float db = 0;
        run_path(FREEDV_MODE_QAM16C2, true, 13, 0xD167 + 977u * i,
                 &acquired, &delivered, &db, 16, pow(10.0, -2.0 / 20));
        hits += delivered;
    }
    TEST_ASSERT_GREATER_OR_EQUAL_INT(10, hits);
}

/* A 3 ms echo leaves only 1 ms of a 4 ms cyclic prefix shared.
 * Synchronising to the direct path can put the FFT into the previous
 * symbol of the echo. Also test a stronger echo: simply starting the
 * FFT later then cuts into the next symbol of the direct path. */
void test_qam16_three_ms_echo(void)
{
    const int modes[] = { FREEDV_MODE_QAM16C2, FREEDV_MODE_QAM16C2W };
    for (int i = 0; i < 2; i++) {
        for (int echo_db = -2; echo_db <= 2; echo_db += 4) {
            int hits = 0;
            float sum = 0;
            for (unsigned trial = 0; trial < 8; trial++) {
                int acquired, delivered;
                float db = 0;
                run_path(modes[i], true, 16, 0xD167 + 977u * trial, &acquired,
                         &delivered, &db, 24, pow(10.0, echo_db / 20.0));
                if (delivered) {
                    TEST_ASSERT_TRUE(acquired);
                    TEST_ASSERT_LESS_OR_EQUAL_FLOAT(25.0f, db);
                    sum += db;
                    hits++;
                }
            }
            TEST_ASSERT_GREATER_OR_EQUAL_INT(7, hits);
            TEST_ASSERT_GREATER_THAN_FLOAT(11.5f, sum / hits);
        }
    }
}

void test_qam16_weak_echo_meter(void)
{
    const int modes[] = { FREEDV_MODE_QAM16C2, FREEDV_MODE_QAM16C2W };
    for (int i = 0; i < 2; i++) {
        check_echo_meter(modes[i], 8, -15, 16, 13);
        check_echo_meter(modes[i], 8, -15, 24, 18);
        check_echo_meter(modes[i], 24, -18, 24, 18);
        check_echo_meter(modes[i], 0, 0, 27, 21);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_acq_fft_matches_brute_force);
    RUN_TEST(test_datac1_burst_meter);
    RUN_TEST(test_datac1_at_zero_db);
    RUN_TEST(test_qam16c2_pilot_paths);
    RUN_TEST(test_qam16c2w_pilot_paths);
    RUN_TEST(test_datac17_pilot_residual);
    RUN_TEST(test_datac17w_pilot_residual);
    RUN_TEST(test_datac17_short_echo_meter);
    RUN_TEST(test_datac17_weak_echo_meter);
    RUN_TEST(test_qam16_close_paths);
    RUN_TEST(test_qam16_two_ms_echo);
    RUN_TEST(test_qam16_three_ms_echo);
    RUN_TEST(test_qam16_weak_echo_meter);
    RUN_TEST(test_unsync_after_a_stale_sync_finds_the_next_burst);
    RUN_TEST(test_unsync_after_a_postamble_sync_finds_the_next_burst);
    RUN_TEST(test_postamble_ends_a_multi_packet_burst);
    return UNITY_END();
}
