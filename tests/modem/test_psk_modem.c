/* PSK modem-backend round trip: a frame through the vtable, its audio fed to
 * the receiver in nin-sized chunks (as the modem's RX funnel does), the exact
 * frame back; the session CRC seed; a reset drops a cut frame; noise never
 * decodes.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "modem_psk.h"
#include "psk/mpsk.h"
#include "freedv_api.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const modem_backend_t *be;
static void *ctx;

void setUp(void)    { be = &modem_backend_psk; ctx = be->open(MERCURY_MODE_PSK3); TEST_ASSERT_NOT_NULL(ctx); }
void tearDown(void) { be->close(ctx); }

static uint64_t s_rng = 0x9E3779B97F4A7C15ULL;
static double uni(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (double)(s_rng >> 11) / 9007199254740992.0; }
static double gauss(void) { return sqrt(-2.0 * log(uni() + 1e-300)) * cos(2.0 * M_PI * uni()); }

/* A frame as the modem layer builds it: payload, then its CRC16 XOR seed. */
static int make_frame(uint8_t *f, uint16_t seed)
{
    int bytes = be->bits_per_frame(ctx) / 8;
    for (int i = 0; i < bytes - 2; i++) f[i] = (uint8_t)(i * 7 + 3);
    uint16_t crc = freedv_gen_crc16(f, bytes - 2) ^ seed;
    f[bytes - 2] = (uint8_t)(crc >> 8);
    f[bytes - 1] = (uint8_t)crc;
    return bytes;
}

/* One frame between silences, with white noise of the given rms. */
static int16_t *air(const uint8_t *f, double noise, int *total)
{
    int n = be->n_tx_samples(ctx), lead = 3000, tail = 4000;
    int16_t *tx = calloc((size_t)n, sizeof(int16_t)), *pb = calloc((size_t)(lead + n + tail), sizeof(int16_t));
    TEST_ASSERT_EQUAL_INT(0, be->preamble_tx(ctx, tx));
    TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(ctx, tx, f));
    TEST_ASSERT_EQUAL_INT(0, be->postamble_tx(ctx, tx));
    for (int i = 0; i < lead + n + tail; i++) {
        double v = (i >= lead && i < lead + n ? tx[i - lead] : 0) + noise * gauss();
        pb[i] = (int16_t)lrint(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    free(tx);
    *total = lead + n + tail;
    return pb;
}

static int feed(const int16_t *pb, int total, uint8_t *out)
{
    int nin = be->nin(ctx);
    for (int off = 0; off + nin <= total; off += nin) {
        int n = be->rawdata_rx(ctx, out, &pb[off]);
        if (n > 0) return n;
    }
    return 0;
}

void test_psk_roundtrip(void)
{
    uint8_t f[256], got[256];
    int bytes = make_frame(f, 0), total;
    TEST_ASSERT_EQUAL_INT(135, bytes);
    int16_t *pb = air(f, 300.0, &total);
    TEST_ASSERT_EQUAL_INT(bytes, feed(pb, total, got));
    TEST_ASSERT_EQUAL_MEMORY(f, got, (size_t)bytes);
    int sync = 0; float snr = -99.0f;
    be->get_stats(ctx, &sync, &snr);
    TEST_ASSERT_TRUE(snr > 10.0f);
    free(pb);
}

/* Use measured burst power, not a carrier at its peak. Keep 12 dB of
 * headroom before adding white noise so the 0 dB trials do not clip. */
static void check_burst_snr(double target, int clicks)
{
    uint64_t saved = s_rng;
    s_rng = 0xD6E8FEB86659FD93ULL;
    double sq = 0;
    const int trials = 8;
    for (int t = 0; t < trials; t++) {
        uint8_t f[256], got[256];
        int bytes = be->bits_per_frame(ctx) / 8, total;
        for (int i = 0; i < bytes - 2; i++) f[i] = (uint8_t)(256 * uni());
        uint16_t crc = freedv_gen_crc16(f, bytes - 2);
        f[bytes - 2] = (uint8_t)(crc >> 8);
        f[bytes - 1] = (uint8_t)crc;
        int16_t *pb = air(f, 0.0, &total);
        double p = 0;
        for (int i = 0; i < total; i++) p += (double)pb[i] * pb[i];
        p /= be->n_tx_samples(ctx);
        double sigma = sqrt(p / (0.75 * pow(10.0, target / 10.0)));
        /* A 5 ms click every second at 20 times signal RMS. Keep the
         * payload and background noise identical with or without clicks. */
        uint32_t bits = 1u + t;
        for (int i = 0; i < total; i++) {
            double sample = pb[i] + sigma * gauss();
            if (clicks && i % 8000 >= 7000 && i % 8000 < 7040) {
                bits = bits * 1664525u + 1013904223u;
                sample += (bits >> 31 ? 20.0 : -20.0) * sqrt(p);
            }
            double v = (clicks ? 0.0625 : 0.25) * sample;
            TEST_ASSERT_TRUE(fabs(v) < 32767);
            pb[i] = (int16_t)lrint(v);
        }
        be->unsync(ctx);
        int n = feed(pb, total, got);
        free(pb);
        TEST_ASSERT_EQUAL_INT(bytes, n);
        TEST_ASSERT_EQUAL_MEMORY(f, got, (size_t)bytes);
        int sync;
        float snr;
        be->get_stats(ctx, &sync, &snr);
        sq += (snr - target) * (snr - target);
    }
    s_rng = saved;
    TEST_ASSERT_LESS_THAN_FLOAT(1.0f, (float)sqrt(sq / trials));
}

void test_psk3_reports_burst_snr(void)
{
    check_burst_snr(0.0, 0);
    check_burst_snr(20.0, 0);
    check_burst_snr(10.0, 1);
}

void test_pskc_reports_burst_snr(void)
{
    be->close(ctx);
    ctx = be->open(MERCURY_MODE_PSKC);
    TEST_ASSERT_NOT_NULL(ctx);
    check_burst_snr(0.0, 0);
    check_burst_snr(20.0, 0);
    check_burst_snr(10.0, 1);
}

/* The peak between the samples: the waveform band-limited interpolated
 * 8x (a Hann-windowed sinc, +/-32 input samples), as a 48 kHz path sees it. */
static double true_peak(const int16_t *x, int n)
{
    const int L = 8, H = 32;
    double pk = 0.0;
    for (int i = 0; i < n; i++) {
        for (int p = 0; p < L; p++) {
            double t0 = (double)p / L, y = 0.0;
            for (int k = -H + 1; k <= H; k++) {
                int j = i + k;
                if (j < 0 || j >= n) continue;
                double t = t0 - k;
                double s = fabs(t) < 1e-12 ? 1.0 : sin(M_PI * t) / (M_PI * t);
                double w = 0.5 + 0.5 * cos(M_PI * t / H);
                y += x[j] * s * w;
            }
            if (fabs(y) > pk) pk = fabs(y);
        }
    }
    return pk;
}

/* The waveform, not its samples, peaks where the codec2 modes do (16384):
 * the samples of a clipped-and-filtered frame stay about 2.1 dB under it. */
void test_psk_peak(void)
{
    int modes[2] = { MERCURY_MODE_PSK3, MERCURY_MODE_PSKC };
    for (int i = 0; i < 2; i++) {
        void *c = be->open(modes[i]);
        TEST_ASSERT_NOT_NULL(c);
        int bytes = be->bits_per_frame(c) / 8, n = be->n_tx_samples(c);
        int16_t *tx = calloc((size_t)n, sizeof(int16_t));
        for (int k = 0; k < 4; k++) {
            uint8_t f[256];
            for (int j = 0; j < bytes; j++) f[j] = (uint8_t)(uni() * 256.0);
            TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(c, tx, f));
            int pk = 0;
            for (int j = 0; j < n; j++) if (abs(tx[j]) > pk) pk = abs(tx[j]);
            TEST_ASSERT_TRUE(pk < 13000);
            TEST_ASSERT_FLOAT_WITHIN(0.3f, 0.0f, (float)(20.0 * log10(true_peak(tx, n) / 16384.0)));
        }
        free(tx);
        be->close(c);
    }
}

/* A seeded receiver takes its session's frames and refuses another's. */
void test_psk_crc_seed(void)
{
    uint8_t f[256], got[256];
    int total;
    be->set_crc_seed(ctx, 0x5A5A, 0);
    make_frame(f, 0x5A5A);
    int16_t *pb = air(f, 300.0, &total);
    TEST_ASSERT_EQUAL_INT(135, feed(pb, total, got));
    TEST_ASSERT_TRUE(be->rx_crc_seeded(ctx));
    free(pb);

    be->unsync(ctx);
    make_frame(f, 0x1234);
    pb = air(f, 300.0, &total);
    TEST_ASSERT_EQUAL_INT(0, feed(pb, total, got));
    free(pb);
}

/* 70 % of a frame, then 2 s of noise: the receiver completes the frame from
 * the noise (#628 review: cut at 60-95 %, 10 of 10), so a decoder whose
 * audio breaks off -- a rebind, our own keydown -- must drop what it holds
 * (modem.c resets it), and after the reset the same audio decodes nothing.
 * The reset costs the next frame nothing. */
void test_psk_reset_drops_a_cut_frame(void)
{
    uint8_t f[256], got[256];
    int total, nin = be->nin(ctx);
    make_frame(f, 0);
    int16_t *pb = air(f, 300.0, &total);
    int cut = (3000 + be->n_tx_samples(ctx) * 7 / 10) / nin * nin, nn = 16000;
    int16_t *noise = malloc(sizeof(int16_t) * (size_t)nn);
    for (int i = 0; i < nn; i++) noise[i] = (int16_t)lrint(300.0 * gauss());

    TEST_ASSERT_EQUAL_INT(0, feed(pb, cut, got));
    TEST_ASSERT_EQUAL_INT_MESSAGE(135, feed(noise, nn, got), "a cut frame is completed from what follows");
    be->unsync(ctx);

    TEST_ASSERT_EQUAL_INT(0, feed(pb, cut, got));
    be->unsync(ctx);
    TEST_ASSERT_EQUAL_INT(0, feed(noise, nn, got));

    TEST_ASSERT_EQUAL_INT(135, feed(pb, total, got));
    TEST_ASSERT_EQUAL_MEMORY(f, got, 135);
    free(noise);
    free(pb);
}

void test_psk_noise_never_decodes(void)
{
    int total = 8000 * 60;
    int16_t *pb = malloc(sizeof(int16_t) * (size_t)total);
    for (int i = 0; i < total; i++) pb[i] = (int16_t)lrint(3000.0 * gauss());
    uint8_t got[256];
    TEST_ASSERT_EQUAL_INT(0, feed(pb, total, got));
    free(pb);
}

/* Slide each burst by one decimated sample. Keep the receiver running
 * across bursts so the search also crosses the history ring boundary. */
void test_psk_all_phases_across_wraps(void)
{
    uint8_t f[256], got[256];
    int nin = be->nin(ctx);
    uint64_t saved = s_rng;
    for (int phase = 0; phase < MPSK_RSPS; phase++) {
        int total, frames = 0;
        uint16_t seed = (uint16_t)(phase + 1);
        be->set_crc_seed(ctx, seed, 0);
        int bytes = make_frame(f, seed);
        int16_t *pb = air(f, 300.0, &total);
        for (int off = phase * MPSK_DEC; off + nin <= total; off += nin) {
            int n = be->rawdata_rx(ctx, got, pb + off);
            if (n <= 0) continue;
            TEST_ASSERT_EQUAL_INT(bytes, n);
            TEST_ASSERT_EQUAL_MEMORY(f, got, (size_t)bytes);
            frames++;
        }
        free(pb);
        TEST_ASSERT_EQUAL_INT(1, frames);
    }
    s_rng = saved;
}

/* Start near the history-ring boundary. Exercise all carrier counts
 * (including the remainder on PSK8) and both filter lengths. */
void test_psk_all_levels_fragmented(void)
{
    const int lead = 39503;
    for (int level = 0; level < mpsk_nlevels; level++) {
        mpsk_t *m = mpsk_open(level);
        TEST_ASSERT_NOT_NULL(m);
        int bytes = mpsk_frame_bytes(m), n = mpsk_tx_samples(m);
        int total = lead + n + 2000;
        uint8_t *frame = malloc((size_t)bytes), *got = malloc((size_t)bytes);
        int16_t *audio = calloc((size_t)total, sizeof(*audio));
        TEST_ASSERT_NOT_NULL(frame);
        TEST_ASSERT_NOT_NULL(got);
        TEST_ASSERT_NOT_NULL(audio);
        for (int i = 0; i < bytes - 2; i++) frame[i] = (uint8_t)(i * 71 + level);
        TEST_ASSERT_EQUAL_INT(n, mpsk_modulate(m, frame, audio + lead, 12000.0));

        int found = 0, frames = 0;
        for (int off = 0; off < total; ) {
            int chunk = 1 + off % 257;
            if (chunk > total - off) chunk = total - off;
            if (mpsk_rx(m, audio + off, chunk, got, &found, NULL)) {
                TEST_ASSERT_EQUAL_MEMORY(frame, got, (size_t)bytes);
                frames++;
            }
            off += chunk;
        }
        TEST_ASSERT_EQUAL_INT(1, found);
        TEST_ASSERT_EQUAL_INT(1, frames);
        double score, again;
        int lock = mpsk_debug_lock(m, lead, &score);

        TEST_ASSERT_EQUAL_INT(1, mpsk_demod(m, audio, total, got, &found, NULL));
        TEST_ASSERT_EQUAL_MEMORY(frame, got, (size_t)bytes);
        TEST_ASSERT_EQUAL_INT(lock, mpsk_debug_lock(m, lead, &again));
        TEST_ASSERT_EQUAL_MEMORY(&score, &again, sizeof(score));
        free(audio);
        free(got);
        free(frame);
        mpsk_close(m);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_psk_roundtrip);
    RUN_TEST(test_psk3_reports_burst_snr);
    RUN_TEST(test_pskc_reports_burst_snr);
    RUN_TEST(test_psk_peak);
    RUN_TEST(test_psk_crc_seed);
    RUN_TEST(test_psk_reset_drops_a_cut_frame);
    RUN_TEST(test_psk_all_phases_across_wraps);
    RUN_TEST(test_psk_all_levels_fragmented);
    RUN_TEST(test_psk_noise_never_decodes);
    return UNITY_END();
}
