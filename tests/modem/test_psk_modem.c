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
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const modem_backend_t *be;
static void *ctx;

void setUp(void)    { be = &modem_backend_psk; ctx = be->open(MERCURY_MODE_PSK3); TEST_ASSERT_NOT_NULL(ctx); }
void tearDown(void) { be->close(ctx); modem_psk_set_true_peak(false); }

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

/* The peak the codec2 modes go out at, and no more. */
void test_psk_peak(void)
{
    uint8_t f[256];
    make_frame(f, 0);
    int n = be->n_tx_samples(ctx);
    int16_t *tx = calloc((size_t)n, sizeof(int16_t));
    be->rawdata_tx(ctx, tx, f);
    int pk = 0;
    for (int i = 0; i < n; i++) if (abs(tx[i]) > pk) pk = abs(tx[i]);
    TEST_ASSERT_INT_WITHIN(2, 16384, pk);
    free(tx);
}

/* The peak between the samples: the waveform band-limited interpolated
 * 8x (a Hann-windowed sinc, +/-32 input samples), as a 48 kHz path sees it.
 * Written here independently of the modem's own true-peak measurement. */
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

static double sample_peak(const int16_t *x, int n)
{
    int pk = 0;
    for (int i = 0; i < n; i++) if (abs(x[i]) > pk) pk = abs(x[i]);
    return pk;
}

/* One frame of a PSK mode: its sample peak and its true peak, in dB over
 * 16384 (the codec2 modes' peak). */
static void psk_peaks(int mode, double *sample_db, double *true_db)
{
    void *c = be->open(mode);
    TEST_ASSERT_NOT_NULL(c);
    uint8_t f[256];
    int bytes = be->bits_per_frame(c) / 8;
    for (int i = 0; i < bytes - 2; i++) f[i] = (uint8_t)(i * 7 + 3);
    uint16_t crc = freedv_gen_crc16(f, bytes - 2);
    f[bytes - 2] = (uint8_t)(crc >> 8);
    f[bytes - 1] = (uint8_t)crc;
    int n = be->n_tx_samples(c);
    int16_t *tx = calloc((size_t)n, sizeof(int16_t));
    be->rawdata_tx(c, tx, f);
    *sample_db = 20.0 * log10(sample_peak(tx, n) / 16384.0);
    *true_db = 20.0 * log10(true_peak(tx, n) / 16384.0);
    free(tx);
    be->close(c);
}

/* Off, a frame is the modulator's own output at the codec2 modes' peak, sample
 * for sample, as it was before the setting; also after a frame sent with it on. */
void test_psk_true_peak_off_changes_nothing(void)
{
    int modes[2] = { MERCURY_MODE_PSK3, MERCURY_MODE_PSKC };
    const char *names[2] = { "psk3", "pskc" };
    for (int i = 0; i < 2; i++) {
        void *c = be->open(modes[i]);
        mpsk_t *m = mpsk_open(mpsk_level_index(names[i]));
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT_NOT_NULL(m);
        int bytes = be->bits_per_frame(c) / 8, n = be->n_tx_samples(c);
        int16_t *tx = calloc((size_t)n, sizeof(int16_t)), *ref = calloc((size_t)n, sizeof(int16_t));
        for (int k = 0; k < 4; k++) {
            uint8_t f[256];
            for (int j = 0; j < bytes; j++) f[j] = (uint8_t)(uni() * 256.0);
            if (k > 1) {
                modem_psk_set_true_peak(true);
                TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(c, tx, f));
                modem_psk_set_true_peak(false);
            }
            TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(c, tx, f));
            TEST_ASSERT_EQUAL_INT(n, mpsk_modulate_raw(m, f, ref, 16384.0));
            TEST_ASSERT_EQUAL_INT16_ARRAY(ref, tx, n);
        }
        free(tx); free(ref);
        mpsk_close(m);
        be->close(c);
    }
}

/* tx_psk_true_peak off, the default: the 8 kHz samples peak at 16384, but
 * the clipped-and-filtered frame's true peak is well above it (HF bench
 * bridge, 48 kHz: PSK bursts -3.9 dBFS against -6.0 for every other mode). */
void test_psk_true_peak_off_overshoots(void)
{
    int modes[2] = { MERCURY_MODE_PSK3, MERCURY_MODE_PSKC };
    for (int i = 0; i < 2; i++) {
        double s, t;
        psk_peaks(modes[i], &s, &t);
        printf("off mode %d: sample peak %+.2f dB, true peak %+.2f dB\n", modes[i], s, t);
        TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, (float)s);
        TEST_ASSERT_TRUE(t > 1.0);
    }
}

/* On: the true peak is the codec2 modes' peak. */
void test_psk_true_peak_on_holds_the_peak(void)
{
    modem_psk_set_true_peak(true);
    int modes[2] = { MERCURY_MODE_PSK3, MERCURY_MODE_PSKC };
    for (int i = 0; i < 2; i++) {
        double s, t;
        psk_peaks(modes[i], &s, &t);
        printf("on mode %d: sample peak %+.2f dB, true peak %+.2f dB\n", modes[i], s, t);
        TEST_ASSERT_FLOAT_WITHIN(0.15f, 0.0f, (float)t);
        TEST_ASSERT_TRUE(s < -1.0);
    }
}

/* On or off it is the same frame, on a scale: a stock receiver takes it. */
void test_psk_true_peak_only_scales(void)
{
    uint8_t f[256], rx[256];
    make_frame(f, 0);
    int n = be->n_tx_samples(ctx), pad = 2000;
    int16_t *off = calloc((size_t)n, sizeof(int16_t)), *on = calloc((size_t)(n + 2 * pad), sizeof(int16_t));
    TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(ctx, off, f));
    modem_psk_set_true_peak(true);
    TEST_ASSERT_EQUAL_INT(n, be->rawdata_tx(ctx, on + pad, f));
    double g = sample_peak(on + pad, n) / sample_peak(off, n);
    TEST_ASSERT_TRUE(g > 0.7 && g < 0.9);
    for (int i = 0; i < n; i++) TEST_ASSERT_INT_WITHIN(1, (int)lrint(off[i] * g), on[pad + i]);
    int got = 0, bytes = be->bits_per_frame(ctx) / 8, step = be->nin(ctx);
    for (int i = 0; i + step <= n + 2 * pad && got <= 0; i += step) got = be->rawdata_rx(ctx, rx, on + i);
    TEST_ASSERT_TRUE(got > 0);
    TEST_ASSERT_EQUAL_MEMORY(f, rx, (size_t)(bytes - 2));
    free(off); free(on);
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

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_psk_roundtrip);
    RUN_TEST(test_psk_peak);
    RUN_TEST(test_psk_true_peak_off_changes_nothing);
    RUN_TEST(test_psk_true_peak_off_overshoots);
    RUN_TEST(test_psk_true_peak_on_holds_the_peak);
    RUN_TEST(test_psk_true_peak_only_scales);
    RUN_TEST(test_psk_crc_seed);
    RUN_TEST(test_psk_reset_drops_a_cut_frame);
    RUN_TEST(test_psk_all_phases_across_wraps);
    RUN_TEST(test_psk_noise_never_decodes);
    return UNITY_END();
}
