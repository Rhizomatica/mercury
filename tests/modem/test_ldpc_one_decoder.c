/* test_ldpc_one_decoder -- the library's one LDPC decoder: the flat-array
 * decoder with its SIMD kernels, built when the instance is opened
 * (docs/LDPC-FAST-FINDINGS.md).  There is no switch and no second decoder in
 * the library; the stock one lives in tests/modem/ldpc_stock_ref.c only as
 * the reference test_ldpc_flat compares against.
 *
 * What must hold:
 *  - every FreeDV instance with LDPC is opened with the decoder, and the
 *    kernel it picked is one this build has and this CPU runs;
 *  - a decode goes through that decoder (the instance's decode count moves);
 *  - real bursts of DATAC1 and DATAC16 near their cliffs decode through
 *    freedv_rawdatarx(), frame for frame.
 *
 * Both receivers of a trial are fed the same samples; noise is a seeded
 * generator, so the counts are the same on every run.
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
#include "modem_backend.h"
#include "modem_freedv.h"
#include "ldpc_flat.h"

void setUp(void) {}
void tearDown(void) {}

static uint64_t rng_s = 20261202ULL;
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

#define PEAK 4000.0

static int make_burst(struct freedv *tx, double snr3k, short *buf)
{
    int nbytes = freedv_get_bits_per_modem_frame(tx) / 8;
    int ntx = freedv_get_n_tx_modem_samples(tx);
    unsigned char payload[2048];
    short *b = malloc(sizeof(short) * (size_t)(4 * ntx));
    for (int i = 0; i < nbytes - 2; i++) payload[i] = (unsigned char)(uni() * 256.0);
    uint16_t crc = freedv_gen_crc16(payload, nbytes - 2);
    payload[nbytes - 2] = (unsigned char)(crc >> 8);
    payload[nbytes - 1] = (unsigned char)(crc & 0xff);
    int n = freedv_rawdatapreambletx(tx, b);
    freedv_rawdatatx(tx, b + n, payload);
    n += ntx;
    n += freedv_rawdatapostambletx(tx, b + n);
    double ps = 0.0, pk = 0.0;
    for (int i = 0; i < n; i++) {
        ps += (double)b[i] * b[i];
        if (fabs((double)b[i]) > pk) pk = fabs((double)b[i]);
    }
    double g = PEAK / pk;
    ps = ps / n * g * g;
    double sigma = sqrt(ps / (pow(10.0, snr3k / 10.0) * (3000.0 / 4000.0)));
    int lead = 3200, total = lead + n + n;
    for (int i = 0; i < total; i++) {
        double s = sigma * gauss();
        if (i >= lead && i < lead + n) s += b[i - lead] * g;
        if (s > 32767.0) s = 32767.0;
        if (s < -32768.0) s = -32768.0;
        buf[i] = (short)lrint(s);
    }
    free(b);
    return total;
}

struct result {
    int frames;          /* packets finished (decoded or not) */
    int ok;              /* delivered: CRC valid */
};

static void run_rx(struct freedv *rx, const short *buf, int total, struct result *r)
{
    unsigned char out[2048];
    short chunk[8192];
    int pos = 0;
    freedv_set_sync(rx, FREEDV_SYNC_UNSYNC);
    while (pos < total) {
        int nin = freedv_nin(rx);
        if (nin > 8192) break;
        for (int i = 0; i < nin; i++) chunk[i] = pos + i < total ? buf[pos + i] : 0;
        pos += nin;
        int nb = (int)freedv_rawdatarx(rx, out, chunk);
        int st = freedv_get_rx_status(rx);
        if (st & (FREEDV_RX_BITS | FREEDV_RX_BIT_ERRORS)) {
            r->frames++;
            r->ok += nb > 0;
        }
    }
}

static const modem_backend_t *BE;

static int kernel_known(const char *k)
{
    const char *names[16];
    int nn = ldpc_flat_variants(names, 16);
    for (int i = 0; i < nn; i++)
        if (strcmp(k, names[i]) == 0)
            return 1;
    return 0;
}

static void test_open_builds_the_decoder(void)
{
    int modes[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC3,
                    FREEDV_MODE_DATAC17 };
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        void *c = BE->open(modes[i]);
        TEST_ASSERT_NOT_NULL(c);
        const char *k = freedv_get_ldpc_kernel((struct freedv *)c);
        TEST_ASSERT_NOT_NULL(k);
        TEST_ASSERT_TRUE_MESSAGE(kernel_known(k), k);
        TEST_ASSERT_EQUAL_INT(0, (int)freedv_get_ldpc_decodes((struct freedv *)c));
        BE->close(c);   /* the decoder is freed with the instance */
    }

    void *fsk = BE->open(FREEDV_MODE_FSK_LDPC);
    if (fsk != NULL) {
        const char *k = freedv_get_ldpc_kernel((struct freedv *)fsk);
        TEST_ASSERT_NOT_NULL(k);
        TEST_ASSERT_TRUE_MESSAGE(kernel_known(k), k);
        BE->close(fsk);
    }
}

static void test_decode_uses_the_decoder(void)
{
    struct freedv *tx = freedv_open(FREEDV_MODE_DATAC16);
    void *c = BE->open(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_NOT_NULL(c);
    struct freedv *f = (struct freedv *)c;
    const char *k = freedv_get_ldpc_kernel(f);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_EQUAL_INT(0, (int)freedv_get_ldpc_decodes(f));

    freedv_set_frames_per_burst(f, 1);
    freedv_set_ldpc_early_stop(f, 0);
    short *buf = malloc(sizeof(short) * 400000);
    struct result r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 3; i++) {   /* clean bursts: they decode */
        int total = make_burst(tx, 10.0, buf);
        run_rx(f, buf, total, &r);
    }
    TEST_ASSERT_TRUE_MESSAGE(r.frames > 0, "no frame reached the receiver");
    TEST_ASSERT_TRUE_MESSAGE(freedv_get_ldpc_decodes(f) > 0,
                             "no decode reached the instance's decoder");
    TEST_ASSERT_EQUAL_STRING(k, freedv_get_ldpc_kernel(f));
    free(buf);
    freedv_close(tx);
    BE->close(c);
}

/* Bursts of `mode` at each SNR in snrs[], decoded by one receiver (the only
 * decoder the library has).  need_lost: the set must hold a frame that fails
 * to decode as well as one that is delivered. */
static void bursts_decode(int mode, const double *snrs, int nsnr, int per_snr, int need_lost)
{
    struct freedv *tx = freedv_open(mode);
    struct freedv *rx = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_NOT_NULL(rx);
    freedv_set_frames_per_burst(rx, 1);
    freedv_set_ldpc_early_stop(rx, 0);
    short *buf = malloc(sizeof(short) * 400000);
    struct result r;
    memset(&r, 0, sizeof(r));
    for (int s = 0; s < nsnr; s++)
        for (int t = 0; t < per_snr; t++) {
            int total = make_burst(tx, snrs[s], buf);
            run_rx(rx, buf, total, &r);
        }
    char msg[200];
    snprintf(msg, sizeof(msg), "mode %d: frames %d, delivered %d, decodes %ld", mode, r.frames, r.ok,
             freedv_get_ldpc_decodes(rx));
    printf("# %s\n", msg);
    TEST_ASSERT_TRUE_MESSAGE(r.frames > 0, msg);
    TEST_ASSERT_TRUE_MESSAGE(r.ok > 0, msg);
    if (need_lost) TEST_ASSERT_TRUE_MESSAGE(r.ok < r.frames, msg);
    TEST_ASSERT_TRUE_MESSAGE(freedv_get_ldpc_decodes(rx) >= r.frames, msg);
    free(buf);
    freedv_close(tx);
    freedv_close(rx);
}

static void test_datac1_near_cliff(void)
{
    /* Fitting paths to the pilots brings all nine old bursts (0.5 to
     * 2.5 dB) through. Include a point below the new cliff as well. */
#if defined(__SANITIZE_THREAD__)
    static const double snr[] = { -2.0, 2.5 }; /* one burst lost, one delivered */
    bursts_decode(FREEDV_MODE_DATAC1, snr, 2, 1, 1);
#else
    static const double snr[] = { 0.5, 1.5, 2.5, -2.0 };
    bursts_decode(FREEDV_MODE_DATAC1, snr, 4, 3, 1);
#endif
}

static void test_datac16_near_cliff(void)
{
#if defined(__SANITIZE_THREAD__)
    /* DATAC16 loses most of its bursts at acquisition, not in the decoder:
     * this short set (TSan is slow) has no failed decode, the full one has */
    static const double snr[] = { -10.5, -7.5 };
    bursts_decode(FREEDV_MODE_DATAC16, snr, 2, 2, 0);
#else
    static const double snr[] = { -10.5, -9.0, -7.5 };
    bursts_decode(FREEDV_MODE_DATAC16, snr, 3, 6, 1);
#endif
}

/* A new instance for every packet: a long run on one receiver hides
 * the first packet's soft-decision scale. */
static void test_qam64_first_burst(void)
{
    struct freedv *tx = freedv_open(FREEDV_MODE_QAM64C2);
    TEST_ASSERT_NOT_NULL(tx);
    freedv_set_frames_per_burst(tx, 1);
    int n = freedv_get_n_tx_preamble_modem_samples(tx) +
            freedv_get_n_tx_modem_samples(tx) + freedv_get_n_tx_postamble_modem_samples(tx);
    short *buf = malloc((size_t)(3200 + 2 * n) * sizeof(*buf));
    TEST_ASSERT_NOT_NULL(buf);
    struct result r = {0};
    rng_s = 20261222ULL;
    for (int i = 0; i < 12; i++) {
        struct freedv *rx = freedv_open(FREEDV_MODE_QAM64C2);
        TEST_ASSERT_NOT_NULL(rx);
        freedv_set_frames_per_burst(rx, 1);
        int total = make_burst(tx, 13.25, buf);
        run_rx(rx, buf, total, &r);
        freedv_close(rx);
    }
    free(buf);
    freedv_close(tx);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(10, r.ok);
}

int main(void)
{
    BE = &modem_backend_freedv;
    UNITY_BEGIN();
    RUN_TEST(test_open_builds_the_decoder);
    RUN_TEST(test_decode_uses_the_decoder);
    RUN_TEST(test_datac1_near_cliff);
    RUN_TEST(test_datac16_near_cliff);
    RUN_TEST(test_qam64_first_burst);
    return UNITY_END();
}
