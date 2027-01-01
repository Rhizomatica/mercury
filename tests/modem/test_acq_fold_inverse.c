/*
 * The fold's inverse transform: FFTW where the build has it, kiss_fft as the
 * fallback, and the same decisions either way
 *
 * The folded acquisition search ends each frequency hypothesis with a short
 * inverse transform (nfft/tstep points).  In an FFTW build it runs on an FFTW
 * plan made over the fold's own arrays when the fold is enabled; if the plan
 * cannot be made, or the build has no FFTW, kiss_fft does it.  This test
 * checks that the plan exists exactly where it should, that a refused plan
 * leaves the fold enabled on kiss_fft, and that the two give the same
 * (ct_est, foff_est_hz, timing_mx) on the same input: ct_est equal, the others
 * within 1e-4 relative (the two transforms round differently, ~1e-7).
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
#include "freedv_api_internal.h"
#include "codec2_ofdm.h"
#include "ofdm_internal.h"

void setUp(void) {}
void tearDown(void) {}

static uint32_t rng = 12345;
static double uni(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (double)(rng >> 8) / 16777216.0;
}
static double gauss(void)
{
    double s = 0.0;
    for (int i = 0; i < 12; i++) s += uni();
    return s - 6.0;
}

/* Plan creation is the third allocation the fold's setter makes (kiss cfg,
 * buffer, plan), so refusing the third leaves exactly the plan out. */
#define FAIL_THE_PLAN 3

static struct freedv *open_fold(int mode, int fail_at)
{
    struct freedv *f = freedv_open(mode);
    TEST_ASSERT_NOT_NULL(f);
    freedv_set_frames_per_burst(f, 1);
    if (fail_at) ofdm_acq_fold_test_fail_alloc(f->ofdm, fail_at);
    TEST_ASSERT_EQUAL_INT(1, freedv_set_acq_fold_enable(f, 1));
    return f;
}

static void test_plan_exists_where_it_should(void)
{
    struct freedv *f = open_fold(FREEDV_MODE_DATAC16, 0);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_inv);
#ifdef HAVE_FFTW3F
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_inv_fftw);
#else
    TEST_ASSERT_NULL(f->ofdm->acq_fold_inv_fftw);
#endif
    freedv_close(f);
}

#ifdef HAVE_FFTW3F
static void test_a_refused_plan_leaves_the_fold_on_kiss_fft(void)
{
    struct freedv *f = open_fold(FREEDV_MODE_DATAC16, FAIL_THE_PLAN);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_buf);
    TEST_ASSERT_NOT_NULL(f->ofdm->acq_fold_inv);
    TEST_ASSERT_NULL(f->ofdm->acq_fold_inv_fftw);
    freedv_close(f);
}
#endif

static void same_decisions(int mode)
{
    short chunk[32768];
    struct freedv *a = open_fold(mode, 0);
#ifdef HAVE_FFTW3F
    struct freedv *b = open_fold(mode, FAIL_THE_PLAN);   /* kiss_fft */
    TEST_ASSERT_NULL(b->ofdm->acq_fold_inv_fftw);
#else
    struct freedv *b = open_fold(mode, 0);
#endif
    int bursts = 0;
    for (int step = 0; step < 240; step++) {
        int nin = ofdm_get_nin(a->ofdm);
        TEST_ASSERT_EQUAL_INT(nin, ofdm_get_nin(b->ofdm));
        TEST_ASSERT_TRUE(nin <= (int)(sizeof chunk / sizeof chunk[0]));
        for (int k = 0; k < nin; k++) chunk[k] = (short)(300.0 * gauss());
        if ((step % 4) == 2 && a->ofdm->tx_preamble != NULL) {
            /* a preamble at a different level and a different offset each time */
            double amp = 0.05 + 0.04 * (double)(step % 7);
            int n = a->ofdm->samplesperframe < nin ? a->ofdm->samplesperframe : nin;
            for (int k = 0; k < n; k++) {
                double v = (double)chunk[k] + amp * (double)a->ofdm->tx_preamble[k].real;
                chunk[k] = (short)(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
            }
            bursts++;
        }
        ofdm_sync_search_shorts(a->ofdm, chunk, 1.0f);
        ofdm_sync_search_shorts(b->ofdm, chunk, 1.0f);
        char msg[64];
        snprintf(msg, sizeof msg, "mode %d step %d", mode, step);
        TEST_ASSERT_EQUAL_INT_MESSAGE(a->ofdm->ct_est, b->ofdm->ct_est, msg);
        double fa = a->ofdm->foff_est_hz, fb = b->ofdm->foff_est_hz;
        double ma = a->ofdm->timing_mx, mb = b->ofdm->timing_mx;
        TEST_ASSERT_TRUE_MESSAGE(fabs(fa - fb) <= 1e-4 * (1.0 + fabs(fa)), msg);
        TEST_ASSERT_TRUE_MESSAGE(fabs(ma - mb) <= 1e-4 * (1.0 + fabs(ma)), msg);
    }
    TEST_ASSERT_TRUE(bursts > 20);
    freedv_close(a);
    freedv_close(b);
}

static void test_same_decisions_datac16(void) { same_decisions(FREEDV_MODE_DATAC16); }
static void test_same_decisions_datac4(void)  { same_decisions(FREEDV_MODE_DATAC4); }
static void test_same_decisions_datac1(void)  { same_decisions(FREEDV_MODE_DATAC1); }

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_plan_exists_where_it_should);
#ifdef HAVE_FFTW3F
    RUN_TEST(test_a_refused_plan_leaves_the_fold_on_kiss_fft);
#endif
    RUN_TEST(test_same_decisions_datac16);
    RUN_TEST(test_same_decisions_datac4);
    RUN_TEST(test_same_decisions_datac1);
    return UNITY_END();
}
