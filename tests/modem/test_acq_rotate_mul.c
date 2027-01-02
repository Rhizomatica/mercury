/*
 * ofdm_acq_rotate_mul(): the rotated product spectrum is the one the loop gave
 *
 * The FFT acquisition search forms, for every frequency hypothesis, the
 * product C[k] = A[k] * conj(B[(k - k0) mod nfft]).  It used to take the
 * modulo for every element; it now runs two contiguous stretches so the
 * compiler can vectorise them.  This test keeps the original loop as
 * ref_rotate_mul() and requires every output float to be bit for bit equal,
 * for the transform lengths the modes use and for shifts of either sign, zero,
 * a whole transform and more.  It also checks that nothing is written past the
 * end of C.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "codec2_ofdm.h"

typedef struct { float r, i; } cpx;

void setUp(void) {}
void tearDown(void) {}

/* The loop as it was in est_timing_and_freq_fft(). */
static void ref_rotate_mul(const cpx *A, const cpx *B, cpx *C, int nfft, int k0)
{
    for (int k = 0; k < nfft; k++) {
        int ks = (k - k0) % nfft;
        if (ks < 0) ks += nfft;
        float br = B[ks].r, bi = B[ks].i;
        C[k].r = A[k].r * br + A[k].i * bi;
        C[k].i = A[k].i * br - A[k].r * bi;
    }
}

static uint32_t rng = 777;
static float rnd(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (float)(rng >> 8) / 16777216.0f - 0.5f;
}

#define GUARD 4

/* One transform length, every shift in the list, compared byte for byte. */
static void check(int nfft, const int *shifts, int nshift)
{
    cpx *A = malloc((size_t)nfft * sizeof *A);
    cpx *B = malloc((size_t)nfft * sizeof *B);
    cpx *want = malloc((size_t)(nfft + GUARD) * sizeof *want);
    cpx *got = malloc((size_t)(nfft + GUARD) * sizeof *got);
    TEST_ASSERT_NOT_NULL(A); TEST_ASSERT_NOT_NULL(B);
    TEST_ASSERT_NOT_NULL(want); TEST_ASSERT_NOT_NULL(got);

    for (int i = 0; i < nfft; i++) {
        A[i].r = rnd() * 40.0f; A[i].i = rnd() * 40.0f;
        B[i].r = rnd() * 3.0f;  B[i].i = rnd() * 3.0f;
    }
    for (int s = 0; s < nshift; s++) {
        for (int g = 0; g < GUARD; g++) {           /* canary after the output */
            want[nfft + g].r = got[nfft + g].r = 123.5f;
            want[nfft + g].i = got[nfft + g].i = -77.25f;
        }
        memset(want, 0, (size_t)nfft * sizeof *want);
        memset(got, 0, (size_t)nfft * sizeof *got);
        ref_rotate_mul(A, B, want, nfft, shifts[s]);
        ofdm_acq_rotate_mul(&A[0].r, &B[0].r, &got[0].r, nfft, shifts[s]);
        char msg[64];
        snprintf(msg, sizeof msg, "nfft %d shift %d", nfft, shifts[s]);
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(want, got, (size_t)(nfft + GUARD) * sizeof *want, msg);
    }
    free(A); free(B); free(want); free(got);
}

static void test_the_transform_lengths_the_modes_use(void)
{
    static const int lens[] = { 1600, 3200 };
    for (size_t l = 0; l < sizeof lens / sizeof lens[0]; l++) {
        int n = lens[l], sh[] = { 0, 1, -1, 2, -2, 5, -5, 10, -10, n / 16, -n / 16,
                                  n / 2, -n / 2, n - 1, -(n - 1) };
        check(n, sh, (int)(sizeof sh / sizeof sh[0]));
    }
}

/* Every bin shift the search can ask for at 3200 points, either sign. */
static void test_every_shift_within_one_transform(void)
{
    int n = 3200;
    int *sh = malloc((size_t)(2 * n + 1) * sizeof *sh);
    for (int k0 = -n; k0 <= n; k0++) sh[k0 + n] = k0;
    check(n, sh, 2 * n + 1);
    free(sh);
}

/* Shifts of a whole transform or more, which the modulo handled. */
static void test_shifts_beyond_one_transform(void)
{
    int n = 100, sh[] = { 100, -100, 101, -101, 199, -199, 200, -200, 1234, -1234 };
    check(n, sh, (int)(sizeof sh / sizeof sh[0]));
}

static void test_small_and_odd_lengths(void)
{
    static const int lens[] = { 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 33, 100, 1599, 3201 };
    for (size_t l = 0; l < sizeof lens / sizeof lens[0]; l++) {
        int n = lens[l];
        int sh[] = { 0, 1, -1, 3, -3, n - 1, -(n - 1), n, -n, n + 2, -(n + 2) };
        check(n, sh, (int)(sizeof sh / sizeof sh[0]));
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_the_transform_lengths_the_modes_use);
    RUN_TEST(test_every_shift_within_one_transform);
    RUN_TEST(test_shifts_beyond_one_transform);
    RUN_TEST(test_small_and_odd_lengths);
    return UNITY_END();
}
