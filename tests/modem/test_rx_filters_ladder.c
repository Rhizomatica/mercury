/* The receive-side audio filters against the signals of the newer rungs.
 *
 * test_rx_notch.c proves that Mercury's own signals never engage the carrier
 * notch for the control mode, the older OFDM rungs and synthetic hopping
 * tones.  The ladders also carry signals of other shapes:
 *
 *   PSK3      three differential-QPSK carriers at 900, 1500 and 2100 Hz,
 *             100 baud each (modem/psk): three narrow humps in a wide
 *             passband
 *   PSKC      the short control frame on the same carriers
 *   MFSK_W2   the 2 kHz MFSK rung, and the three older MFSK geometries
 *             through their backend
 *   DATAN1, QAM16N1, QAM16N2      (BW500)
 *   DATAC17W, QAM16C2W            (BW2750, 44 carriers)
 *
 * This file runs the notch over back-to-back bursts of each, 40 s of each:
 * it must never engage, and the audio must come out bit for bit.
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
#include "modem_backend.h"
#include "modem_mfsk.h"
#include "modem_psk.h"
#include "rx_notch.h"

void setUp(void) {}
void tearDown(void) {}

#define FS 8000

/* Seconds of bursts per signal: 40 s each, about 2 s of CPU for the file
 * (7 s under ThreadSanitizer). */
#define TRAIN_SECONDS 40

static uint64_t rng_s = 88172645463325252ULL;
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

/* ---- the signals ---- */

/* Not sig_t: BSD's <signal.h> has a type of that name (macOS). */
typedef struct {
    const char *name;
    int mode;
    int kind;        /* 0: OFDM through freedv, 1: MFSK backend, 2: PSK backend */
} own_sig_t;

static const own_sig_t sigs[] = {
    { "PSK3", MERCURY_MODE_PSK3, 2 },
    { "PSKC", MERCURY_MODE_PSKC, 2 },
    { "MFSK_W2", MERCURY_MODE_MFSK_W2, 1 },
    { "MFSK_W4", MERCURY_MODE_MFSK_W4, 1 },
    { "MFSK", MERCURY_MODE_MFSK, 1 },
    { "MFSK_N16", MERCURY_MODE_MFSK_N16, 1 },
    { "MFSK_N32", MERCURY_MODE_MFSK_N32, 1 },
    { "DATAN1", FREEDV_MODE_DATAN1, 0 },
    { "QAM16N1", FREEDV_MODE_QAM16N1, 0 },
    { "QAM16N2", FREEDV_MODE_QAM16N2, 0 },
    { "DATAC17W", FREEDV_MODE_DATAC17W, 0 },
    { "QAM16C2W", FREEDV_MODE_QAM16C2W, 0 },
};
#define NSIG (sizeof(sigs) / sizeof(sigs[0]))

enum { TRAIN_N = 40 * FS, BURST_CAP = 60 * FS };
static int16_t burst[BURST_CAP];
static int16_t train[TRAIN_N], work[TRAIN_N];

/* One burst (preamble, one frame, postamble) with a random payload. */
static int one_burst(const own_sig_t *s, void *h)
{
    int n = 0;
    if (s->kind == 0) {
        struct freedv *tx = h;
        int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
        unsigned char payload[2048];
        for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(uni() * 256.0);
        uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
        payload[nbytes - 2] = (unsigned char)(crc >> 8);
        payload[nbytes - 1] = (unsigned char)(crc & 0xff);
        n = freedv_rawdatapreambletx(tx, burst);
        freedv_rawdatatx(tx, burst + n, payload);
        n += freedv_get_n_tx_modem_samples(tx);
        n += freedv_rawdatapostambletx(tx, burst + n);
    } else {
        const modem_backend_t *be = s->kind == 1 ? &modem_backend_mfsk : &modem_backend_psk;
        int fb = be->bits_per_frame(h) / 8;
        uint8_t frame[2048];
        for (int i = 0; i < fb - 2; i++) frame[i] = (uint8_t)(uni() * 256.0);
        uint16_t c = freedv_gen_crc16(frame, fb - 2);
        frame[fb - 2] = (uint8_t)(c >> 8);
        frame[fb - 1] = (uint8_t)(c & 0xff);
        n += be->preamble_tx(h, burst + n);
        n += be->rawdata_tx(h, burst + n, frame);
        n += be->postamble_tx(h, burst + n);
    }
    TEST_ASSERT_TRUE(n > 0 && n <= BURST_CAP);
    return n;
}

/* Back-to-back bursts (100 ms gaps) at `peak`, for up to `seconds`, with
 * noise of standard deviation `sigma` over everything.  Returns the samples
 * filled. */
static int fill_train(const own_sig_t *s, double peak, double sigma, int seconds)
{
    void *h;
    const modem_backend_t *be = s->kind == 1 ? &modem_backend_mfsk : &modem_backend_psk;
    if (s->kind == 0) {
        h = freedv_open(s->mode);
        TEST_ASSERT_NOT_NULL_MESSAGE(h, s->name);
        freedv_set_frames_per_burst(h, 1);
    } else {
        h = be->open(s->mode);
        TEST_ASSERT_NOT_NULL_MESSAGE(h, s->name);
        be->configure(h, 1, 0);
    }
    int cap = seconds * FS, pos = 0, gap = FS / 10, nb = 0;
    for (;;) {
        int n = one_burst(s, h);
        if (pos + n + gap > cap) break;
        double pk = 0.0;
        for (int i = 0; i < n; i++) if (fabs((double)burst[i]) > pk) pk = fabs((double)burst[i]);
        for (int i = 0; i < n; i++) train[pos + i] = clip16(burst[i] * peak / pk);
        pos += n;
        for (int i = 0; i < gap; i++) train[pos + i] = 0;
        pos += gap;
        nb++;
    }
    if (s->kind == 0) freedv_close(h); else be->close(h);
    TEST_ASSERT_TRUE_MESSAGE(nb >= 1, s->name); /* the longest burst here (MFSK_N16) is 16 s */
    for (int i = 0; i < pos; i++) train[i] = clip16(train[i] + sigma * gauss());
    return pos;
}

static void test_notch_never_engages(void)
{
    static rx_notch_t g; /* 43 kB: not on the stack */
    for (unsigned k = 0; k < NSIG; k++) {
        int n = fill_train(&sigs[k], 12000.0, 30.0, TRAIN_SECONDS);
        memcpy(work, train, sizeof(int16_t) * (size_t)n);
        rx_notch_init(&g, true, FS);
        for (int pos = 0; pos < n; pos += 160) rx_notch_process(&g, work + pos, n - pos < 160 ? n - pos : 160);
        char msg[96];
        snprintf(msg, sizeof(msg), "%s: %.1f s of bursts engaged the notch", sigs[k].name, n / (double)FS);
        printf("    %s: %.1f s of bursts, %llu engagements\n", sigs[k].name, n / (double)FS,
               (unsigned long long)g.engaged);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, g.engaged, msg);
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(train, work, sizeof(int16_t) * (size_t)n, msg);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_notch_never_engages);
    return UNITY_END();
}
