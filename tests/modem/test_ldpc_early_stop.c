/* test_ldpc_early_stop -- early termination of LDPC decodes that are going
 * nowhere (freedv_set_ldpc_early_stop, docs/LDPC-EARLY-STOP-FINDINGS.md).
 *
 * What must hold:
 *  - off unless asked for: no code in the table and no instance opened has it
 *    set, and a decode of noise runs to the code's iteration limit, as
 *    always;
 *  - the switch reaches an instance from the ini setting and from
 *    MERCURY_RX_EARLY_STOP, and the environment wins;
 *  - on, a decode of noise is abandoned within 30 iterations on the long
 *    codes, and runs to the limit as always on a short one;
 *  - on, a codeword that decodes comes out the same, in the same number of
 *    iterations, as with it off (the rule never fires on a decode that is
 *    converging).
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

static void test_off_by_default(void)
{
    /* every code of the table, so a code added later cannot ship with it on */
    for (int i = 0; i < ldpc_codes_num(); i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ldpc_codes[i].early_stop, ldpc_codes[i].name);
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, (char *)CODES[0]);
    TEST_ASSERT_EQUAL_INT(0, ldpc.early_stop);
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
        ldpc_codes_setup(&ldpc, (char *)CODES[c]);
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
            /* the rule is for the long codes; a short one runs to its limit */
            if (ldpc.NumberParityBits >= 2048)
                TEST_ASSERT_TRUE_MESSAGE(it_on <= 30, msg);
            else
                TEST_ASSERT_EQUAL_INT_MESSAGE(ldpc.max_iter, it_on, msg);
        }
        free(llr);
        free(out);
    }
}

/* The all-zero word is a codeword of every linear code.  Positive soft bits
 * mean 0; noise strong enough to need several iterations. */
static void test_converging_decode_is_the_same(void)
{
    for (unsigned c = 0; c < sizeof(CODES) / sizeof(CODES[0]); c++) {
        struct LDPC ldpc;
        ldpc_codes_setup(&ldpc, (char *)CODES[c]);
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
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_by_default);
    RUN_TEST(test_switch_reaches_the_instances);
    RUN_TEST(test_noise_stops_early_only_when_on);
    RUN_TEST(test_converging_decode_is_the_same);
    return UNITY_END();
}
