/* test_rx_notch -- the automatic carrier notch (modem/rx_notch.c,
 * docs/RX-NOTCH-FINDINGS.md).
 *
 * What must hold:
 *  - off, nothing is allocated (rx_notch_new() returns NULL, which is what
 *    the receive thread holds and checks) and the buffer is untouched; on
 *    with no carrier, it is untouched too, bit for bit;
 *  - a carrier in noise is found within 1.3 s, its frequency to 0.2 Hz, and
 *    is 40 dB down afterwards; two carriers get two notches;
 *  - a notch is released a few seconds after its carrier stops;
 *  - a carrier that drifts 1 Hz per second stays notched, and what stays is
 *    frames, not power: DATAC3 bursts in noise under a carrier 10 dB over them,
 *    drifting 1 Hz/s, are delivered (PR #703 review: a re-coefficiented biquad
 *    left the carrier 10 dB down under the burst and lost most of them);
 *  - the canceller is as deep and as wide as the second-order notch it
 *    replaced, steady;
 *  - a faint spur outside the widest mode's band, or far under the in-band
 *    level, does not take a notch; a carrier 10 dB under an OFDM burst does;
 *  - Mercury's own signals never engage it: back-to-back OFDM bursts of the
 *    control mode and of payload rungs, and tones that hop every 100-500 ms
 *    (what the MFSK floor and its patterns look like to this detector).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "freedv_api.h"
#include "rx_notch.h"

void setUp(void) {}
void tearDown(void) {}

#define FS 8000

static uint64_t rng_s = 1234567890123ULL;
static double uni(void)
{
    rng_s ^= rng_s >> 12; rng_s ^= rng_s << 25; rng_s ^= rng_s >> 27;
    return (double)((rng_s * 2685821657736338717ULL) >> 11) / 9007199254740992.0;
}
static double gauss(void)
{
    double u = uni(), v = uni();
    if (u < 1e-300) u = 1e-300;
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}
static int16_t clip16(double v)
{
    if (v > 32767.0) v = 32767.0;
    if (v < -32768.0) v = -32768.0;
    return (int16_t)lrint(v);
}

static rx_notch_t g; /* 33 kB: not on the stack */

/* Amplitude of the component at f over x[from, to). */
static double tone_amp(const int16_t *x, int from, int to, double f)
{
    double cr = 0.0, ci = 0.0;
    for (int i = from; i < to; i++) {
        cr += x[i] * cos(2.0 * M_PI * f * i / FS);
        ci += x[i] * sin(2.0 * M_PI * f * i / FS);
    }
    return 2.0 * sqrt(cr * cr + ci * ci) / (to - from);
}

static void run(int16_t *x, int n)
{
    for (int pos = 0; pos < n; pos += 160) rx_notch_process(&g, x + pos, n - pos < 160 ? n - pos : 160);
}

static void test_off_and_idle_are_passthrough(void)
{
    enum { N = 5 * FS };
    static int16_t x[N], ref[N];
    /* a carrier 10 dB over the noise: on, it would be notched within 1.3 s */
    for (int i = 0; i < N; i++) x[i] = ref[i] = clip16(1000.0 * gauss() + 4472.0 * cos(2.0 * M_PI * 1500.0 * i / FS));

    /* Off, as the receive thread does it: nothing allocated, a NULL that is
     * never processed; and NULL passed anyway leaves the audio alone. */
    rx_notch_t *off = rx_notch_new(false, FS);
    TEST_ASSERT_NULL(off);
    for (int pos = 0; pos < N; pos += 160) TEST_ASSERT_EQUAL_INT(0, rx_notch_process(off, x + pos, 160));
    TEST_ASSERT_EQUAL_INT(0, rx_notch_active(off, NULL, 0));
    TEST_ASSERT_EQUAL_MEMORY(ref, x, sizeof(x));

    /* Off in storage the caller owns: the buffer is untouched. */
    rx_notch_init(&g, false, FS);
    run(x, N);
    TEST_ASSERT_EQUAL_UINT64(0, g.engaged);
    TEST_ASSERT_EQUAL_MEMORY(ref, x, sizeof(x));

    /* On, the same audio is changed (the check above can fail). */
    rx_notch_t *on = rx_notch_new(true, FS);
    TEST_ASSERT_NOT_NULL(on);
    for (int pos = 0; pos < N; pos += 160) rx_notch_process(on, x + pos, 160);
    TEST_ASSERT_EQUAL_INT(1, rx_notch_active(on, NULL, 0));
    TEST_ASSERT_TRUE(memcmp(ref, x, sizeof(x)) != 0);
    rx_notch_free(on);

    /* On with no carrier: untouched, bit for bit. */
    for (int i = 0; i < N; i++) x[i] = ref[i] = clip16(2000.0 * gauss());
    rx_notch_init(&g, true, FS);
    run(x, N);
    TEST_ASSERT_EQUAL_UINT64(0, g.engaged);
    TEST_ASSERT_EQUAL_MEMORY(ref, x, sizeof(x));
}

/* The receive thread keeps the captured audio raw for the channel-busy
 * detector and the waterfall and hands the decoders the notched copy
 * (review of upstream PR 703): rx_notch_process_into() never writes its
 * input, its output is what rx_notch_process() makes in place, and off it is
 * a plain copy. */
static void test_into_leaves_the_capture_raw(void)
{
    enum { N = 5 * FS };
    static int16_t raw[N], ref[N], out[N], inplace[N];
    for (int i = 0; i < N; i++)
        raw[i] = ref[i] = inplace[i] = clip16(1000.0 * gauss() + 4472.0 * cos(2.0 * M_PI * 1234.5 * i / FS));
    rx_notch_init(&g, true, FS);
    for (int pos = 0; pos < N; pos += 160) rx_notch_process_into(&g, raw + pos, out + pos, 160);
    TEST_ASSERT_EQUAL_INT(1, rx_notch_active(&g, NULL, 0));
    TEST_ASSERT_EQUAL_MEMORY(ref, raw, sizeof(raw));              /* the capture: untouched */
    TEST_ASSERT_TRUE(tone_amp(raw, N - FS, N, 1234.5) > 4000.0);  /* the busy detector still sees it */
    TEST_ASSERT_TRUE(tone_amp(out, N - FS, N, 1234.5) < 50.0);    /* the decoders do not */
    rx_notch_init(&g, true, FS);
    run(inplace, N);
    TEST_ASSERT_EQUAL_MEMORY(inplace, out, sizeof(out));          /* same as in place */
    /* off: a copy */
    rx_notch_t *off = rx_notch_new(false, FS);
    memset(out, 0, sizeof(out));
    rx_notch_process_into(off, raw, out, N);
    TEST_ASSERT_EQUAL_MEMORY(raw, out, sizeof(out));
}

static void check_carrier(double f, double tone_db)
{
    enum { N = 6 * FS };
    static int16_t x[N];
    double rms = 1000.0, ta = sqrt(2.0) * rms * pow(10.0, tone_db / 20.0);
    for (int i = 0; i < N; i++) x[i] = clip16(rms * gauss() + ta * cos(2.0 * M_PI * f * i / FS + 1.1));
    rx_notch_init(&g, true, FS);
    int first = -1;
    for (int pos = 0; pos < N; pos += 160)
        if (rx_notch_process(&g, x + pos, 160) && first < 0) first = pos;
    float fr[RX_NOTCH_MAX];
    int na = rx_notch_active(&g, fr, RX_NOTCH_MAX);
    double down = 20.0 * log10(ta / (tone_amp(x, N - 2 * FS, N, f) + 1e-9));
    char msg[160];
    snprintf(msg, sizeof(msg), "%.2f Hz at %+.0f dB: engaged at %.2f s, %d notch(es), at %.2f Hz, %.1f dB down", f,
             tone_db, first / (double)FS, na, na ? (double)fr[0] : 0.0, down);
    printf("    %s\n", msg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, na, msg);
    TEST_ASSERT_TRUE_MESSAGE(first >= 0 && first <= (int)(1.3 * FS), msg);
    TEST_ASSERT_TRUE_MESSAGE(fabs(fr[0] - f) < 0.2, msg);
    TEST_ASSERT_TRUE_MESSAGE(down > 40.0, msg);
}

static void test_carrier_found_and_removed(void)
{
    check_carrier(1650.0, -3.0);
    check_carrier(1625.3, 10.0);
    check_carrier(700.7, -9.0);
    check_carrier(2300.0, 20.0);
}

static void test_two_carriers(void)
{
    enum { N = 5 * FS };
    static int16_t x[N];
    for (int i = 0; i < N; i++)
        x[i] = clip16(800.0 * gauss() + 1500.0 * cos(2.0 * M_PI * 1000.4 * i / FS) +
                      900.0 * cos(2.0 * M_PI * 1987.0 * i / FS + 2.0));
    rx_notch_init(&g, true, FS);
    run(x, N);
    float fr[RX_NOTCH_MAX];
    TEST_ASSERT_EQUAL_INT(2, rx_notch_active(&g, fr, RX_NOTCH_MAX));
    double lo = fr[0] < fr[1] ? fr[0] : fr[1], hi = fr[0] < fr[1] ? fr[1] : fr[0];
    TEST_ASSERT_TRUE(fabs(lo - 1000.4) < 0.2 && fabs(hi - 1987.0) < 0.2);
}

static void test_released_when_the_carrier_stops(void)
{
    enum { N = 9 * FS };
    static int16_t x[N];
    for (int i = 0; i < N; i++)
        x[i] = clip16(1000.0 * gauss() + (i < 3 * FS ? 2000.0 * cos(2.0 * M_PI * 1500.0 * i / FS) : 0.0));
    rx_notch_init(&g, true, FS);
    run(x, 3 * FS);
    TEST_ASSERT_EQUAL_INT(1, rx_notch_active(&g, NULL, 0));
    run(x + 3 * FS, 6 * FS);
    TEST_ASSERT_EQUAL_INT(0, rx_notch_active(&g, NULL, 0));
    TEST_ASSERT_EQUAL_UINT64(1, g.released);
}

/* 1 Hz per second for 8 s: the notch moves with the carrier. */
static void test_follows_a_drifting_carrier(void)
{
    enum { N = 10 * FS };
    static int16_t x[N];
    double ph = 0.0, ta = 2000.0;
    for (int i = 0; i < N; i++) {
        double f = 1400.0 + (i > 2 * FS ? (i - 2 * FS) / (double)FS : 0.0);
        ph += 2.0 * M_PI * f / FS;
        x[i] = clip16(700.0 * gauss() + ta * cos(ph));
    }
    static int16_t y[N];
    memcpy(y, x, sizeof(x));
    rx_notch_init(&g, true, FS);
    run(y, N);
    double pin = 0.0, pout = 0.0;
    for (int i = 8 * FS; i < N; i++) { pin += (double)x[i] * x[i]; pout += (double)y[i] * y[i]; }
    double noise = 700.0 * 700.0 * 2 * FS;
    printf("    drifting carrier: power in the last 2 s %.1f dB over the noise before, %.1f dB after\n",
           10.0 * log10(pin / noise), 10.0 * log10(pout / noise));
    TEST_ASSERT_TRUE(rx_notch_active(&g, NULL, 0) >= 1);
    /* what is left of the carrier is under the noise */
    TEST_ASSERT_TRUE(pout < 2.0 * noise);
}

/* Bursts of one mode back to back, payloads random, for about `seconds`. */
static int fill_bursts(int mode, int16_t *x, int cap, double peak)
{
    struct freedv *tx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    freedv_set_frames_per_burst(tx, 1);
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx = freedv_get_n_tx_modem_samples(tx);
    short *b = malloc(sizeof(short) * (size_t)(4 * ntx));
    int pos = 0;
    for (;;) {
        unsigned char payload[2048];
        for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(uni() * 256.0);
        uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
        payload[nbytes - 2] = (unsigned char)(crc >> 8);
        payload[nbytes - 1] = (unsigned char)(crc & 0xff);
        int n = freedv_rawdatapreambletx(tx, b);
        freedv_rawdatatx(tx, b + n, payload);
        n += ntx;
        n += freedv_rawdatapostambletx(tx, b + n);
        double pk = 0.0;
        for (int i = 0; i < n; i++) if (fabs((double)b[i]) > pk) pk = fabs((double)b[i]);
        if (pos + n + 800 > cap) break;
        for (int i = 0; i < n; i++) x[pos + i] = clip16(b[i] * peak / pk + 30.0 * gauss());
        pos += n;
        for (int i = 0; i < 800; i++) x[pos + i] = clip16(30.0 * gauss()); /* 100 ms gap */
        pos += 800;
    }
    free(b);
    freedv_close(tx);
    return pos;
}

static void test_own_signals_never_engage(void)
{
    enum { CAP = 30 * FS };
    static int16_t x[CAP], ref[CAP];
    int modes[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC4, FREEDV_MODE_DATAC3,
                    FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2 };
    const char *names[] = { "DATAC16", "DATAC15", "DATAC4", "DATAC3", "DATAC1", "DATAC17", "QAM16C2" };
    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        int n = fill_bursts(modes[m], x, CAP, 12000.0);
        memcpy(ref, x, sizeof(int16_t) * (size_t)n);
        rx_notch_init(&g, true, FS);
        run(x, n);
        char msg[80];
        snprintf(msg, sizeof(msg), "%s: %.1f s of bursts engaged the notch", names[m], n / (double)FS);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, g.engaged, msg);
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(ref, x, sizeof(int16_t) * (size_t)n, msg);
    }
    /* hopping tones: one of 32 frequencies 31.25 Hz apart, for 100 to 500 ms each */
    int n = 20 * FS, left = 0;
    double f = 1000.0, ph = 0.0;
    for (int i = 0; i < n; i++) {
        if (!left) { f = 1000.0 + 31.25 * (int)(uni() * 32.0); left = (int)((0.1 + 0.4 * uni()) * FS); }
        left--;
        ph += 2.0 * M_PI * f / FS;
        x[i] = clip16(8000.0 * cos(ph) + 30.0 * gauss());
    }
    rx_notch_init(&g, true, FS);
    run(x, n);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, g.engaged, "hopping tones engaged the notch");
}

/* The second-order notch the canceller replaced (r from the same width),
 * as the reference for its steady response. */
typedef struct { double b0, b1, b2, a1, a2, z1, z2; } ref_biquad_t;
static void ref_set(ref_biquad_t *f, double f_hz)
{
    double w = 2.0 * M_PI * f_hz / FS, r = 1.0 - M_PI * 6.0 / FS, g = (1.0 + r * r) / 2.0;
    memset(f, 0, sizeof(*f));
    f->b0 = g; f->b1 = -2.0 * g * cos(w); f->b2 = g; f->a1 = -2.0 * r * cos(w); f->a2 = r * r;
}
static double ref_run(ref_biquad_t *f, double y)
{
    double o = f->b0 * y + f->z1;
    f->z1 = f->b1 * y - f->a1 * o + f->z2;
    f->z2 = f->b2 * y - f->a2 * o;
    return o;
}

/* A unit tone at f0 + d through the canceller and through the biquad, both
 * notched at f0: the gain of each over the last second, in dB. */
static void line_gain(double f0, double d, double *g_new, double *g_ref)
{
    enum { N = 3 * FS };
    static float x[N];
    for (int i = 0; i < N; i++) x[i] = (float)(1000.0 * cos(2.0 * M_PI * (f0 + d) * i / FS + 0.7));
    rx_notch_filter_t f;
    ref_biquad_t b;
    /* the canceller starts the way the detector starts it, from the line itself */
    rx_notch_line_start(&f, f0, FS, x, 512);
    ref_set(&b, f0);
    double pn = 0.0, pr = 0.0;
    for (int i = 0; i < N; i++) {
        double yn = rx_notch_line_run(&f, x[i]), yr = ref_run(&b, x[i]);
        if (i >= 2 * FS) { pn += yn * yn; pr += yr * yr; }
    }
    double pin = 1000.0 * 1000.0 / 2.0 * FS;
    *g_new = 10.0 * log10(pn / pin + 1e-30);
    *g_ref = 10.0 * log10(pr / pin + 1e-30);
}

static void test_canceller_matches_the_biquad_steady(void)
{
    static const double offs[] = { 0.0, 1.0, 2.0, 3.0, 6.0, 12.0, 30.0, 100.0, -3.0, -12.0 };
    for (unsigned i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
        double gn, gr;
        line_gain(1500.0, offs[i], &gn, &gr);
        char msg[120];
        snprintf(msg, sizeof(msg), "%+6.1f Hz off the line: canceller %.2f dB, biquad %.2f dB", offs[i], gn, gr);
        printf("    %s\n", msg);
        if (offs[i] == 0.0)
            TEST_ASSERT_TRUE_MESSAGE(gn < -40.0, msg); /* the biquad is exactly 0 here, the seed is not exact */
        else
            TEST_ASSERT_TRUE_MESSAGE(fabs(gn - gr) < 0.6, msg);
    }
}

/* A carrier that drifts (never stands still enough for a filter that is
 * re-coefficiented) must cost no frame: counts frames, not power. */
static int drift_frames_mode(int mode, double snr_db, int nbursts, double drift_hz_s, bool notch_on, int *lost_first)
{
    struct freedv *tx = freedv_open(mode), *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(tx, 1);
    freedv_set_frames_per_burst(rx, 1);
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx = freedv_get_n_tx_modem_samples(tx);
    int lead = 2 * FS, gap = FS / 2;
    int burst_max = freedv_get_n_tx_preamble_modem_samples(tx) + ntx + freedv_get_n_tx_postamble_modem_samples(tx);
    int cap = lead + nbursts * (burst_max + gap) + FS;
    short *b = malloc(sizeof(short) * (size_t)burst_max);
    int16_t *x = calloc((size_t)cap, sizeof(int16_t));
    float *clean = calloc((size_t)cap, sizeof(float));
    unsigned char payload[2048];
    unsigned char (*sent)[2048] = malloc((size_t)nbursts * 2048); /* DATAC1: 510 bytes */
    int pos = lead, rms_n = 0;
    double rms_acc = 0.0;
    for (int k = 0; k < nbursts; k++) {
        for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(uni() * 256.0);
        uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
        payload[nbytes - 2] = (unsigned char)(crc >> 8);
        payload[nbytes - 1] = (unsigned char)(crc & 0xff);
        memcpy(sent[k], payload, (size_t)nbytes - 2);
        int n = freedv_rawdatapreambletx(tx, b);
        freedv_rawdatatx(tx, b + n, payload);
        n += ntx;
        n += freedv_rawdatapostambletx(tx, b + n);
        double pk = 1.0;
        for (int i = 0; i < n; i++) if (fabs((double)b[i]) > pk) pk = fabs((double)b[i]);
        for (int i = 0; i < n; i++) {
            clean[pos + i] = (float)(b[i] * 3000.0 / pk);
            rms_acc += (double)clean[pos + i] * clean[pos + i];
        }
        rms_n += n;
        pos += n + gap;
    }
    /* white noise at snr_db over 3 kHz, a carrier 10 dB over the burst */
    double rms = sqrt(rms_acc / rms_n), sigma = rms / sqrt(0.75 * pow(10.0, snr_db / 10.0));
    double amp = sqrt(2.0) * rms * pow(10.0, 10.0 / 20.0), ph = 0.0;
    for (int i = 0; i < cap; i++) {
        ph += 2.0 * M_PI * (1450.3 + drift_hz_s * i / FS) / FS;
        x[i] = clip16(clean[i] + sigma * gauss() + amp * cos(ph));
    }
    if (notch_on) {
        rx_notch_init(&g, true, FS);
        run(x, cap);
    }
    int got = 0, p = 0, idle = 0;
    short in[8192];
    uint8_t out[2048];
    int next = 0;
    *lost_first = 0;
    while (1) {
        int nin = freedv_nin(rx);
        if (nin < 0 || p + nin > cap || (nin == 0 && ++idle > 64)) break;
        if (nin > 0) idle = 0;
        for (int i = 0; i < nin; i++) in[i] = x[p + i];
        size_t nb = freedv_rawdatarx(rx, out, in);
        p += nin;
        if (nb > 0 && !(freedv_get_rx_status(rx) & FREEDV_RX_BIT_ERRORS))
            for (int k = next; k < nbursts; k++)
                if (!memcmp(out, sent[k], (size_t)nbytes - 2)) { got++; next = k + 1; break; }
    }
    freedv_close(tx);
    freedv_close(rx);
    free(b); free(x); free(clean); free(sent);
    return got;
}

static int drift_frames(int nbursts, double drift_hz_s, bool notch_on, int *lost_first)
{
    return drift_frames_mode(FREEDV_MODE_DATAC3, 2.0, nbursts, drift_hz_s, notch_on, lost_first);
}

static void test_frames_survive_a_drifting_carrier(void)
{
#if defined(__SANITIZE_THREAD__)
    const int nb = 3; /* ThreadSanitizer slows the decoder ~10x */
#else
    const int nb = 8;
#endif
    int dummy;
    int off = drift_frames(nb, 1.0, false, &dummy);
    int on = drift_frames(nb, 1.0, true, &dummy);
    printf("    DATAC3, 2 dB SNR, carrier +10 dB drifting 1 Hz/s: %d of %d frames with the notch off, %d with it on\n", off, nb, on);
    TEST_ASSERT_TRUE_MESSAGE(off <= 1, "the carrier does not hurt without the notch: the test proves nothing");
    TEST_ASSERT_TRUE_MESSAGE(on >= nb - 1, "more than one frame lost to a drifting carrier with the notch on");
}

/* The review's own case: DATAC1 near its cliff, a carrier 10 dB over the
 * burst drifting 0.5 Hz/s.  The biquad notch the review measured lost 34 of
 * 40 frames there, and 39 of 40 with our tools (docs/rx-notch-results/). */
static void test_datac1_frames_survive_the_reviews_drift(void)
{
#if defined(__SANITIZE_THREAD__)
    const int nb = 2;
#else
    const int nb = 6;
#endif
    int dummy;
    int off = drift_frames_mode(FREEDV_MODE_DATAC1, 1.5, nb, 0.5, false, &dummy);
    int on = drift_frames_mode(FREEDV_MODE_DATAC1, 1.5, nb, 0.5, true, &dummy);
    printf("    DATAC1, 1.5 dB SNR, carrier +10 dB drifting 0.5 Hz/s: %d of %d frames off, %d on\n", off, nb, on);
    TEST_ASSERT_TRUE_MESSAGE(off <= 1, "the carrier does not hurt without the notch: the test proves nothing");
    TEST_ASSERT_TRUE_MESSAGE(on >= nb - 1, "more than one frame lost to a drifting carrier with the notch on");
}

/* Lines that do not belong to any signal. */
static void test_spurs_outside_the_signals_do_not_engage(void)
{
    enum { CAP = 20 * FS };
    static int16_t x[CAP], ref[CAP];
    /* 3500 Hz, faint: under the in-band floor (PR #703 review); 2860 Hz, fainter
     * still, inside NOTCH_FMAX_HZ: the floor alone; 3500 Hz, strong: above the
     * widest mode's upper edge (DATAC17W, 2812.5 Hz + margin), so no signal
     * can be in its way */
    double spur_hz[] = { 3500.0, 2860.0, 3500.0 };
    double spur_amp[] = { 40.0, 10.0, 4000.0 };
    for (int s = 0; s < 3; s++) {
        /* back-to-back DATAC1 bursts (the widest OFDM mode of the rungs the test file
         * builds quickly), almost no noise, so the band edges are empty */
        int n = fill_bursts(FREEDV_MODE_DATAC1, x, CAP, 12000.0);
        for (int i = 0; i < n; i++) x[i] = clip16(x[i] + spur_amp[s] * cos(2.0 * M_PI * spur_hz[s] * i / FS));
        memcpy(ref, x, sizeof(int16_t) * (size_t)n);
        rx_notch_init(&g, true, FS);
        run(x, n);
        char msg[100];
        snprintf(msg, sizeof(msg), "a %.0f Hz spur of amplitude %.0f took a notch", spur_hz[s], spur_amp[s]);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, g.engaged, msg);
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(ref, x, sizeof(int16_t) * (size_t)n, msg);
    }
}

/* ...while a carrier 10 dB under an OFDM burst, in its band, still does. */
static void test_a_carrier_under_a_burst_still_engages(void)
{
    enum { CAP = 20 * FS };
    static int16_t x[CAP];
    int n = fill_bursts(FREEDV_MODE_DATAC1, x, CAP, 12000.0);
    double acc = 0.0;
    for (int i = 0; i < n; i++) acc += (double)x[i] * x[i];
    double rms = sqrt(acc / n), amp = sqrt(2.0) * rms * pow(10.0, -10.0 / 20.0);
    for (int i = 0; i < n; i++) x[i] = clip16(x[i] + amp * cos(2.0 * M_PI * 1500.7 * i / FS));
    rx_notch_init(&g, true, FS);
    run(x, n);
    float fr[RX_NOTCH_MAX];
    TEST_ASSERT_EQUAL_INT(1, rx_notch_active(&g, fr, RX_NOTCH_MAX));
    TEST_ASSERT_TRUE(fabs(fr[0] - 1500.7) < 0.3);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_and_idle_are_passthrough);
    RUN_TEST(test_carrier_found_and_removed);
    RUN_TEST(test_two_carriers);
    RUN_TEST(test_released_when_the_carrier_stops);
    RUN_TEST(test_follows_a_drifting_carrier);
    RUN_TEST(test_own_signals_never_engage);
    RUN_TEST(test_canceller_matches_the_biquad_steady);
    RUN_TEST(test_frames_survive_a_drifting_carrier);
    RUN_TEST(test_datac1_frames_survive_the_reviews_drift);
    RUN_TEST(test_spurs_outside_the_signals_do_not_engage);
    RUN_TEST(test_a_carrier_under_a_burst_still_engages);
    RUN_TEST(test_into_leaves_the_capture_raw);
    return UNITY_END();
}
