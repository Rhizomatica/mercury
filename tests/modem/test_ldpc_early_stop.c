/* test_ldpc_early_stop -- early termination of LDPC decodes that are going
 * nowhere (freedv_set_ldpc_early_stop, docs/LDPC-EARLY-STOP-FINDINGS.md).
 *
 * What must hold:
 *  - off unless asked for: no code in the table and no instance opened has it
 *    set, and a decode of noise runs to the code's iteration limit, as
 *    always;
 *  - the switch reaches an instance from the ini setting and from
 *    MERCURY_RX_EARLY_STOP, and the environment wins;
 *  - on, a decode of noise is abandoned within 30 iterations on DATAC1's
 *    code, and runs to the limit as always on every other code (DATAC17's
 *    and QAM16C2's, DATAC3's);
 *  - on, a codeword that decodes comes out the same, in the same number of
 *    iterations, as with it off (the rule never fires on a decode that is
 *    converging);
 *  - on, a frame at the cliff of DATAC17's code that converges only after a
 *    long stall, and one at the cliff of DATAC1's code that converges late,
 *    give the same bits as with it off.  The first is the case the #702
 *    review found: the first version of the rule abandoned it.
 *
 * The loss at each mode's cliff is a bench figure, not a unit test:
 * docs/LDPC-EARLY-STOP-FINDINGS.md.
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
#include "interldpc.h"
#include "ldpc_flat.h"
#include "ldpc_codes.h"
#include "modem_freedv.h"
#include "mpdecode_core.h"

/* A decode of a long code under ThreadSanitizer costs about twenty times
 * what it does natively, and the sanitizer job has 30 minutes for the whole
 * suite.  Under it every assertion is still made, on every code, over fewer
 * random words. */
#if defined(__SANITIZE_THREAD__)
#define UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define UNDER_TSAN 1
#endif
#endif
#ifdef UNDER_TSAN
#define NOISE_TRIALS 1
#define CONVERGING_TRIALS 4
#else
#define NOISE_TRIALS 3
#define CONVERGING_TRIALS 8
#endif

void setUp(void) {}
void tearDown(void) {}

static uint64_t rng_s = 424242424242ULL;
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

/* The codes of DATAC1/DATAC3 and of DATAC17/QAM16C2. */
static const char *CODES[] = { "H_4096_8192_3d", "H_1024_2048_4f", "H_16200_9720" };

/* The decoder is built at open; the library has no other path. */
static void setup_decoder(struct LDPC *ldpc, const char *name)
{
    ldpc_codes_setup(ldpc, (char *)name);
    TEST_ASSERT_TRUE_MESSAGE(ldpc_flat_attach(ldpc), name);
}

static void test_off_by_default(void)
{
    /* every code of the table, so a code added later cannot ship with it on */
    for (int i = 0; i < ldpc_codes_num(); i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ldpc_codes[i].early_stop, ldpc_codes[i].name);
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, (char *)CODES[0]);
    TEST_ASSERT_EQUAL_INT(0, ldpc.early_stop);
    /* the rule is resolved to its one code once, at setup */
    for (int i = 0; i < ldpc_codes_num(); i++) {
        struct LDPC c;
        ldpc_codes_setup(&c, ldpc_codes[i].name);
        TEST_ASSERT_EQUAL_INT_MESSAGE(strcmp(ldpc_codes[i].name, "H_4096_8192_3d") == 0, c.early_stop_code,
                                      ldpc_codes[i].name);
    }
    struct freedv *f = freedv_open(FREEDV_MODE_DATAC1);
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_ldpc_early_stop(f));
    freedv_set_ldpc_early_stop(f, 1);
    TEST_ASSERT_EQUAL_INT(1, freedv_get_ldpc_early_stop(f));
    freedv_set_ldpc_early_stop(f, 0);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_ldpc_early_stop(f));
    freedv_close(f);
    TEST_ASSERT_EQUAL_INT(0, freedv_get_ldpc_early_stop(NULL));
    freedv_set_ldpc_early_stop(NULL, 1); /* must not crash */
}

/* What an instance opened through the modem backend (the way mercury opens
 * them) has for the switch. */
static int backend_opens_with(int mode)
{
    void *ctx = modem_backend_freedv.open(mode);
    TEST_ASSERT_NOT_NULL(ctx);
    int on = freedv_get_ldpc_early_stop((struct freedv *)ctx);
    modem_backend_freedv.close(ctx);
    return on;
}

static void test_switch_reaches_the_instances(void)
{
    static const int MODES[] = { FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2 };
    unsetenv("MERCURY_RX_EARLY_STOP");
    /* nothing asked for: off on every mode */
    for (unsigned m = 0; m < sizeof(MODES) / sizeof(MODES[0]); m++)
        TEST_ASSERT_EQUAL_INT(0, backend_opens_with(MODES[m]));
    /* the ini setting */
    modem_freedv_set_early_stop(1);
    for (unsigned m = 0; m < sizeof(MODES) / sizeof(MODES[0]); m++)
        TEST_ASSERT_EQUAL_INT(1, backend_opens_with(MODES[m]));
    /* the environment wins over it, both ways; empty counts as unset */
    setenv("MERCURY_RX_EARLY_STOP", "0", 1);
    TEST_ASSERT_EQUAL_INT(0, backend_opens_with(FREEDV_MODE_DATAC1));
    setenv("MERCURY_RX_EARLY_STOP", "", 1);
    TEST_ASSERT_EQUAL_INT(1, backend_opens_with(FREEDV_MODE_DATAC1));
    modem_freedv_set_early_stop(0);
    TEST_ASSERT_EQUAL_INT(0, backend_opens_with(FREEDV_MODE_DATAC1));
    setenv("MERCURY_RX_EARLY_STOP", "1", 1);
    TEST_ASSERT_EQUAL_INT(1, backend_opens_with(FREEDV_MODE_DATAC1));
    unsetenv("MERCURY_RX_EARLY_STOP");
    TEST_ASSERT_EQUAL_INT(0, backend_opens_with(FREEDV_MODE_DATAC1));
}

static void test_noise_stops_early_only_when_on(void)
{
    for (unsigned c = 0; c < sizeof(CODES) / sizeof(CODES[0]); c++) {
        struct LDPC ldpc;
        setup_decoder(&ldpc, CODES[c]);
        int n = ldpc.CodeLength;
        float *llr = malloc(sizeof(float) * (size_t)n);
        uint8_t *out = malloc((size_t)n);
        for (int trial = 0; trial < NOISE_TRIALS; trial++) {
            for (int i = 0; i < n; i++) llr[i] = (float)(2.0 * gauss());
            int pcc = 0;
            ldpc.early_stop = 0;
            int it_off = run_ldpc_decoder(&ldpc, out, llr, &pcc);
            ldpc.early_stop = 1;
            int it_on = run_ldpc_decoder(&ldpc, out, llr, &pcc);
            char msg[120];
            snprintf(msg, sizeof(msg), "%s: noise ran %d iterations off, %d on (limit %d)", CODES[c], it_off, it_on,
                     ldpc.max_iter);
            TEST_ASSERT_EQUAL_INT_MESSAGE(ldpc.max_iter, it_off, msg);
            /* the rule is for DATAC1's code; any other runs to its limit */
            if (strcmp(CODES[c], "H_4096_8192_3d") == 0)
                TEST_ASSERT_TRUE_MESSAGE(it_on <= 30, msg);
            else
                TEST_ASSERT_EQUAL_INT_MESSAGE(ldpc.max_iter, it_on, msg);
            /* a decode stopped early reports the checks it left unsatisfied,
             * so no caller can take it for a frame that decoded */
            TEST_ASSERT_TRUE_MESSAGE(pcc < ldpc.NumberParityBits, msg);
        }
        free(llr);
        free(out);
        ldpc_flat_detach(&ldpc);
    }
}

/* The all-zero word is a codeword of every linear code.  Positive soft bits
 * mean 0; noise strong enough to need several iterations. */
static void test_converging_decode_is_the_same(void)
{
    for (unsigned c = 0; c < sizeof(CODES) / sizeof(CODES[0]); c++) {
        struct LDPC ldpc;
        setup_decoder(&ldpc, CODES[c]);
        int n = ldpc.CodeLength;
        float *llr = malloc(sizeof(float) * (size_t)n);
        uint8_t *a = malloc((size_t)n), *b = malloc((size_t)n);
        static const double SIGMA[] = { 0.80, 0.68, 0.62 };
        double sigma = SIGMA[c];
        int multi = 0, converged = 0;
        for (int trial = 0; trial < CONVERGING_TRIALS; trial++) {
            for (int i = 0; i < n; i++) llr[i] = (float)(2.0 * (1.0 + sigma * gauss()) / (sigma * sigma));
            int pa = 0, pb = 0;
            ldpc.early_stop = 0;
            int ia = run_ldpc_decoder(&ldpc, a, llr, &pa);
            ldpc.early_stop = 1;
            int ib = run_ldpc_decoder(&ldpc, b, llr, &pb);
            char msg[120];
            snprintf(msg, sizeof(msg), "%s trial %d: %d iterations off, %d on", CODES[c], trial, ia, ib);
            if (ia >= ldpc.max_iter) continue; /* did not decode: not this test's case */
            converged++;
            TEST_ASSERT_EQUAL_INT_MESSAGE(ia, ib, msg);
            TEST_ASSERT_EQUAL_INT_MESSAGE(pa, pb, msg);
            TEST_ASSERT_EQUAL_MEMORY_MESSAGE(a, b, (size_t)n, msg);
            if (ia > 3) multi++;
        }
        TEST_ASSERT_TRUE_MESSAGE(converged >= 3, "the noise is too heavy: too few decodes converged");
        TEST_ASSERT_TRUE_MESSAGE(multi > 0, "the noise is too light: every decode converged at once");
        free(llr);
        free(a);
        free(b);
        ldpc_flat_detach(&ldpc);
    }
}

/* A frame at the cliff of a code, made the same on every platform: random
 * data from a fixed seed, encoded, BPSK, and Gaussian noise (the sum of 12
 * uniforms) scaled to LLRs in integer arithmetic, so the decoder gets
 * bit-identical input everywhere.  aq and bq are 2/sigma^2 and 2/sigma in
 * Q16. */
static void cliff_frame(struct LDPC *ldpc, uint64_t seed, int64_t aq, int64_t bq, unsigned char *data, float *llr)
{
    uint64_t s = seed * 0x9E3779B97F4A7C15ULL + 1;
#define U20() (s ^= s >> 12, s ^= s << 25, s ^= s >> 27, (uint32_t)((s * 2685821657736338717ULL) >> 44))
    int ndata = ldpc->data_bits_per_frame, ncoded = ldpc->coded_bits_per_frame;
    int *cw = malloc(sizeof(int) * (size_t)ncoded);
    for (int i = 0; i < ndata; i++) data[i] = U20() & 1;
    ldpc_encode_frame(ldpc, cw, data);
    for (int i = 0; i < ncoded; i++) {
        int64_t g = -6 * (1 << 20);
        for (int k = 0; k < 12; k++) g += U20();
        int64_t v = aq * (cw[i] ? -1 : 1) * (1 << 20) + bq * g; /* Q36 */
        llr[i] = (float)v * (1.0f / 68719476736.0f);
    }
#undef U20
    free(cw);
}

/* off: it decodes, late (more than min_iter iterations); on: the same bits,
 * pcc and iterations.  Under ThreadSanitizer only the decode with the switch
 * on, checked against the data sent: a decode of these codes costs twenty
 * times as much there. */
static void late_frame_is_the_same(const char *code, int ndata, uint64_t seed, int64_t aq, int64_t bq, int min_iter)
{
    struct LDPC ldpc;
    setup_decoder(&ldpc, code);
    set_data_bits_per_frame(&ldpc, ndata);
    unsigned char *data = malloc((size_t)ndata);
    float *llr = malloc(sizeof(float) * (size_t)ldpc.coded_bits_per_frame);
    uint8_t *a = malloc((size_t)ldpc.CodeLength), *b = malloc((size_t)ldpc.CodeLength);
    cliff_frame(&ldpc, seed, aq, bq, data, llr);
    int pa = 0, pb = 0, ia = 0, ib = 0;
    char msg[160];
#ifndef UNDER_TSAN
    ldpc.early_stop = 0;
    ldpc_decode_frame(&ldpc, &pa, &ia, a, llr);
    snprintf(msg, sizeof(msg), "%s seed %llu off: %d iterations, %d/%d checks", code, (unsigned long long)seed, ia, pa,
             ldpc.NumberParityBits);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(data, a, (size_t)ndata, msg);
    TEST_ASSERT_TRUE_MESSAGE(ia > min_iter, msg);
#endif
    ldpc.early_stop = 1;
    ldpc_decode_frame(&ldpc, &pb, &ib, b, llr);
    snprintf(msg, sizeof(msg), "%s seed %llu: off %d iterations %d checks, on %d iterations %d checks", code,
             (unsigned long long)seed, ia, pa, ib, pb);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(data, b, (size_t)ndata, msg);
#ifndef UNDER_TSAN
    TEST_ASSERT_EQUAL_INT_MESSAGE(ia, ib, msg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(pa, pb, msg);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(a, b, (size_t)ldpc.CodeLength, msg);
#endif
    free(data);
    free(llr);
    free(a);
    free(b);
    ldpc_flat_detach(&ldpc);
}

/* DATAC17's code as DATAC17 uses it (9488 data bits, the rest of the 9720
 * known), sigma 0.79: off, the count of satisfied checks creeps at about
 * 60 % until iteration 40 or so, then the decode converges at iteration 47
 * (gcc on x86-64; the same with x87 arithmetic).  The first version of the
 * rule (it applied to this code, 10 iterations, 80 %) abandoned it at
 * iteration 18 with 3978 of 6480 checks. */
static void test_datac17_cliff_frame_after_a_stall(void)
{
    late_frame_is_the_same("H_16200_9720", 9488, 68, 210018, 165914, 40);
}

/* DATAC1's code (4096 data bits), sigma 0.90: off, the count stalls at about
 * 91 % for some 20 iterations and the decode converges at iteration 60.  The
 * rule must keep it: a stall that high is a decode on its way. */
static void test_datac1_cliff_frame_converging_late(void)
{
    late_frame_is_the_same("H_4096_8192_3d", 4096, 1238, 161817, 145636, 50);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_by_default);
    RUN_TEST(test_switch_reaches_the_instances);
    RUN_TEST(test_noise_stops_early_only_when_on);
    RUN_TEST(test_converging_decode_is_the_same);
    RUN_TEST(test_datac17_cliff_frame_after_a_stall);
    RUN_TEST(test_datac1_cliff_frame_converging_late);
    return UNITY_END();
}
