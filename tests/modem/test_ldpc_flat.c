/* test_ldpc_flat -- the flat-array LDPC decoder, and each of its SIMD
 * kernels this CPU can run (scalar, sse2, avx2, avx512, neon), gives the
 * stock decoder's results bit for bit (docs/LDPC-FAST-FINDINGS.md).
 *
 * For every code the OFDM modes use: decodes of pure noise (never converges),
 * of a random codeword over BPSK AWGN near the cliff (Eb/N0 1.5 dB) and clean
 * (5 dB), each with early_stop off and on, through the stock reference
 * (ldpc_stock_ref.c) and ldpc_flat_decode() on copies of the same input.  out_char, the
 * iteration count and *parityCheckCount must match with memcmp; the
 * posterior, which the stock decoder does not give, must be the same from
 * every kernel as from the scalar loop.  One ldpc_flat is reused for all
 * decodes of a code, which also checks that its workspace is reset on every
 * call.  Also decodes of absurd
 * input (LLRs of 1e3..1e6, zeros, +-inf, NaN), where the arithmetic leaves
 * phi0()'s table, and the exhaustive check of every kernel's phi0 against
 * phi0() (every x = (int32)(xf * 65536) from -100000 to 800000, the floats
 * either side of each, and random bit patterns).
 *
 * And for every code of the table (ldpc_codes[]), the same comparison at that
 * code's own cliff, found by the test: see test_identical_at_each_codes_cliff.
 * Each kernel is forced by a call (ldpc_flat_new_variant); the decoder reads
 * no environment variable and keeps no process-wide state.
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
#include "fp_exact.h"
#include "ldpc_codes.h"
#include "ldpc_flat.h"
#include "ldpc_simd.h"
#include "ldpc_stock_ref.h"
#include "mpdecode_core.h"
#include "phi0.h"

void setUp(void) {}
void tearDown(void) {}

static uint64_t rng_s = 0x9E3779B97F4A7C15ULL;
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

static const char *CODES[] = { "H_128_256_5", "H_256_512_4", "H_256_768_22", "H_1024_2048_4f",
                               "H_IRA_3072_1536", "H_4096_8192_3d", "H_16200_9720" };

#define MAXV 8
static const char *g_name[MAXV];
static struct ldpc_flat *g_fl[MAXV];
static int g_nv;

static int bits_equal(const void *a, const void *b, size_t n) { return memcmp(a, b, n) == 0; }

/* Stock once, then every kernel on its own copy of the input. */
static int g_ref_it, g_ref_pc; /* what the stock decoder did in the last compare() */

static void compare(struct LDPC *ldpc, float *llr, int use_post, const char *what, const char *code, int es)
{
    int n = ldpc->CodeLength;
    uint8_t *o1 = malloc((size_t)n), *o2 = malloc((size_t)n);
    float *p1 = malloc(sizeof(float) * (size_t)n), *p2 = malloc(sizeof(float) * (size_t)n);
    float *in1 = malloc(sizeof(float) * (size_t)n), *in2 = malloc(sizeof(float) * (size_t)n);
    memcpy(in1, llr, sizeof(float) * (size_t)n);
    memset(o1, 0xA5, (size_t)n);
    memset(p1, 0xA5, sizeof(float) * (size_t)n);
    int pc1 = -12345;
    ldpc->early_stop = es;
    int it1 = stock_run_ldpc_decoder(ldpc, o1, in1, &pc1);
    if (use_post) {   /* the reference posterior: the scalar loop's (kernel 0) */
        int pcs = 0;
        memcpy(in2, llr, sizeof(float) * (size_t)n);
        ldpc_flat_decode(g_fl[0], ldpc, o2, in2, &pcs, p1);
    }
    g_ref_it = it1;
    g_ref_pc = pc1;
    char msg[200];
    for (int v = 0; v < g_nv; v++) {
        memcpy(in2, llr, sizeof(float) * (size_t)n);
        memset(o2, 0xA5, (size_t)n);
        memset(p2, 0xA5, sizeof(float) * (size_t)n);
        int pc2 = -12345;
        int it2 = ldpc_flat_decode(g_fl[v], ldpc, o2, in2, &pc2, use_post ? p2 : NULL);
        if (!FP_EXACT) {   /* x87: fp_exact.h */
            snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: input modified", code, g_name[v], what, es);
            TEST_ASSERT_TRUE_MESSAGE(bits_equal(in1, in2, sizeof(float) * (size_t)n), msg);
            if (pc1 != ldpc->NumberParityBits) continue;
            snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d (x87): iterations %d vs %d", code, g_name[v], what, es, it1, it2);
            TEST_ASSERT_TRUE_MESSAGE(abs(it1 - it2) <= FP_X87_ITER_SLACK, msg);   /* fp_exact.h */
            TEST_ASSERT_EQUAL_INT_MESSAGE(pc1, pc2, msg);
            TEST_ASSERT_TRUE_MESSAGE(bits_equal(o1, o2, (size_t)n), msg);
            continue;
        }
        snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: iterations %d vs %d", code, g_name[v], what, es, it1, it2);
        TEST_ASSERT_EQUAL_INT_MESSAGE(it1, it2, msg);
        snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: parityCheckCount %d vs %d", code, g_name[v], what, es, pc1, pc2);
        TEST_ASSERT_EQUAL_INT_MESSAGE(pc1, pc2, msg);
        snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: out_char differs", code, g_name[v], what, es);
        TEST_ASSERT_TRUE_MESSAGE(bits_equal(o1, o2, (size_t)n), msg);
        snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: posterior differs", code, g_name[v], what, es);
        TEST_ASSERT_TRUE_MESSAGE(bits_equal(p1, p2, sizeof(float) * (size_t)n), msg);
        snprintf(msg, sizeof(msg), "%s %s %s early_stop=%d: input modified", code, g_name[v], what, es);
        TEST_ASSERT_TRUE_MESSAGE(bits_equal(in1, in2, sizeof(float) * (size_t)n), msg);
    }
    free(o1); free(o2); free(p1); free(p2); free(in1); free(in2);
}

static void open_variants(struct LDPC *ldpc)
{
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    TEST_ASSERT_TRUE(nn >= 1);
    TEST_ASSERT_EQUAL_STRING("scalar", names[0]);
    g_nv = 0;
    for (int i = 0; i < nn; i++) {
        struct ldpc_flat *f = ldpc_flat_new_variant(ldpc, names[i]);
        TEST_ASSERT_NOT_NULL_MESSAGE(f, names[i]);
        TEST_ASSERT_EQUAL_STRING(names[i], ldpc_flat_variant(f));
        g_name[g_nv] = names[i];
        g_fl[g_nv++] = f;
    }
}

static void close_variants(void)
{
    for (int v = 0; v < g_nv; v++) ldpc_flat_free(g_fl[v]);
    g_nv = 0;
}

static void test_identical_to_stock(void)
{
    for (unsigned c = 0; c < sizeof(CODES) / sizeof(CODES[0]); c++) {
        struct LDPC ldpc;
        ldpc_codes_setup(&ldpc, (char *)CODES[c]);
        int n = ldpc.CodeLength, m = ldpc.NumberParityBits, k = n - m;
#if defined(__SANITIZE_THREAD__)
        int trials = n > 8000 ? 1 : 2;
#else
        int trials = n > 8000 ? 3 : 8;
#endif
        open_variants(&ldpc);
        float *llr = malloc(sizeof(float) * (size_t)n);
        unsigned char *ib = malloc((size_t)k), *pb = malloc((size_t)m);
        double rate = (double)k / n;
        for (int t = 0; t < trials; t++) {
            for (int es = 0; es <= 1; es++) {
                for (int i = 0; i < n; i++) llr[i] = (float)(2.0 * gauss());
                compare(&ldpc, llr, t & 1 ? 0 : 1, "noise", CODES[c], es);
                for (int cs = 0; cs < 2; cs++) {
                    double ebn0 = cs ? 5.0 : 1.5;
                    double sig = sqrt(1.0 / (2.0 * rate * pow(10.0, ebn0 / 10.0)));
                    for (int i = 0; i < k; i++) ib[i] = uni() < 0.5;
                    encode(&ldpc, ib, pb);
                    for (int i = 0; i < n; i++) {
                        int b = i < k ? ib[i] : pb[i - k];
                        double y = (b ? -1.0 : 1.0) + sig * gauss();
                        llr[i] = (float)(2.0 * y / (sig * sig));
                    }
                    compare(&ldpc, llr, t & 1 ? 0 : 1, cs ? "clean" : "cliff", CODES[c], es);
                }
            }
        }
        /* inputs outside what the modem produces: the same results all the same */
        for (int cls = 0; cls < 3; cls++) {
            for (int i = 0; i < n; i++) {
                double u = uni();
                switch (cls) {
                case 0: llr[i] = (float)((u < 0.5 ? -1.0 : 1.0) * pow(10.0, 3.0 + 3.0 * uni())); break; /* 1e3..1e6 */
                case 1: llr[i] = u < 0.2 ? 0.0f : (float)(1e-6 * gauss()); break;                          /* zeros, tiny */
                default:
                    llr[i] = u < 0.02 ? INFINITY : u < 0.04 ? -INFINITY : u < 0.06 ? NAN : (float)(30.0 * gauss());
                }
            }
            compare(&ldpc, llr, 1, cls == 0 ? "huge" : cls == 1 ? "tiny" : "special", CODES[c], 0);
        }
        free(llr); free(ib); free(pb);
        close_variants();
    }
}

/* Every kernel's phi0 against phi0(): the function depends on x = (int32)(xf *
 * 65536) only, so every x in a range that holds all its steps, with the float
 * x / 65536 (exact) and its neighbours either side, plus random floats. */
#define NB 4096
/* A codeword over BPSK AWGN at this Eb/N0, as LLRs.  zero: the all-zero
 * codeword, for a code encode() does not serve. */
static void noisy_codeword(struct LDPC *ldpc, double ebn0, float *llr, unsigned char *ib, unsigned char *pb, int zero)
{
    int n = ldpc->CodeLength, m = ldpc->NumberParityBits, k = n - m;
    double sig = sqrt(1.0 / (2.0 * ((double)k / n) * pow(10.0, ebn0 / 10.0)));
    memset(ib, 0, (size_t)k);
    memset(pb, 0, (size_t)m);
    if (!zero) {
        for (int i = 0; i < k; i++) ib[i] = uni() < 0.5;
        encode(ldpc, ib, pb);
    }
    for (int i = 0; i < n; i++) {
        int b = i < k ? ib[i] : pb[i - k];
        double y = (b ? -1.0 : 1.0) + sig * gauss();
        llr[i] = (float)(2.0 * y / (sig * sig));
    }
}

/* Every code of the table, at its own cliff.  The cliff is found per code (a
 * bisection on Eb/N0 for half the decodes failing), then random codewords are
 * decoded there and 0.4 dB either side by the stock decoder and by every
 * kernel this CPU runs: the same bits, iteration count, parityCheckCount and
 * posterior.  A summation in another order would show here first, where a
 * decode converges late or just fails; the test requires that both happened
 * for each code, so that no code passes on easy decodes only. */
static void test_identical_at_each_codes_cliff(void)
{
    /* Run time, x86-64: the whole file took 63 s with 20 (4) trials per code
     * in the first test, 10 (3) decodes per point here and 7 bisection steps
     * of 6 (3) decodes; it takes 39 s with 8 (3), 6 (2) and 6 steps of 4 (2)
     * (n <= 8000 (> 8000)).  Every code, kernel and early-stop setting is
     * still compared, and each code still shows failed and converged decodes
     * at its cliff.  What went is repetitions of the same comparison. */
    int declined = 0;
    for (int c = 0; c < ldpc_codes_num(); c++) {
        struct LDPC ldpc;
        ldpc_codes_setup(&ldpc, ldpc_codes[c].name);
        const char *code = ldpc_codes[c].name;
        int n = ldpc.CodeLength, m = ldpc.NumberParityBits, k = n - m;
        struct ldpc_flat *probe = ldpc_flat_new_variant(&ldpc, "scalar");
        if (!probe) {   /* the library now fails the open on this: nothing to compare */
            printf("# %-18s not built by the flat decoder\n", code);
            declined++;
            continue;
        }
        ldpc_flat_free(probe);
        open_variants(&ldpc);
        float *llr = malloc(sizeof(float) * (size_t)n), *in = malloc(sizeof(float) * (size_t)n);
        unsigned char *ib = malloc((size_t)k), *pb = malloc((size_t)m);
        uint8_t *out = malloc((size_t)n);
        int pc;

        /* does encode() give a codeword of this code?  else the zero codeword */
        noisy_codeword(&ldpc, 60.0, llr, ib, pb, 0);
        ldpc.early_stop = 0;
        memcpy(in, llr, sizeof(float) * (size_t)n);
        stock_run_ldpc_decoder(&ldpc, out, in, &pc);
        int zero = pc != m;

        struct ldpc_flat *quick = g_fl[g_nv - 1];
        double lo = -3.0, hi = 9.0;
        ldpc.early_stop = 1;
        for (int step = 0; step < 6; step++) {
            double mid = 0.5 * (lo + hi);
            int T = n > 8000 ? 2 : 4, fails = 0;
            for (int t = 0; t < T; t++) {
                noisy_codeword(&ldpc, mid, llr, ib, pb, zero);
                ldpc_flat_decode(quick, &ldpc, out, llr, &pc, NULL);
                fails += pc != m;
            }
            if (2 * fails >= T) lo = mid; else hi = mid;
        }
        double cliff = 0.5 * (lo + hi);

#if defined(__SANITIZE_THREAD__)
        int trials = 1;
#else
        int trials = n > 8000 ? 2 : 6;
#endif
        int total = 0, failed = 0, it_min = 1 << 30, it_max = 0;
        for (int pt = -1; pt <= 1; pt++) {
            for (int t = 0; t < trials; t++) {
                for (int es = 0; es <= 1; es++) {
                    noisy_codeword(&ldpc, cliff + 0.4 * pt, llr, ib, pb, zero);
                    compare(&ldpc, llr, t & 1, "own cliff", code, es);
                    total++;
                    if (g_ref_pc != m) {
                        failed++;
                    } else {
                        if (g_ref_it < it_min) it_min = g_ref_it;
                        if (g_ref_it > it_max) it_max = g_ref_it;
                    }
                }
            }
        }
        printf("# %-18s cliff at Eb/N0 %5.2f dB%s: %d decodes, %d failed, the rest converged in %d to %d of %d iterations\n",
               code, cliff, zero ? " (zero codeword)" : "", total, failed, failed < total ? it_min : 0, it_max, ldpc.max_iter);
        char msg[160];
        snprintf(msg, sizeof(msg), "%s: no failed decode among %d at its cliff (%.2f dB)", code, total, cliff);
        TEST_ASSERT_TRUE_MESSAGE(failed > 0, msg);
        snprintf(msg, sizeof(msg), "%s: no converged decode among %d at its cliff (%.2f dB)", code, total, cliff);
        TEST_ASSERT_TRUE_MESSAGE(failed < total, msg);
        free(llr); free(in); free(ib); free(pb); free(out);
        close_variants();
    }
    TEST_ASSERT_EQUAL_INT(0, declined);
    printf("# %d of %d codes of the table built by the flat decoder\n", ldpc_codes_num() - declined, ldpc_codes_num());
}

/* What an instance holds: with a kernel it keeps the kernel's own layout and
 * workspace and none of the scalar loop's graph and buffers, so it is about
 * as large as a scalar instance (the layout and the scalar tables are the
 * same size within padding), not the sum of both, which is what it was
 * (2.5 times a scalar instance on H_16200_9720: 3.3 MB, now 1.4 MB). */
static void test_instance_holds_one_decoder(void)
{
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    for (int c = 0; c < ldpc_codes_num(); c++) {
        struct LDPC ldpc;
        ldpc_codes_setup(&ldpc, ldpc_codes[c].name);
        struct ldpc_flat *sc = ldpc_flat_new_variant(&ldpc, "scalar");
        TEST_ASSERT_NOT_NULL_MESSAGE(sc, ldpc_codes[c].name);
        size_t base = ldpc_flat_bytes(sc);
        ldpc_flat_free(sc);
        TEST_ASSERT_TRUE(base > 0);
        for (int i = 1; i < nn; i++) {
            struct ldpc_flat *f = ldpc_flat_new_variant(&ldpc, names[i]);
            TEST_ASSERT_NOT_NULL(f);
            size_t b = ldpc_flat_bytes(f);
            char msg[160];
            snprintf(msg, sizeof(msg), "%s %s: %zu bytes against %zu for the scalar loop", ldpc_codes[c].name, names[i], b, base);
            TEST_ASSERT_TRUE_MESSAGE(b <= base + base / 5 + 16384, msg);
            ldpc_flat_free(f);
        }
    }
}

static void check_phi0(const char *name)
{
    float *in = aligned_alloc(64, sizeof(float) * NB), *out = aligned_alloc(64, sizeof(float) * NB);
    int pos = 0;
    long bad = 0, total = 0;
    float xf = 0.0f;
    long x = -100000;
    unsigned long long rs = 0x123456789abcdefULL;
    for (;;) {
        /* fill: three floats per x (exact, below, above), then random bit patterns */
        pos = 0;
        while (pos + 3 <= NB && x <= 800000) {
            xf = (float)x / 65536.0f;
            in[pos++] = xf;
            in[pos++] = nextafterf(xf, -INFINITY);
            in[pos++] = nextafterf(xf, INFINITY);
            x++;
        }
        int fromx = pos;
        while (pos < NB && x > 800000 && total < 3000000) {
            rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
            uint32_t b = (uint32_t)rs;
            float f;
            memcpy(&f, &b, 4);
            in[pos++] = f; /* any float: NaN, inf, huge, tiny */
        }
        (void)fromx;
        if (pos == 0) break;
        while (pos < NB) in[pos++] = 1.0f;
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, ldpc_flat_phi0_batch(name, in, out, NB), name);
        for (int i = 0; i < NB; i++) {
            float f = in[i]; /* out-of-int32-range inputs included: the platform's own scalar answers */
            float ref = phi0(f);
            total++;
            if (memcmp(&ref, &out[i], 4) != 0) {
                if (bad < 5) printf("# %s: phi0(%a) = %a, kernel %a\n", name, f, ref, out[i]);
                bad++;
            }
        }
        if (x > 800000 && total >= 3000000) break;
    }
    printf("# phi0 %s: %ld inputs, %ld differ\n", name, total, bad);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, (int)bad, name);
    free(in);
    free(out);
}

#if defined(__x86_64__) || defined(__i386__)
/* Check even when the CPU selects a different kernel. In particular
 * cover every sparse bucket below x = 64 and both ends of each step. */
static void test_phi0_direct_table(void)
{
    unsigned split = 0;
    for (unsigned i = 0; i < sizeof(ldpc_phi0_direct) / sizeof(float); i++) {
        uint32_t first = (LDPC_PHI0_DIRECT_BIAS + i) << LDPC_PHI0_KEY_SHIFT;
        uint32_t last = first + (1u << LDPC_PHI0_KEY_SHIFT) - 1;
        float a, b;
        memcpy(&a, &first, sizeof a);
        memcpy(&b, &last, sizeof b);
        float left = phi0(a), right = phi0(b);
        float expect = left == right ? left : -1.0f;
        TEST_ASSERT_EQUAL_MEMORY(&expect, &ldpc_phi0_direct[i], sizeof expect);
        if (expect < 0) split++;
    }
    TEST_ASSERT_EQUAL_UINT(14, split);
}
#endif

static void test_phi0_exhaustive(void)
{
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    for (int i = 1; i < nn; i++) check_phi0(names[i]);
}

static void test_variant_selection(void)
{
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, "H_128_256_5");
    /* a kernel that is not here is refused */
    TEST_ASSERT_NULL(ldpc_flat_new_variant(&ldpc, "no_such_isa"));
    struct ldpc_flat *f = ldpc_flat_new_variant(&ldpc, "scalar");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_STRING("scalar", ldpc_flat_variant(f));
    ldpc_flat_free(f);
    /* every kernel listed can be built by name, and is the one asked for */
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    TEST_ASSERT_TRUE(nn >= 1);
    TEST_ASSERT_EQUAL_STRING("scalar", names[0]);
    int auto_listed = 0;
    f = ldpc_flat_new(&ldpc);          /* auto: the same choice on every call */
    TEST_ASSERT_NOT_NULL(f);
    const char *chosen = ldpc_flat_variant(f);
    ldpc_flat_free(f);
    for (int i = 0; i < nn; i++) {
        f = ldpc_flat_new_variant(&ldpc, names[i]);
        TEST_ASSERT_NOT_NULL(f);
        TEST_ASSERT_EQUAL_STRING(names[i], ldpc_flat_variant(f));
        auto_listed |= !strcmp(names[i], chosen);
        ldpc_flat_free(f);
    }
    TEST_ASSERT_TRUE_MESSAGE(auto_listed, chosen);
    f = ldpc_flat_new(&ldpc);
    TEST_ASSERT_EQUAL_STRING(chosen, ldpc_flat_variant(f));
    ldpc_flat_free(f);
    printf("# kernels here:");
    for (int i = 0; i < nn; i++) printf(" %s", names[i]);
    printf("; auto takes %s\n", chosen);

    /* the instance's decoder: attach builds it once, detach frees it, and a
     * decode goes through it (the library has no other path) */
    TEST_ASSERT_NULL(ldpc.flat);
    int n = ldpc.CodeLength;
    float *llr = malloc(sizeof(float) * (size_t)n), *in = malloc(sizeof(float) * (size_t)n);
    uint8_t *o0 = malloc((size_t)n);
    unsigned int r = 12345u;
    for (int i = 0; i < n; i++) {
        r = r * 1103515245u + 12345u;
        llr[i] = ((float)((r >> 8) & 0xffff) / 65536.0f - 0.5f) * 8.0f;
    }
    memcpy(in, llr, sizeof(float) * (size_t)n);
    int pc0 = 0;
    TEST_ASSERT_EQUAL_INT(0, run_ldpc_decoder(&ldpc, o0, in, &pc0)); /* no decoder: a bug at open */
    TEST_ASSERT_EQUAL_INT(1, ldpc_flat_attach(&ldpc));
    TEST_ASSERT_NOT_NULL(ldpc.flat);
    struct ldpc_flat *first = ldpc.flat;
    TEST_ASSERT_EQUAL_INT(1, ldpc_flat_attach(&ldpc));   /* again: the same one */
    TEST_ASSERT_TRUE(first == ldpc.flat);
    TEST_ASSERT_EQUAL_INT(0, (int)ldpc_flat_decodes(ldpc.flat));
    int it1 = run_ldpc_decoder(&ldpc, o0, in, &pc0);
    TEST_ASSERT_EQUAL_INT(1, (int)ldpc_flat_decodes(ldpc.flat));
    TEST_ASSERT_TRUE(it1 >= 1);
    ldpc_flat_detach(&ldpc);
    TEST_ASSERT_NULL(ldpc.flat);
    ldpc_flat_detach(&ldpc);                             /* twice: nothing */
    TEST_ASSERT_EQUAL_INT(0, ldpc_flat_attach(NULL));
    free(llr); free(in); free(o0);
}

/* phi0's cutoff, in expected values: the exhaustive check takes phi0()
 * itself as the oracle, which cannot catch phi0() being wrong past the
 * int32 range of x = (int32)(xf * 65536) (xf >= 32768).  Above the cutoff
 * of 10 the answer is 0, at any size. */
static void test_phi0_cutoff(void)
{
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 0.0f, phi0(10.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 0.0f, phi0(32767.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 0.0f, phi0(32768.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 0.0f, phi0(1.0e6f));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 0.0f, phi0(INFINITY));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 10.0f, phi0(NAN));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 10.0f, phi0(-INFINITY));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 10.0f, phi0(-32768.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.0f, 10.0f, phi0(-1.0e6f));
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    for (int i = 1; i < nn; i++) {
        float in[16] __attribute__((aligned(64))), out[16] __attribute__((aligned(64)));
        for (int k = 0; k < 16; k++) in[k] = 1.0f;
        in[0] = 32767.0f; in[1] = 32768.0f; in[2] = 1.0e6f; in[3] = INFINITY;
        in[4] = NAN; in[5] = -INFINITY; in[6] = -32768.0f; in[7] = -1.0e6f;
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, ldpc_flat_phi0_batch(names[i], in, out, 16), names[i]);
        for (int k = 0; k < 4; k++)
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0f, 0.0f, out[k], names[i]);
        for (int k = 4; k < 8; k++)
            TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0f, 10.0f, out[k], names[i]);
    }
}

/* The all-zero shortcut: a clean all-zero codeword stops at iteration 1
 * and must report every check satisfied by its decisions, not the
 * cleared 0 (the voice receiver flags the frame erroneous on the count).
 * Every kernel here, and the public decoder. */
static void test_allzero_parity_count(void)
{
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, "HRA_112_112");
    const int n = ldpc.CodeLength;
    float *llr = malloc(sizeof(float) * (size_t)n);
    uint8_t *out = malloc((size_t)n);
    for (int i = 0; i < n; i++) llr[i] = 2.0f;   /* clean positive LLRs: the zero codeword */
    const char *names[MAXV];
    int nn = ldpc_flat_variants(names, MAXV);
    for (int i = 0; i < nn; i++) {
        struct ldpc_flat *f = ldpc_flat_new_variant(&ldpc, names[i]);
        TEST_ASSERT_NOT_NULL_MESSAGE(f, names[i]);
        int pc = -7;
        int it = ldpc_flat_decode(f, &ldpc, out, llr, &pc, NULL);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, it, names[i]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(ldpc.NumberParityBits, pc, names[i]);
        for (int k = 0; k < n; k++) TEST_ASSERT_EQUAL_INT(0, out[k]);
        ldpc_flat_free(f);
    }
    TEST_ASSERT_EQUAL_INT(1, ldpc_flat_attach(&ldpc));
    int pc = -7;
    int it = run_ldpc_decoder(&ldpc, out, llr, &pc);
    TEST_ASSERT_EQUAL_INT(1, it);
    TEST_ASSERT_EQUAL_INT(ldpc.NumberParityBits, pc);
    for (int k = 0; k < n; k++) TEST_ASSERT_EQUAL_INT(0, out[k]);
    ldpc_flat_detach(&ldpc);
    /* the stock reference follows the same rule on this stop */
    int pcs = -7;
    int its = stock_run_ldpc_decoder(&ldpc, out, llr, &pcs);
    TEST_ASSERT_EQUAL_INT(1, its);
    TEST_ASSERT_EQUAL_INT(ldpc.NumberParityBits, pcs);
    free(llr); free(out);
}

/* Check the input signs before later iterations can hide a discrepancy.
 * Unlike a variable-node update, the initial message uses x < 0: both
 * signed zeros must compare false. Reuse each layout with a new input. */
static void test_initial_messages(void)
{
    static const float edge[] = { -0.0f, 0.0f, -0.5f, 1.0f, -1.0e-6f, 10.0f, -12.0f };
    for (int c = 0; c < ldpc_codes_num(); c++) {
        struct LDPC ldpc;
        ldpc_codes_setup(&ldpc, ldpc_codes[c].name);
        ldpc.max_iter = 1;
        open_variants(&ldpc);
        float *llr = malloc(sizeof(float) * (size_t)ldpc.CodeLength);
        TEST_ASSERT_NOT_NULL(llr);
        for (int type = 0; type <= 1; type++) {
            ldpc.dec_type = type;
            for (int i = 0; i < ldpc.CodeLength; i++)
                llr[i] = edge[(i + type) % (sizeof(edge) / sizeof(edge[0]))];
            compare(&ldpc, llr, 1, type ? "init abs" : "init phi", ldpc_codes[c].name, 0);
        }
        free(llr);
        close_variants();
    }
}

/* dec_type 1 (initial messages are |LLR|, not phi0(|LLR|)): no table code
 * selects it, so set it by hand and compare every kernel with the stock
 * reference, which reads the same flag. */
static void test_dec_type_one(void)
{
    struct LDPC ldpc;
    ldpc_codes_setup(&ldpc, "H_256_768_22");
    ldpc.dec_type = 1;
    int n = ldpc.CodeLength, k = n - ldpc.NumberParityBits;
    open_variants(&ldpc);
    float *llr = malloc(sizeof(float) * (size_t)n);
    unsigned char *ib = malloc((size_t)k), *pb = malloc((size_t)ldpc.NumberParityBits);
    for (int i = 0; i < k; i++) ib[i] = uni() < 0.5;
    encode(&ldpc, ib, pb);
    double rate = (double)k / n;
    for (int t = 0; t < 4; t++) {
        double ebn0 = t ? 5.0 : 1.5;
        double sig = sqrt(1.0 / (2.0 * rate * pow(10.0, ebn0 / 10.0)));
        for (int i = 0; i < n; i++) {
            int b = i < k ? ib[i] : pb[i - k];
            double y = (b ? -1.0 : 1.0) + sig * gauss();
            llr[i] = (float)(2.0 * y / (sig * sig));
        }
        compare(&ldpc, llr, 1, t ? "clean" : "cliff", "H_256_768_22-dec1", 0);
    }
    free(llr); free(ib); free(pb);
    close_variants();
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_variant_selection);
    RUN_TEST(test_instance_holds_one_decoder);
    RUN_TEST(test_phi0_exhaustive);
#if defined(__x86_64__) || defined(__i386__)
    RUN_TEST(test_phi0_direct_table);
#endif
    RUN_TEST(test_phi0_cutoff);
    RUN_TEST(test_allzero_parity_count);
    RUN_TEST(test_identical_to_stock);
    RUN_TEST(test_identical_at_each_codes_cliff);
    RUN_TEST(test_initial_messages);
    RUN_TEST(test_dec_type_one);
    return UNITY_END();
}
