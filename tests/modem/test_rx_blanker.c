/* test_rx_blanker -- the impulse noise blanker (modem/rx_blanker.c,
 * docs/RX-BLANKER-FINDINGS.md).
 *
 * What must hold:
 *  - off, nothing is allocated (rx_blanker_new() returns NULL) and the
 *    buffer is untouched;
 *  - on, white noise alone comes out as it went in, RX_BLANKER_DELAY late,
 *    with next to nothing blanked;
 *  - band-limited clicks 20-40 dB over the noise are zeroed, ring and all:
 *    what is left is the noise;
 *  - a level change (a strong signal starting, or ending) is not taken for
 *    impulses: nothing around it is blanked;
 *  - what stays is frames: DATAC3 bursts near their cliff under 30 dB clicks
 *    are lost without it and delivered with it; with no clicks it costs
 *    DATAC3 and the control mode (DATAC16, short bursts, strong) nothing.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "freedv_api.h"
#include "rx_blanker.h"

void setUp(void) {}
void tearDown(void) {}

#define FS 8000
#define NTAP 65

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

static void run(rx_blanker_t *b, int16_t *x, int n)
{
    for (int pos = 0; pos < n; pos += 160) rx_blanker_process(b, x + pos, n - pos < 160 ? n - pos : 160);
}

/* Adds clicks to y[0, n): rate per second, Poisson; each one's peak after a
 * 300-2700 Hz band-pass (a receiver's IF filter) peak_db over sigma, +-6 dB.
 * The peak positions go to at[] and their levels to db[] (up to *nat). */
static void add_clicks(double *y, int n, double sigma, double peak_db, double rate, int *at, double *db, int *nat)
{
    double h[NTAP], hmax = 0.0;
    for (int i = 0; i < NTAP; i++) {
        double t = i - (NTAP - 1) / 2.0;
        double lp2 = t == 0 ? 2.0 * 2700 / FS : sin(2 * M_PI * 2700 / FS * t) / (M_PI * t);
        double lp1 = t == 0 ? 2.0 * 300 / FS : sin(2 * M_PI * 300 / FS * t) / (M_PI * t);
        h[i] = (lp2 - lp1) * (0.54 - 0.46 * cos(2 * M_PI * i / (NTAP - 1)));
        if (fabs(h[i]) > hmax) hmax = fabs(h[i]);
    }
    int cap = nat ? *nat : 0, k = 0;
    for (double t = -log(1 - uni()) / rate; t * FS < n - NTAP; t += -log(1 - uni()) / rate) {
        int s = (int)(t * FS);
        double lv = peak_db + uni() * 12.0 - 6.0;
        double a = sigma * pow(10.0, lv / 20.0) / hmax;
        if (uni() < 0.5) a = -a;
        for (int i = 0; i < NTAP; i++) y[s + i] += a * h[i];
        if (k < cap) { at[k] = s + (NTAP - 1) / 2; db[k++] = lv; }
    }
    if (nat) *nat = k;
}

static void test_off_is_passthrough(void)
{
    enum { N = 2 * FS };
    static int16_t x[N], ref[N];
    for (int i = 0; i < N; i++) x[i] = ref[i] = clip16(1000.0 * gauss());
    x[FS] = ref[FS] = 30000;   /* an impulse: on, it would go */
    rx_blanker_t *off = rx_blanker_new(false);
    TEST_ASSERT_NULL(off);
    run(off, x, N);
    TEST_ASSERT_EQUAL_MEMORY(ref, x, sizeof(x));
    rx_blanker_free(off);
}

static void test_noise_alone_passes_delayed(void)
{
    enum { N = 30 * FS };
    static int16_t x[N], ref[N];
    for (int i = 0; i < N; i++) x[i] = ref[i] = clip16(1000.0 * gauss());
    rx_blanker_t *b = rx_blanker_new(true);
    TEST_ASSERT_NOT_NULL(b);
    run(b, x, N);
    TEST_ASSERT_LESS_THAN_UINT64(N / 2000, b->blanked);   /* < 0.05 % */
    for (int i = RX_BLANKER_DELAY; i < N; i++)
        if (x[i] != 0) TEST_ASSERT_EQUAL_INT16(ref[i - RX_BLANKER_DELAY], x[i]);
    rx_blanker_free(b);
}

static void check_clicks(double peak_db)
{
    enum { N = 20 * FS, MAXC = 1000 };
    static double y[N], noise[N];
    static int16_t x[N];
    static int at[MAXC];
    static double db[MAXC];
    int nat = MAXC;
    for (int i = 0; i < N; i++) y[i] = noise[i] = 1000.0 * gauss();
    add_clicks(y, N, 1000.0, peak_db, 20.0, at, db, &nat);
    for (int i = 0; i < N; i++) x[i] = clip16(y[i]);
    rx_blanker_t *b = rx_blanker_new(true);
    run(b, x, N);
    const int D = RX_BLANKER_DELAY;
    /* every click's peak is zeroed, from 3 dB over the 5-sigma threshold (14
     * dB) up: one just over the noise may pass, and costs little.  Clicks
     * that overlap a neighbour are left out: two can cancel. */
    for (int k = 0; k < nat; k++) {
        bool alone = (k == 0 || at[k] - at[k - 1] > NTAP) && (k + 1 == nat || at[k + 1] - at[k] > NTAP);
        if (alone && db[k] >= 17.0 && at[k] + D < N) TEST_ASSERT_EQUAL_INT16(0, x[at[k] + D]);
    }
    /* and what is left of the audio is the noise, the rings gone */
    double e = 0.0;
    int m = 0;
    for (int i = D; i < N; i++) {
        if (x[i] == 0) continue;
        double d = x[i] - noise[i - D];
        e += d * d;
        m++;
    }
    double resid = sqrt(e / m) / 1000.0;
    printf("clicks %.0f dB: %d, blanked %.1f %%, residual %.3f of the noise\n",
           peak_db, nat, 100.0 * b->blanked / N, resid);
    TEST_ASSERT_TRUE(resid < 0.25);
    TEST_ASSERT_LESS_THAN_UINT64(N / 8, b->blanked);       /* < 12.5 % */
    rx_blanker_free(b);
}

static void test_clicks_are_zeroed_ring_and_all(void)
{
    check_clicks(20.0);
    check_clicks(30.0);
    check_clicks(40.0);
}

static void test_a_level_change_is_not_blanked(void)
{
    enum { N = 8 * FS };
    static int16_t x[N];
    /* noise; from 2 s to 5 s a Gaussian "signal" 25 dB over it */
    for (int i = 0; i < N; i++) {
        double s = (i >= 2 * FS && i < 5 * FS) ? 17800.0 * gauss() / 3.0 : 0.0;
        x[i] = clip16(1000.0 * gauss() / 3.0 + s);
    }
    rx_blanker_t *b = rx_blanker_new(true);
    run(b, x, N);
    printf("level change: %llu blanked, %llu resets\n",
           (unsigned long long)b->blanked, (unsigned long long)b->level_blocks);
    TEST_ASSERT_LESS_THAN_UINT64(N / 1000, b->blanked);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT64(1, b->level_blocks);
    rx_blanker_free(b);
}

/* nbursts frames of mode at snr_db (over 3 kHz) in white noise, clicks at
 * click_db (none if < -100), the blanker on or off: frames delivered. */
/* A flush (our keydown ended, a backlog dropped): nothing from before it
 * comes out after it -- the delay line's RX_BLANKER_DELAY samples come out as
 * zeros, not counted as blanked -- and the floor is kept, so a click right
 * after the flush is still blanked (#749 review). */
static void test_flush_drops_the_delay_line(void)
{
    enum { PRE = 2 * FS, POST = FS };
    static int16_t pre[PRE], post[POST], ref[POST];
    /* before the flush even samples, after it odd: any even non-zero sample
     * out after the flush came from before it */
    for (int i = 0; i < PRE; i++) {
        int16_t v = clip16(1000.0 * gauss());
        pre[i] = (int16_t)(v & ~1);
        if (!pre[i]) pre[i] = 2;
    }
    for (int i = 0; i < POST; i++) post[i] = ref[i] = (int16_t)(clip16(1000.0 * gauss()) | 1);
    int click = FS / 4;                 /* well inside the first blocks judged */
    post[click] = ref[click] = 30001;

    rx_blanker_t *b = rx_blanker_new(true);
    TEST_ASSERT_NOT_NULL(b);
    run(b, pre, PRE);
    float ref_before = b->ref;
    uint64_t blanked_before = b->blanked;
    rx_blanker_flush(b);
    TEST_ASSERT_EQUAL_FLOAT(ref_before, b->ref);

    run(b, post, POST);
    for (int i = 0; i < RX_BLANKER_DELAY; i++) TEST_ASSERT_EQUAL_INT16(0, post[i]);
    for (int i = RX_BLANKER_DELAY; i < POST; i++) {
        TEST_ASSERT_TRUE_MESSAGE(post[i] == 0 || (post[i] & 1), "a sample from before the flush came out");
        if (post[i]) TEST_ASSERT_EQUAL_INT16(ref[i - RX_BLANKER_DELAY], post[i]);
    }
    TEST_ASSERT_EQUAL_INT16(0, post[click + RX_BLANKER_DELAY]);   /* the click: blanked */
    /* the flushed zeros are not counted: only the click and its ring are */
    TEST_ASSERT_LESS_THAN_UINT64(blanked_before + 2 * 48 + 8, b->blanked);
    TEST_ASSERT_GREATER_THAN_UINT64(blanked_before, b->blanked);

    rx_blanker_flush(NULL);             /* off: a no-op */
    rx_blanker_free(b);
}

static int frames(int mode, double snr_db, int nbursts, double click_db, bool on)
{
    struct freedv *tx = freedv_open(mode), *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(tx, 1);
    freedv_set_frames_per_burst(rx, 1);
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx = freedv_get_n_tx_modem_samples(tx);
    int lead = FS, gap = FS / 2;
    int burst_max = freedv_get_n_tx_preamble_modem_samples(tx) + ntx + freedv_get_n_tx_postamble_modem_samples(tx);
    int cap = lead + nbursts * (burst_max + gap) + FS;
    short *bb = malloc(sizeof(short) * (size_t)burst_max);
    int16_t *x = calloc((size_t)cap, sizeof(int16_t));
    double *y = calloc((size_t)cap, sizeof(double));
    unsigned char payload[2048];
    unsigned char (*sent)[2048] = malloc((size_t)nbursts * 2048);
    int pos = lead, rms_n = 0;
    double rms_acc = 0.0;
    for (int k = 0; k < nbursts; k++) {
        for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(uni() * 256.0);
        uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
        payload[nbytes - 2] = (unsigned char)(crc >> 8);
        payload[nbytes - 1] = (unsigned char)(crc & 0xff);
        memcpy(sent[k], payload, (size_t)nbytes - 2);
        int n = freedv_rawdatapreambletx(tx, bb);
        freedv_rawdatatx(tx, bb + n, payload);
        n += ntx;
        n += freedv_rawdatapostambletx(tx, bb + n);
        double pk = 1.0;
        for (int i = 0; i < n; i++) if (fabs((double)bb[i]) > pk) pk = fabs((double)bb[i]);
        for (int i = 0; i < n; i++) {
            y[pos + i] = bb[i] * 1500.0 / pk;
            rms_acc += y[pos + i] * y[pos + i];
        }
        rms_n += n;
        pos += n + gap;
    }
    double rms = sqrt(rms_acc / rms_n), sigma = rms / sqrt(0.75 * pow(10.0, snr_db / 10.0));
    for (int i = 0; i < cap; i++) y[i] += sigma * gauss();
    if (click_db > -100.0) add_clicks(y, cap, sigma, click_db, 20.0, NULL, NULL, NULL);
    for (int i = 0; i < cap; i++) x[i] = clip16(y[i]);
    rx_blanker_t *b = rx_blanker_new(on);
    run(b, x, cap);
    rx_blanker_free(b);

    int got = 0, p = 0, idle = 0, next = 0;
    short in[8192];
    uint8_t out[2048];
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
    free(bb); free(x); free(y); free(sent);
    return got;
}

static void test_datac3_frames_survive_clicks(void)
{
    /* -1 dB: 3 dB over DATAC3's AWGN cliff */
    int off = frames(FREEDV_MODE_DATAC3, -1.0, 10, 30.0, false);
    int on = frames(FREEDV_MODE_DATAC3, -1.0, 10, 30.0, true);
    printf("DATAC3 at -1 dB, 30 dB clicks 20/s: %d of 10 off, %d on\n", off, on);
    TEST_ASSERT_LESS_OR_EQUAL_INT(2, off);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(9, on);
}

static void test_no_clicks_costs_nothing(void)
{
    int a = frames(FREEDV_MODE_DATAC3, -3.0, 10, -200.0, false);
    int b = frames(FREEDV_MODE_DATAC3, -3.0, 10, -200.0, true);
    printf("DATAC3 at -3 dB, no clicks: %d of 10 off, %d on\n", a, b);
    TEST_ASSERT_EQUAL_INT(a, b);
    /* the control mode's short bursts, strong: every start is a level change */
    int c = frames(FREEDV_MODE_DATAC16, 20.0, 20, -200.0, true);
    printf("DATAC16 at 20 dB, no clicks, on: %d of 20\n", c);
    TEST_ASSERT_EQUAL_INT(20, c);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_is_passthrough);
    RUN_TEST(test_noise_alone_passes_delayed);
    RUN_TEST(test_clicks_are_zeroed_ring_and_all);
    RUN_TEST(test_a_level_change_is_not_blanked);
    RUN_TEST(test_flush_drops_the_delay_line);
    RUN_TEST(test_datac3_frames_survive_clicks);
    RUN_TEST(test_no_clicks_costs_nothing);
    return UNITY_END();
}
