/* Deterministic unit tests for the MFSK codec (C port of v1's cl_mfsk).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Verifies: mod->demod is lossless with no noise (Gray + tone-hop consistency)
 * across M=4/8/16/32; the soft LLR sign tracks the sent bit at high SNR; and
 * higher M is more power-efficient (lower BER at a fixed Eb/N0) on AWGN —
 * the reason v1 used 32-MFSK.  Fixed PRNG seed -> deterministic.
 */
#include "unity.h"
#include "mfsk.h"
#include "mfsk_ofdm.h"
#include "mfsk_sync.h"
#include "mfsk_ldpc.h"
#include "mercury_prng.h"

#include <math.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <complex.h>
#include <pthread.h>

#define NC       50
#define NSYM     4000

static mfsk_t m;
static int    bits[NSYM * 5];      /* max bps = nBits(32)=5, 1 stream */
static float  llr[NSYM * 5];
static mfsk_cplx sym[NSYM * NC];

void setUp(void) {}
void tearDown(void) {}

/* deterministic N(0,1) */
/* uint64_t, not unsigned long: this is xorshift64, and on any ILP32 target
 * (i386, armhf) unsigned long is 32 bits.  There the seed was truncated to
 * 3418323524, the shifts ran on 32 bits, and urand() returned about 1e-11
 * instead of spanning [0,1) -- so every "random" bit came out the same and
 * grand() collapsed to a near-constant 7.1.  The AWGN tests below were
 * measuring a constant offset, and two of them failed on Debian i386
 * (issue #299) for that reason rather than from any modem behaviour. */
static uint64_t s_rng = 88172645463325252ULL;
static double urand(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return ((s_rng >> 11) + 1.0) / ((1ULL << 53) + 1.0);
}
static double grand(void)
{
    return sqrt(-2.0 * log(urand())) * cos(2.0 * M_PI * urand());
}

static int run_awgn(int M, double ebn0_db, int fading)
{
    mfsk_init(&m, M, NC, 1);
    int bps = mfsk_bits_per_symbol(&m);
    int nbits = bps * NSYM;
    for (int i = 0; i < nbits; i++) bits[i] = (urand() < 0.5) ? 0 : 1;
    memset(sym, 0, sizeof(mfsk_cplx) * (size_t)NSYM * NC);
    mfsk_mod(&m, bits, nbits, sym);

    double Es = (double)NC, Eb = Es / m.nBits;
    double N0 = Eb / pow(10.0, ebn0_db / 10.0), sd = sqrt(N0 / 2.0);
    for (int s = 0; s < NSYM; s++)
    {
        double h = 1.0;
        if (fading) { double a = grand(), b = grand(); h = sqrt((a*a + b*b) / 2.0); }
        for (int k = 0; k < NC; k++)
        {
            mfsk_cplx *c = &sym[s * NC + k];
            c->re = h * c->re + sd * grand();
            c->im = h * c->im + sd * grand();
        }
    }
    mfsk_demod(&m, sym, nbits, llr);
    int err = 0;
    for (int i = 0; i < nbits; i++)
        if (((llr[i] < 0) ? 1 : 0) != bits[i]) err++;
    return err; /* bit errors out of nbits */
}

void test_roundtrip_lossless(void)
{
    int Ms[] = {4, 8, 16, 32};
    for (int i = 0; i < 4; i++)
    {
        mfsk_init(&m, Ms[i], NC, 1);
        int bps = mfsk_bits_per_symbol(&m);
        int nbits = bps * NSYM;
        for (int b = 0; b < nbits; b++) bits[b] = (int)(urand() < 0.5);
        memset(sym, 0, sizeof(mfsk_cplx) * (size_t)NSYM * NC);
        mfsk_mod(&m, bits, nbits, sym);
        mfsk_demod(&m, sym, nbits, llr);
        for (int b = 0; b < nbits; b++)
            TEST_ASSERT_EQUAL_INT(bits[b], (llr[b] < 0) ? 1 : 0);
    }
}

void test_bits_per_symbol(void)
{
    mfsk_init(&m, 32, NC, 1);  TEST_ASSERT_EQUAL_INT(5, mfsk_bits_per_symbol(&m));
    mfsk_init(&m, 4,  NC, 1);  TEST_ASSERT_EQUAL_INT(2, mfsk_bits_per_symbol(&m));
    mfsk_init(&m, 8,  NC, 2);  TEST_ASSERT_EQUAL_INT(6, mfsk_bits_per_symbol(&m));
}

void test_higher_M_more_robust_awgn(void)
{
    /* At a fixed Eb/N0 on AWGN, 32-MFSK must beat 2-FSK (power efficiency). */
    int err_m2  = run_awgn(2,  6.0, 0);
    int err_m32 = run_awgn(32, 6.0, 0);
    TEST_ASSERT_TRUE(err_m32 < err_m2);
}

void test_ofdm_framing_roundtrip(void)
{
    /* Nc bins -> zero-pad -> IFFT -> +CP -> -CP -> FFT -> depad recovers bins.
     * (fft is 1/N-normalized, ifft unnormalized, so the pair is identity.) */
    ofdm_frame_t o;
    ofdm_frame_init(&o, 64, 50, 0.25, 0);
    double complex bins[64], pad[64], t[64], cp[80], rmv[64], fftd[64], out[64];
    for (int i = 0; i < o.Nc; i++)
        bins[i] = (urand() - 0.5) + (urand() - 0.5) * I;
    ofdm_zero_padder(&o, bins, pad);
    ofdm_ifft(&o, pad, t);
    ofdm_gi_adder(&o, t, cp);
    ofdm_gi_remover(&o, cp, rmv);
    ofdm_fft(&o, rmv, fftd);
    ofdm_zero_depadder(&o, fftd, out);
    for (int i = 0; i < o.Nc; i++)
        TEST_ASSERT_TRUE(cabs(out[i] - bins[i]) < 1e-9);
}

/* A round trip alone would miss opposite sign or scaling errors shared
 * by the transforms. Check both buffer layouts against the DFT. */
void test_ofdm_transform_bins(void)
{
    double complex x[1024], in[1024], out[1024];
    for (int n = 1; n <= 1024; n *= 2)
    {
        ofdm_frame_t o;
        ofdm_frame_init(&o, n, 0, 0, 0);
        for (int inverse = 0; inverse <= 1; inverse++)
        {
            memset(x, 0, sizeof(x));
            /* Impulses at +1 and -3, wrapping on the smallest sizes. */
            x[1 % n] = 1.0;
            x[n - (n >= 4 ? 3 : 1)] += 0.5 * I;
            memcpy(in, x, sizeof(x));
            if (inverse) ofdm_ifft(&o, in, out);
            else         ofdm_fft(&o, in, out);
            TEST_ASSERT_EQUAL_MEMORY(x, in, sizeof(x));
            if (inverse) ofdm_ifft(&o, x, x);
            else         ofdm_fft(&o, x, x);
            for (int k = 0; k < n; k++)
            {
                double a = (inverse ? 2 : -2) * M_PI * k / n;
                double complex want = cexp(I * a) + 0.5 * I * cexp(-3 * I * a);
                if (!inverse) want /= n;
                TEST_ASSERT_TRUE(cabs(x[k] - want) < 1e-12);
                TEST_ASSERT_TRUE(cabs(out[k] - want) < 1e-12);
            }
        }
    }
}

void test_preamble_acquisition(void)
{
    /* Plant the preamble template in a noise buffer at a known offset; the
     * matched-filter search must find it (high SNR) and reject pure noise. */
    mfsk_init(&m, 32, 50, 1);
    ofdm_frame_t o; ofdm_frame_init(&o, 64, 50, 0.25, 0);
    int Nofdm = ofdm_frame_nofdm(&o);
    double complex tmpl[8 * 128]; double sym_e[8];
    int P = mfsk_sync_build_template(&m, &o, tmpl, sym_e);

    int gap = 3 * Nofdm, true_off = gap;
    int L = gap + P * Nofdm + gap;
    double complex rx[64 * 128];
    double n = 0.02;                       /* small noise -> high SNR */
    for (int i = 0; i < L; i++) rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
    for (int i = 0; i < P * Nofdm; i++) rx[true_off + i] += tmpl[i];

    double metric = 0;
    int off = mfsk_sync_search(rx, L, 1, tmpl, sym_e, P, Nofdm, 0, &metric);
    TEST_ASSERT_TRUE(off >= 0);                       /* detected */
    TEST_ASSERT_TRUE(abs(off - true_off) <= Nofdm);   /* at the right place */
    TEST_ASSERT_TRUE(metric > 0.5);

    /* pure noise -> no detection */
    for (int i = 0; i < L; i++) rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
    int off2 = mfsk_sync_search(rx, L, 1, tmpl, sym_e, P, Nofdm, 0, &metric);
    TEST_ASSERT_EQUAL_INT(-1, off2);
}

void test_weak_preamble_acquisition(void)
{
    /* The acceptance threshold -- not the LDPC -- set the MFSK fringe floor.
     * The per-symbol statistic is SNR_sym/(1+SNR_sym), so the original 0.5 gate
     * demanded SNR_sym >= 0 dB and every code rate from 1/2 to 1/16 produced an
     * identical FER curve, because nothing weaker ever reached the decoder.
     * Plant a preamble well under that gate: it must be found, and pure noise at
     * the same level must not be. */
    mfsk_init(&m, 32, 50, 1);
    ofdm_frame_t o; ofdm_frame_init(&o, 64, 50, 0.25, 0);
    int Nofdm = ofdm_frame_nofdm(&o);
    double complex tmpl[8 * 128]; double sym_e[8];
    int P = mfsk_sync_build_template(&m, &o, tmpl, sym_e);

    int gap = 3 * Nofdm, true_off = gap;
    int L = gap + P * Nofdm + gap;
    static double complex rx[64 * 128];

    /* (urand()-0.5) has variance 1/12 per component, so the complex noise
     * variance is n^2/6; pick n for a per-symbol SNR of 0.25 (~ -6 dB), which
     * lands the correlation metric near 0.2. */
    const double target_snr = 0.25;
    double n = sqrt(6.0 * sym_e[0] / (Nofdm * target_snr));

    int found = 0; double weak_metric = 1.0;
    for (int t = 0; t < 10; t++)
    {
        for (int i = 0; i < L; i++)
            rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
        for (int i = 0; i < P * Nofdm; i++) rx[true_off + i] += tmpl[i];
        double metric = 0;
        int off = mfsk_sync_search(rx, L, 1, tmpl, sym_e, P, Nofdm, 0, &metric);
        if (off >= 0 && abs(off - true_off) <= Nofdm)
        {
            found++;
            if (metric < weak_metric) weak_metric = metric;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(found >= 8,
        "weak preamble not acquired -- has the accept threshold been raised?");
    TEST_ASSERT_TRUE_MESSAGE(weak_metric < 0.5,
        "test signal was not actually weak: the old 0.5 gate would have taken it");

    /* Same noise, no signal: the lower threshold must not invent a preamble. */
    int falsehits = 0;
    for (int t = 0; t < 10; t++)
    {
        for (int i = 0; i < L; i++)
            rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
        double metric = 0;
        if (mfsk_sync_search(rx, L, 1, tmpl, sym_e, P, Nofdm, 0, &metric) >= 0)
            falsehits++;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, falsehits, "false preamble detected in noise");
}

/* At stride two fine timing uses the original direct correlation.
 * Include the edges of a search, a rotated preamble, one erasure and
 * the first exact maximum following a very slightly smaller peak. */
void test_fine_timing_preserves_the_first_maximum(void)
{
    enum { N = 320, P = 4, L = 8 * N };
    static double complex rx[L], twice[2 * L], tmpl[P * N];
    double energy[P];
    mfsk_t cfg;
    ofdm_frame_t o;
    mfsk_init(&cfg, 32, NC, 1);
    ofdm_frame_init(&o, 256, NC, 0.25, 0);
    /* A whole erased symbol must be aligned with a coarse look. */
    const int offsets[] = { 0, 4 * N - 17, 2 * N + N / 4, 2 * N + 11 };
    const char *cases[] = { "head", "tail", "erasure", "non-tone", "tie", "near tie" };
    for (int trial = 0; trial < 6; trial++)
    {
        if (trial < 4)
        {
            TEST_ASSERT_EQUAL_INT(P, mfsk_sync_build_template(&cfg, &o, tmpl, energy));
            for (int i = 0; i < P * N; i++) tmpl[i] *= cexp(I * M_PI * 3 * i / 256);
            if (trial == 3) tmpl[N + 17] *= -1;  /* not a single tone */
            for (int i = 0; i < L; i++) rx[i] = 0.002 * cexp(I * 0.013 * i * i);
            memcpy(rx + offsets[trial], tmpl, sizeof tmpl);
            if (trial == 2) memset(rx + offsets[trial] + N, 0, N * sizeof *rx);
        }
        else
        {
            for (int i = 0; i < P; i++) energy[i] = N;
            for (int i = 0; i < P * N; i++) tmpl[i] = 1;
            for (int i = 0; i < L; i++) rx[i] = 1;
            if (trial == 5) rx[0] = 1.01;
        }
        for (int i = 0; i < L; i++) twice[2 * i] = rx[i];
        double ref, metric;
        int direct = mfsk_sync_search(twice, 2 * L, 2, tmpl, energy, P, N, 0, &ref);
        int got = mfsk_sync_search(rx, L, 1, tmpl, energy, P, N, 0, &metric);
        TEST_ASSERT_TRUE_MESSAGE(direct >= 0, cases[trial]);
        TEST_ASSERT_EQUAL_INT(direct, 2 * got);
        TEST_ASSERT_TRUE(fabs(metric - ref) < 1e-12);
        if (trial >= 4) TEST_ASSERT_EQUAL_INT(trial - 4, got);
    }
    mfsk_deinit(&cfg);
}

/* Two inputs the sliding score gets wrong, which must be scored directly:
 * a template with two tones per symbol, and a window left quiet by lost
 * packets (RTP and HL2 fill them with zeros).  The zeros cover the second
 * symbol and more, off the symbol boundary: what is left after subtracting
 * the loud samples is rounding error, at a look other than the best one. */
void test_fine_timing_scores_two_streams_and_dropouts_directly(void)
{
    enum { N = 320, P = 4, L = 8 * N, START = 2 * N + 11 };
    static double complex rx[L], twice[2 * L], tmpl[P * N];
    double energy[P];
    const char *cases[] = { "two streams", "dropout" };
    for (int trial = 0; trial < 2; trial++)
    {
        mfsk_t cfg;
        ofdm_frame_t o;
        if (trial == 0) mfsk_init(&cfg, 16, NC, 2);
        else            mfsk_init(&cfg, 32, NC, 1);
        ofdm_frame_init(&o, 256, NC, 0.25, 0);
        TEST_ASSERT_EQUAL_INT(P, mfsk_sync_build_template(&cfg, &o, tmpl, energy));
        for (int i = 0; i < L; i++) rx[i] = 0.002 * cexp(I * 0.013 * i * i);
        for (int i = 0; i < P * N; i++) rx[START + i] += tmpl[i];
        if (trial == 1) memset(rx + START + N - 60, 0, (N + 20) * sizeof *rx);
        for (int i = 0; i < L; i++) twice[2 * i] = rx[i];
        double ref, metric;
        int direct = mfsk_sync_search(twice, 2 * L, 2, tmpl, energy, P, N, 0, &ref);
        int got = mfsk_sync_search(rx, L, 1, tmpl, energy, P, N, 0, &metric);
        TEST_ASSERT_TRUE_MESSAGE(direct >= 0, cases[trial]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(direct, 2 * got, cases[trial]);
        TEST_ASSERT_TRUE_MESSAGE(fabs(metric - ref) < 1e-12, cases[trial]);
        mfsk_deinit(&cfg);
    }
}

/* Every other sample of twice is the same input. interp=2 takes the
 * direct path, without either timing screen. A leading erased symbol
 * changes the divisor; a zero suffix must not reuse a previous dot. */
void test_coarse_looks_match_direct_search(void)
{
    enum { P = 4, MAX = 640, L = 10 * MAX };
    static double complex rx[L], twice[2 * L], tmpl[P * MAX];
    double energy[P];
    for (int n = 160; n <= MAX; n *= 2)
    {
        int start = n * 4 + 3 * n / 4;
        for (int t = 0; t < 7; t++)
        {
            for (int k = 0; k < P; k++)
            {
                energy[k] = n;
                for (int i = 0; i < n; i++)
                    tmpl[k*n+i] = cexp(I * M_PI * (7 + 4*k) * i / n);
            }
            if (t == 6) tmpl[n-1] *= -1;  /* not four rotated quarters */
            for (int i = 0; i < 10*n; i++)
                rx[i] = 0.003 * cexp(I * 0.037 * i * i);
            memcpy(rx + start, tmpl, P * n * sizeof(*rx));
            if (t == 0) memset(rx + n, 0, 9 * n * sizeof(*rx));
            if (t == 1) memset(rx + start, 0, n * sizeof(*rx));
            if (t == 2) for (int i = 0; i < 10*n; i++) rx[i] *= 1e-16;
            if (t == 3 || t == 4)
            {
                /* A known first-symbol score just either side of the
                 * default 0.08/3 gate: the alternating sign is orthogonal. */
                double f = 0.08/3 + (t == 3 ? -1e-8 : 1e-8);
                for (int i = 0; i < n; i++)
                    rx[start+i] *= sqrt(f) + (i % 2 ? -1 : 1) * sqrt(1-f);
            }
            for (int i = 0; i < 10*n; i++) twice[2*i] = rx[i];
            double ref, metric;
            int direct = mfsk_sync_search(twice, 20*n, 2, tmpl, energy, P, n, 1, &ref);
            int got = mfsk_sync_search(rx, 10*n, 1, tmpl, energy, P, n, 1, &metric);
            if (!t) TEST_ASSERT_EQUAL_INT(-1, direct);
            if (t == 1 || t >= 5) TEST_ASSERT_TRUE(direct >= 0);
            TEST_ASSERT_EQUAL_INT(direct, got < 0 ? -1 : 2*got);
            TEST_ASSERT_TRUE(fabs(metric - ref) < 1e-12);
        }
    }
}

void test_ldpc_encode_decode(void)
{
    /* For every rate in the ladder: encoder produces valid codewords (H*c=0)
     * and noiseless LLRs decode back to the info bits (converged). */
    const mfsk_ldpc_code_t *codes[] = {
        &mfsk_ldpc_1_16, &mfsk_ldpc_2_16, &mfsk_ldpc_3_16,
        &mfsk_ldpc_5_16, &mfsk_ldpc_8_16,
        &mfsk_ldpc_10_16   /* generated: utils/mfsk_ldpc_gen.py */
    };
    static int info[MFSK_LDPC_MAXK], coded[MFSK_LDPC_MAXN], out[MFSK_LDPC_MAXK];
    static float llr[MFSK_LDPC_MAXN];

    for (int ci = 0; ci < (int)(sizeof(codes) / sizeof(codes[0])); ci++)
    {
        const mfsk_ldpc_code_t *c = codes[ci];
        for (int i = 0; i < c->K; i++) info[i] = (int)(urand() < 0.5);
        mfsk_ldpc_encode(c, info, coded);

        for (int ch = 0; ch < c->P; ch++)
        {
            int par = 0;
            for (int j = 0; j < c->cwidth; j++)
            {
                int v = c->C[ch * c->cwidth + j];
                if (v >= 0) par ^= coded[v];
            }
            TEST_ASSERT_EQUAL_INT(0, par);            /* H*c = 0 */
        }

        for (int i = 0; i < c->N; i++) llr[i] = coded[i] ? -10.0f : 10.0f;
        int conv = mfsk_ldpc_decode(c, llr, out, 50);
        TEST_ASSERT_TRUE(conv);
        for (int i = 0; i < c->K; i++)
            TEST_ASSERT_EQUAL_INT(info[i], out[i]);
    }
}

void test_ldpc_graph_reuse_and_rounding(void)
{
    /* Bit 0 sees -.75 * 2^-60 then -.75. Summing in check order
     * cancels exactly in double but leaves a negative sum on x87. */
    static const int rows[] = {0, 1, -1, 0, -1, 2};
    static const int reversed[] = {0, 2, -1, 0, 1, -1};
    static const int bad[] = {0, 2, -1, 0, 3, -1};
    const mfsk_ldpc_code_t a = {3, 1, 2, 3, rows, NULL, "forward"};
    const mfsk_ldpc_code_t b = {3, 1, 2, 3, reversed, NULL, "reverse"};
    const mfsk_ldpc_code_t invalid = {3, 1, 2, 3, bad, NULL, "out-of-range"};
    const float llr[] = {0.75f, -0x1p-60f, -1.0f};
    /* Start in the accumulator type. Folding the first two terms as
     * double before the assignment loses the small term on i386. */
    double_t sum = llr[0];
    sum += 0.75 * llr[1];
    sum += 0.75 * llr[2];
    mfsk_ldpc_ws_t *ws = mfsk_ldpc_ws_new();
    TEST_ASSERT_NOT_NULL(ws);
    int out = -1;
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &a, llr, &out, 1));
    TEST_ASSERT_EQUAL_INT(sum < 0, out);
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &b, llr, &out, 1));
    TEST_ASSERT_EQUAL_INT(1, out);
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &a, llr, &out, 1));
    TEST_ASSERT_EQUAL_INT(sum < 0, out);

    /* A rejected rebuild must not leave the previous code cached
     * against partially overwritten edge indices. */
    out = -1;
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &invalid, llr, &out, 1));
    TEST_ASSERT_EQUAL_INT(-1, out);
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &a, llr, &out, 0));
    TEST_ASSERT_EQUAL_INT(-1, out);
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &a, llr, &out, 1));
    TEST_ASSERT_EQUAL_INT(sum < 0, out);
    mfsk_ldpc_ws_free(ws);
}

void test_ldpc_candidate_checks_the_last_iteration_only(void)
{
    /* A short chain 0--10--11 with bit 1 held positive, and eight
     * independent pairs. With all LLRs +1 except bit 0, the first
     * iteration leaves bit 0 wrong. On the second, bit 11 helps it. */
    static const int rows[] = {
        0, 10, -1, 10, 11, 1, 2, 12, -1, 3, 13, -1, 4, 14, -1,
        5, 15, -1, 6, 16, -1, 7, 17, -1, 8, 18, -1, 9, 19, -1
    };
    const mfsk_ldpc_code_t c = {20, 10, 10, 3, rows, NULL, "test"};
    mfsk_ldpc_ws_t *ws = mfsk_ldpc_ws_new();
    TEST_ASSERT_NOT_NULL(ws);
    float llr[20];
    int out[10];
    for (int i = 0; i < 20; i++) llr[i] = 1.0f;
    llr[0] = -1.0f;
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &c, llr, out, 1));
    TEST_ASSERT_TRUE(mfsk_ldpc_candidate_ws(ws, &c, llr, out, 1)); /* 9/10 */
    TEST_ASSERT_EQUAL_INT(1, out[0]);
    TEST_ASSERT_TRUE(mfsk_ldpc_candidate_ws(ws, &c, llr, out, 2));
    TEST_ASSERT_EQUAL_INT(0, out[0]);
    TEST_ASSERT_TRUE(mfsk_ldpc_decode_ws(ws, &c, llr, out, 2));

    llr[12] = -1.0f;  /* another failed check, with correct info bit 2 */
    TEST_ASSERT_FALSE(mfsk_ldpc_candidate_ws(ws, &c, llr, out, 1)); /* 8/10 */
    TEST_ASSERT_TRUE(mfsk_ldpc_candidate_ws(ws, &c, llr, out, 2));  /* 9/10 */
    for (int i = 0; i < 10; i++) TEST_ASSERT_EQUAL_INT(0, out[i]);
    TEST_ASSERT_FALSE(mfsk_ldpc_decode_ws(ws, &c, llr, out, 2));
    mfsk_ldpc_ws_free(ws);
}

/* Two decoders at once, as the modem runs them (the call listener beside the
 * payload decoder, a monitor beside either): each with its own workspace,
 * every valid codeword decodes.  With the workspace shared, 792 of 800
 * such decodes failed.
 *
 * The noise comes from mercury_prng, not rand_r(): rand_r() is a different
 * generator in glibc and in Apple's libc, so the same seed gave each platform
 * different codewords, and on macOS and iOS one of the 150 needed more than 50
 * iterations (149 of 150, every run) -- a test that held only for glibc's
 * noise.  One generator for every platform gives every platform the same
 * codewords. */
typedef struct { mercury_prng_t rng; int ok, wrong; mfsk_ldpc_ws_t *ws; } ldpc_job_t;

static void *ldpc_job(void *arg)
{
    ldpc_job_t *j = arg;
    const mfsk_ldpc_code_t *c = &mfsk_ldpc_8_16;
    int info[MFSK_LDPC_MAXK], coded[MFSK_LDPC_MAXN], out[MFSK_LDPC_MAXK];
    float llr[MFSK_LDPC_MAXN];
    for (int t = 0; t < 150; t++)
    {
        for (int i = 0; i < c->K; i++) info[i] = (int)(mercury_prng_u31(&j->rng) & 1);
        mfsk_ldpc_encode(c, info, coded);
        /* noisy enough to take several iterations, clean enough to decode */
        for (int i = 0; i < c->N; i++)
        {
            double x = (coded[i] ? -1.0 : 1.0) + 0.75 * mercury_prng_gaussian(&j->rng);
            llr[i] = (float)(2.0 * x / (0.75 * 0.75));
        }
        int conv = j->ws ? mfsk_ldpc_decode_ws(j->ws, c, llr, out, 50)
                         : mfsk_ldpc_decode(c, llr, out, 50);
        if (!conv) continue;
        j->ok++;
        if (memcmp(out, info, (size_t)c->K * sizeof(int))) j->wrong++;
    }
    return NULL;
}

void test_ldpc_concurrent_decoders(void)
{
    for (int own = 0; own < 2; own++)   /* per-thread default, then owned workspaces */
    {
        ldpc_job_t a = { .ws = NULL }, b = { .ws = NULL };
        mercury_prng_seed(&a.rng, 1);
        mercury_prng_seed(&b.rng, 2);
        if (own) { a.ws = mfsk_ldpc_ws_new(); b.ws = mfsk_ldpc_ws_new(); }
        pthread_t ta, tb;
        pthread_create(&ta, NULL, ldpc_job, &a);
        pthread_create(&tb, NULL, ldpc_job, &b);
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        TEST_ASSERT_EQUAL_INT(150, a.ok);
        TEST_ASSERT_EQUAL_INT(150, b.ok);
        TEST_ASSERT_EQUAL_INT(0, a.wrong + b.wrong);
        mfsk_ldpc_ws_free(a.ws);
        mfsk_ldpc_ws_free(b.ws);
    }
}

void test_interleaver(void)
{
    /* The interleaver has to be a true permutation (nothing lost, nothing
     * duplicated), identical on both ends without anything being sent, and it
     * has to actually SPREAD: consecutive transmitted slots must land far apart
     * in the codeword, or a fade that wipes a run of symbols still takes out a
     * contiguous block of coded bits and the LDPC cannot recover it. */
    enum { N = 1600 };
    static int perm[N], seen[N], perm2[N];

    mfsk_interleave_init(perm, N);

    for (int i = 0; i < N; i++) seen[i] = 0;
    for (int t = 0; t < N; t++)
    {
        TEST_ASSERT_TRUE(perm[t] >= 0 && perm[t] < N);
        seen[perm[t]]++;
    }
    for (int i = 0; i < N; i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, seen[i], "interleaver is not a permutation");

    /* Deterministic: the far end derives the same table from the same code. */
    mfsk_interleave_init(perm2, N);
    for (int i = 0; i < N; i++) TEST_ASSERT_EQUAL_INT(perm[i], perm2[i]);

    /* Spread: mean jump between neighbouring slots should be a large fraction
     * of the block.  For a random permutation the expectation is N/3; identity
     * would give 1. */
    double jump = 0.0;
    for (int t = 1; t < N; t++) jump += abs(perm[t] - perm[t-1]);
    jump /= (N - 1);
    TEST_ASSERT_TRUE_MESSAGE(jump > N / 8, "interleaver does not spread the codeword");

    /* No short run of slots may map to a run of consecutive codeword bits. */
    int adjacent = 0;
    for (int t = 1; t < N; t++) if (abs(perm[t] - perm[t-1]) == 1) adjacent++;
    TEST_ASSERT_TRUE_MESSAGE(adjacent < N / 100, "too many adjacent pairs survive");
}

void test_postamble(void)
{
    /* Postamble tones are distinct from the preamble, and its own template
     * acquires (dual-ended acquisition support). */
    mfsk_init(&m, 32, 50, 1);
    int differ = 0;
    for (int i = 0; i < m.preamble_nSymb; i++)
        if (m.postamble_tones[i] != m.preamble_tones[i]) differ = 1;
    TEST_ASSERT_TRUE(differ);

    ofdm_frame_t o; ofdm_frame_init(&o, 64, 50, 0.25, 0);
    int Nofdm = ofdm_frame_nofdm(&o);
    double complex tmpl[8 * 128]; double se[8];
    int P = mfsk_sync_build_postamble_template(&m, &o, tmpl, se);
    int gap = 3 * Nofdm, true_off = gap, L = gap + P * Nofdm + gap;
    double complex rx[64 * 128];
    for (int i = 0; i < L; i++) rx[i] = 0.02 * (urand() - 0.5) + 0.02 * (urand() - 0.5) * I;
    for (int i = 0; i < P * Nofdm; i++) rx[true_off + i] += tmpl[i];
    double metric = 0;
    int off = mfsk_sync_search(rx, L, 1, tmpl, se, P, Nofdm, 0, &metric);
    TEST_ASSERT_TRUE(off >= 0);
    TEST_ASSERT_TRUE(abs(off - true_off) <= Nofdm);
}

void test_pattern_detect(void)
{
    /* Plant an ACK tone pattern in a noise buffer; detector must (a) match ~all
     * symbols at the right offset, (b) score pure noise below threshold, and
     * (c) not confuse the BREAK pattern for ACK (order-aware discrimination). */
    mfsk_init(&m, 32, 50, 1);
    ofdm_frame_t o; ofdm_frame_init(&o, 64, 50, 0.25, 0);
    int Nofdm = ofdm_frame_nofdm(&o);
    int ns = m.ack_pattern_nsymb;                 /* 16 for M=32 */

    /* build the ACK burst time-domain (freq bins -> OFDM symbols) */
    static mfsk_cplx abins[48 * 50];
    mfsk_generate_ack_pattern(&m, abins);
    int gap = 3 * Nofdm, true_off = gap, L = gap + ns * Nofdm + gap;
    static double complex rx[64 * 128 * 20];
    double n = 0.02;
    for (int i = 0; i < L; i++) rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
    for (int s = 0; s < ns; s++)
    {
        double complex bins[64], pad[64], t[64], cp[80];
        for (int k = 0; k < o.Nc; k++)
            bins[k] = abins[s * m.Nc + k].re + abins[s * m.Nc + k].im * I;
        ofdm_zero_padder(&o, bins, pad);
        ofdm_ifft(&o, pad, t);
        ofdm_gi_adder(&o, t, cp);
        for (int j = 0; j < Nofdm; j++) rx[true_off + s * Nofdm + j] += cp[j];
    }

    int pos = -2;
    int matched = mfsk_detect_pattern(&m, &o, rx, L, m.ack_tones,
                                      m.ack_pattern_len, ns, &pos);
    TEST_ASSERT_TRUE(matched >= m.ack_match_threshold);   /* detected */
    TEST_ASSERT_TRUE(abs(pos - true_off) <= Nofdm);       /* at the ACK */

    /* pure noise -> below threshold */
    for (int i = 0; i < L; i++) rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
    int m2 = mfsk_detect_pattern(&m, &o, rx, L, m.ack_tones,
                                 m.ack_pattern_len, ns, &pos);
    TEST_ASSERT_TRUE(m2 < m.ack_match_threshold);

    /* a BREAK burst must NOT be mistaken for ACK (different tone sequence) */
    static mfsk_cplx bbins[48 * 50];
    mfsk_generate_break_pattern(&m, bbins);
    for (int i = 0; i < L; i++) rx[i] = n * (urand() - 0.5) + n * (urand() - 0.5) * I;
    for (int s = 0; s < ns; s++)
    {
        double complex bins[64], pad[64], t[64], cp[80];
        for (int k = 0; k < o.Nc; k++)
            bins[k] = bbins[s * m.Nc + k].re + bbins[s * m.Nc + k].im * I;
        ofdm_zero_padder(&o, bins, pad);
        ofdm_ifft(&o, pad, t);
        ofdm_gi_adder(&o, t, cp);
        for (int j = 0; j < Nofdm; j++) rx[true_off + s * Nofdm + j] += cp[j];
    }
    int m3 = mfsk_detect_pattern(&m, &o, rx, L, m.ack_tones,
                                 m.ack_pattern_len, ns, &pos);
    TEST_ASSERT_TRUE(m3 < m.ack_match_threshold);         /* not an ACK */
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_roundtrip_lossless);
    RUN_TEST(test_bits_per_symbol);
    RUN_TEST(test_higher_M_more_robust_awgn);
    RUN_TEST(test_ofdm_framing_roundtrip);
    RUN_TEST(test_ofdm_transform_bins);
    RUN_TEST(test_preamble_acquisition);
    RUN_TEST(test_weak_preamble_acquisition);
    RUN_TEST(test_fine_timing_preserves_the_first_maximum);
    RUN_TEST(test_fine_timing_scores_two_streams_and_dropouts_directly);
    RUN_TEST(test_coarse_looks_match_direct_search);
    RUN_TEST(test_ldpc_encode_decode);
    RUN_TEST(test_ldpc_graph_reuse_and_rounding);
    RUN_TEST(test_ldpc_candidate_checks_the_last_iteration_only);
    RUN_TEST(test_ldpc_concurrent_decoders);
    RUN_TEST(test_interleaver);
    RUN_TEST(test_postamble);
    RUN_TEST(test_pattern_detect);
    return UNITY_END();
}
