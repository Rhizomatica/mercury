/*
 * quisk_ccfFilter: the faster path gives the same samples as the loop it replaced
 *
 * The complex FIR the OFDM receiver and transmitter filters run through was
 * once a ring buffer walked one sample at a time.  It now computes eight
 * outputs together over a flat copy of the history, each output adding its
 * taps in the same order.  This test keeps the old loop as ref_ccf() and holds
 * the new one to it: every output sample, and the ring buffer's contents and
 * write position after each call, so the two can be mixed on one filter.
 *
 * Bit-for-bit on a build that does not fuse multiply-adds (x86-64 as the
 * project builds it).  Where the compiler may fuse them (aarch64, or -mfma), or
 * keeps extra precision (i386, on the x87 FPU), the two functions can round
 * differently in the last place, and the test
 * allows an absolute error of 1e-4 on samples of order one instead.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "filter.h"

#if defined(__FMA__) || defined(__aarch64__) || defined(__ARM_FEATURE_FMA) || \
    (defined(__FLT_EVAL_METHOD__) && __FLT_EVAL_METHOD__ != 0)   /* x87: i386 keeps extra precision */
#define EXACT 0
#else
#define EXACT 1
#endif

void setUp(void) {}
void tearDown(void) {}

/* The filter as it was before: a ring buffer, one sample at a time. */
static void ref_ccf(complex float *in, complex float *out, int count, struct quisk_cfFilter *f)
{
    for (int i = 0; i < count; i++) {
        *f->ptcSamp = in[i];
        complex float accum = 0, *ps = f->ptcSamp, *pc = f->cpxCoefs;
        for (int k = 0; k < f->nTaps; k++, pc++) {
            accum += *ps * *pc;
            if (--ps < f->cSamples) ps = f->cSamples + f->nTaps - 1;
        }
        out[i] = accum;
        if (++f->ptcSamp >= f->cSamples + f->nTaps) f->ptcSamp = f->cSamples;
    }
}

static uint32_t rng = 12345;
static float rnd(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (float)(rng >> 8) / 16777216.0f - 0.5f;
}

/* A filter of nTaps taps from the first of prototype, tuned off centre as
 * ofdm_create() tunes its receive filter. */
static void make_filter(struct quisk_cfFilter *f, const float *proto, int nTaps, float centre)
{
    memset(f, 0, sizeof *f);
    f->dCoefs = (float *)proto;
    f->cpxCoefs = calloc((size_t)nTaps, sizeof(complex float));
    f->cSamples = calloc((size_t)nTaps, sizeof(complex float));
    TEST_ASSERT_NOT_NULL(f->cpxCoefs);
    TEST_ASSERT_NOT_NULL(f->cSamples);
    f->ptcSamp = f->cSamples;
    f->nTaps = nTaps;
    float d = (nTaps - 1.0f) / 2.0f, tune = 2.0f * (float)M_PI * centre;
    for (int i = 0; i < nTaps; i++) {
        float t = tune * ((float)i - d);
        f->cpxCoefs[i] = (cosf(t) + sinf(t) * I) * proto[i % 100];
    }
}

static void free_filter(struct quisk_cfFilter *f)
{
    free(f->cpxCoefs);
    free(f->cSamples);
}

static void same_sample(complex float a, complex float b, const char *what, int at)
{
    char msg[96];
    snprintf(msg, sizeof msg, "%s, sample %d", what, at);
#if EXACT
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(&a, &b, sizeof a, msg);
#else
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(1e-4f, crealf(a), crealf(b), msg);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(1e-4f, cimagf(a), cimagf(b), msg);
#endif
}

static void same_state(const struct quisk_cfFilter *a, const struct quisk_cfFilter *b, const char *what)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)(a->ptcSamp - a->cSamples), (int)(b->ptcSamp - b->cSamples), what);
    for (int i = 0; i < a->nTaps; i++) same_sample(a->cSamples[i], b->cSamples[i], what, i);
}

/* Run the same chunks through the reference and the new filter, comparing
 * every output and the state after every call. */
static void run(int nTaps, const int *chunks, int nchunks, int in_place, const char *what)
{
    float p[100];
    for (int i = 0; i < 100; i++) p[i] = 0.02f + 0.08f * (rnd() + 0.5f);
    struct quisk_cfFilter a, b;
    make_filter(&a, p, nTaps, 0.11f);
    make_filter(&b, p, nTaps, 0.11f);

    int maxc = 0;
    for (int i = 0; i < nchunks; i++) if (chunks[i] > maxc) maxc = chunks[i];
    complex float *in = malloc((size_t)(maxc + 1) * sizeof *in);
    complex float *ra = malloc((size_t)(maxc + 1) * sizeof *ra);
    complex float *rb = malloc((size_t)(maxc + 1) * sizeof *rb);

    for (int c = 0; c < nchunks; c++) {
        int n = chunks[c];
        for (int i = 0; i < n; i++) in[i] = rnd() * 2.0f + rnd() * 2.0f * I;
        if (in_place) {
            memcpy(ra, in, (size_t)n * sizeof *in);
            memcpy(rb, in, (size_t)n * sizeof *in);
            ref_ccf(ra, ra, n, &a);
            quisk_ccfFilter(rb, rb, n, &b);
        } else {
            ref_ccf(in, ra, n, &a);
            quisk_ccfFilter(in, rb, n, &b);
        }
        for (int i = 0; i < n; i++) same_sample(ra[i], rb[i], what, i);
        same_state(&a, &b, what);
    }
    free(in); free(ra); free(rb);
    free_filter(&a); free_filter(&b);
}

/* The receive filter's size and the chunk the demodulator hands it. */
static void test_the_ofdm_receive_filter_size(void)
{
    const int chunks[] = { 960, 960, 960, 1920, 960, 959, 961, 960 };
    run(100, chunks, 8, 0, "100 taps, demod chunks");
}

/* Chunks that are not a multiple of the eight outputs computed together, one
 * sample, none, and the chunk boundary the implementation works in (512). */
static void test_odd_chunk_sizes(void)
{
    const int chunks[] = { 1, 0, 7, 8, 9, 15, 16, 17, 99, 100, 101, 511, 512, 513, 1023, 1024, 1025, 3, 2000 };
    run(100, chunks, (int)(sizeof chunks / sizeof chunks[0]), 0, "odd chunks");
}

/* Fewer samples than taps in a call, so the history is mostly the ring. */
static void test_calls_shorter_than_the_filter(void)
{
    int chunks[64];
    for (int i = 0; i < 64; i++) chunks[i] = 1 + (i * 7) % 40;
    run(100, chunks, 64, 0, "short calls");
}

static void test_in_place(void)
{
    const int chunks[] = { 960, 33, 960, 1, 513 };
    run(100, chunks, 5, 1, "in place");
}

/* Filter lengths around the limit of the fast path: one tap, a few, the
 * limit itself, and the lengths above it that run the old loop. */
static void test_filter_lengths(void)
{
    static const int taps[] = { 1, 2, 3, 7, 8, 9, 100, 255, 256, 257, 300 };
    const int chunks[] = { 700, 1, 64, 1000 };
    for (size_t t = 0; t < sizeof taps / sizeof taps[0]; t++) {
        char what[32];
        snprintf(what, sizeof what, "%d taps", taps[t]);
        run(taps[t], chunks, 4, 0, what);
    }
}

/* A long stream of small calls, so the ring wraps many times. */
static void test_the_ring_wraps(void)
{
    int chunks[400];
    for (int i = 0; i < 400; i++) chunks[i] = 5 + (i * 13) % 61;
    run(100, chunks, 400, 0, "wrapping");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_the_ofdm_receive_filter_size);
    RUN_TEST(test_odd_chunk_sizes);
    RUN_TEST(test_calls_shorter_than_the_filter);
    RUN_TEST(test_in_place);
    RUN_TEST(test_filter_lengths);
    RUN_TEST(test_the_ring_wraps);
    return UNITY_END();
}
