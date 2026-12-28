/*
 * ofdm_acq_fold_product(): the folded product is the one the block loop gave
 *
 * For each frequency hypothesis the folded acquisition search sums, over the
 * coarse timing step's tstep blocks, A * conj(B rotated by k0 bins) into a
 * short spectrum.  It used to add one block at a time into that spectrum; it
 * now adds all the blocks for a bin in registers and stores once.  This test
 * keeps the block-at-a-time loop as ref_fold_product() and requires every
 * output float to be bit for bit equal, for the lengths the modes use, every
 * bin shift the search can ask for (|shift| < nfft, the documented range),
 * other block counts and small odd sizes, and checks that nothing is written
 * past the end of the output.  Where float sums are not rounded to float
 * after each step (i386's x87 unit) or may be fused (FMA, aarch64), the
 * results can differ in the last place; the outputs are then compared with a
 * small relative tolerance and only the guard values stay exact.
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
#include "codec2_ofdm.h"
#include "fp_exact.h"

#if FP_EXACT && !defined(__FMA__) && !defined(__aarch64__) && !defined(__ARM_FEATURE_FMA)
#define EXACT 1
#else
#define EXACT 0
#endif
#define TOL 1e-4 /* relative to 1 + |value|; the sums are of order 10 to 100 */

typedef struct { float r, i; } cpx;

void setUp(void) {}
void tearDown(void) {}

/* The loop as it was in acq_fold_coarse_one(). */
static void ref_fold_product(const cpx *A, const cpx *B, cpx *C_fold, int nfft,
                             int nfft_dec, int tstep, int k0)
{
    int ks = -k0;
    if (ks < 0) ks += nfft;
    memset(C_fold, 0, sizeof(cpx) * (size_t)nfft_dec);
    for (int r = 0; r < tstep; r++) {
        const cpx *A_blk = A + r * nfft_dec;
        int rem = nfft - ks;
        if (rem >= nfft_dec) {
            const cpx *B_blk = B + ks;
            for (int j = 0; j < nfft_dec; j++) {
                float br = B_blk[j].r, bi = B_blk[j].i;
                C_fold[j].r += A_blk[j].r * br + A_blk[j].i * bi;
                C_fold[j].i += A_blk[j].i * br - A_blk[j].r * bi;
            }
            ks += nfft_dec;
            if (ks == nfft) ks = 0;
        } else {
            const cpx *B_hi = B + ks;
            for (int j = 0; j < rem; j++) {
                float br = B_hi[j].r, bi = B_hi[j].i;
                C_fold[j].r += A_blk[j].r * br + A_blk[j].i * bi;
                C_fold[j].i += A_blk[j].i * br - A_blk[j].r * bi;
            }
            for (int j = rem; j < nfft_dec; j++) {
                float br = B[j - rem].r, bi = B[j - rem].i;
                C_fold[j].r += A_blk[j].r * br + A_blk[j].i * bi;
                C_fold[j].i += A_blk[j].i * br - A_blk[j].r * bi;
            }
            ks = nfft_dec - rem;
        }
    }
}

static uint32_t rng = 4242;
static float rnd(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (float)(rng >> 8) / 16777216.0f - 0.5f;
}

#define GUARD 4

/* nfft = tstep * nfft_dec; every shift in the list, byte for byte. */
static void check(int nfft_dec, int tstep, const int *shifts, int nshift)
{
    int nfft = nfft_dec * tstep;
    cpx *A = malloc((size_t)nfft * sizeof *A);
    cpx *B = malloc((size_t)nfft * sizeof *B);
    cpx *want = malloc((size_t)(nfft_dec + GUARD) * sizeof *want);
    cpx *got = malloc((size_t)(nfft_dec + GUARD) * sizeof *got);
    TEST_ASSERT_NOT_NULL(A); TEST_ASSERT_NOT_NULL(B);
    TEST_ASSERT_NOT_NULL(want); TEST_ASSERT_NOT_NULL(got);
    for (int i = 0; i < nfft; i++) {
        A[i].r = rnd() * 40.0f; A[i].i = rnd() * 40.0f;
        B[i].r = rnd() * 3.0f;  B[i].i = rnd() * 3.0f;
    }
    for (int s = 0; s < nshift; s++) {
        /* the function's range is |k0| < nfft; beyond it the reference reads before B */
        if (abs(shifts[s]) >= nfft) continue;
        for (int g = 0; g < GUARD; g++) {
            want[nfft_dec + g].r = got[nfft_dec + g].r = 123.5f;
            want[nfft_dec + g].i = got[nfft_dec + g].i = -77.25f;
        }
        /* garbage in the output: the new code must not rely on a zeroed C */
        for (int j = 0; j < nfft_dec; j++) { got[j].r = 9e9f; got[j].i = -9e9f; }
        ref_fold_product(A, B, want, nfft, nfft_dec, tstep, shifts[s]);
        ofdm_acq_fold_product(&A[0].r, &B[0].r, &got[0].r, nfft, nfft_dec, tstep, shifts[s]);
        char msg[80];
        snprintf(msg, sizeof msg, "nfft %d dec %d tstep %d shift %d", nfft, nfft_dec, tstep, shifts[s]);
#if EXACT
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(want, got, (size_t)(nfft_dec + GUARD) * sizeof *want, msg);
#else
        for (int j = 0; j < nfft_dec; j++) {
            TEST_ASSERT_TRUE_MESSAGE(fabs((double)want[j].r - (double)got[j].r) <= TOL * (1.0 + fabs((double)want[j].r)), msg);
            TEST_ASSERT_TRUE_MESSAGE(fabs((double)want[j].i - (double)got[j].i) <= TOL * (1.0 + fabs((double)want[j].i)), msg);
        }
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(want + nfft_dec, got + nfft_dec, (size_t)GUARD * sizeof *want, msg);
#endif
    }
    free(A); free(B); free(want); free(got);
}

static void test_the_modes_lengths_and_step(void)
{
    /* 3200 points folded by 4 (800), and the 1600-point case (400) */
    static const int dec[] = { 800, 400 };
    for (size_t d = 0; d < sizeof dec / sizeof dec[0]; d++) {
        int n = dec[d] * 4, sh[] = { 0, 1, -1, 2, -2, 5, -5, 10, -10, n / 16, -n / 16,
                                     n / 2, -n / 2, n - 1, -(n - 1) };
        check(dec[d], 4, sh, (int)(sizeof sh / sizeof sh[0]));
    }
}

/* Every shift the search can ask for at 3200 points folded by 4. */
static void test_every_shift_within_one_transform(void)
{
    int n = 3200;
    int *sh = malloc((size_t)(2 * n - 1) * sizeof *sh);
    for (int k0 = -(n - 1); k0 <= n - 1; k0++) sh[k0 + n - 1] = k0;
    check(800, 4, sh, 2 * n - 1);
    free(sh);
}

/* Other block counts: the fast path's other sizes and the reference fallback. */
static void test_other_block_counts(void)
{
    static const int tsteps[] = { 1, 2, 3, 5, 8, 9, 16 };
    for (size_t t = 0; t < sizeof tsteps / sizeof tsteps[0]; t++) {
        int dec = 96, n = dec * tsteps[t];
        int sh[] = { 0, 1, -1, 7, -7, dec - 1, -(dec - 1), dec, -dec, dec + 1,
                     n / 2, -n / 2, n - 1, -(n - 1) };
        check(dec, tsteps[t], sh, (int)(sizeof sh / sizeof sh[0]));
    }
}

/* Small and odd block lengths, shifts landing on every wrap position. */
static void test_small_and_odd_lengths(void)
{
    static const int decs[] = { 1, 2, 3, 5, 7, 8, 9, 15, 16, 17, 33 };
    for (size_t d = 0; d < sizeof decs / sizeof decs[0]; d++) {
        for (int tstep = 1; tstep <= 9; tstep += (tstep < 5 ? 1 : 4)) {
            int n = decs[d] * tstep;
            int *sh = malloc((size_t)(2 * n) * sizeof *sh), ns = 0;
            for (int k0 = -(n - 1); k0 <= n - 1; k0++) sh[ns++] = k0;
            check(decs[d], tstep, sh, ns);
            free(sh);
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_the_modes_lengths_and_step);
    RUN_TEST(test_every_shift_within_one_transform);
    RUN_TEST(test_other_block_counts);
    RUN_TEST(test_small_and_odd_lengths);
    return UNITY_END();
}
