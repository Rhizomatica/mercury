/*
  FILE...: ldpc_simd_simde.c

  The 128-bit decoder kernel, written once with SSE intrinsics through
  SIMDe (third_party/simde) instead of hand-written SSE2 and NEON files.
  On x86-64 SIMDe spells the native SSE2 instructions; on AArch64 it
  translates them to NEON. The operations are the same separate
  adds/subtracts/multiplies as the scalar loop (compiled
  -ffp-contract=off), so results are bit-identical to the scalar loop on
  every target; test_ldpc_flat checks that here and on the Pi. 32-bit ARM
  gets no kernel (FTZ denormals, as before) and runs the plain C loop.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_simd.h"

#include <string.h>

#if (defined(__SSE2__) || defined(__aarch64__)) && !defined(MERCURY_NO_SIMD)
#include <simde/x86/sse2.h>

#define W 4
#define KNAME(x) simde128_##x
typedef simde__m128 V;

static inline V v_load(const float *p) { return simde_mm_load_ps(p); }
static inline void v_store(float *p, V v) { simde_mm_store_ps(p, v); }
static inline V v_add(V a, V b) { return simde_mm_add_ps(a, b); }
static inline V v_sub(V a, V b) { return simde_mm_sub_ps(a, b); }
static inline V v_xor(V a, V b) { return simde_mm_xor_ps(a, b); }
static inline V v_and(V a, V b) { return simde_mm_and_ps(a, b); }
static inline V v_or(V a, V b) { return simde_mm_or_ps(a, b); }
static inline V v_sign(void) { return simde_mm_set1_ps(-0.0f); }
static inline V v_abs(V a) { return simde_mm_andnot_ps(v_sign(), a); }
static inline unsigned v_signbits(V a) { return (unsigned)simde_mm_movemask_ps(a); }
static inline unsigned v_lt0bits(V a) { return (unsigned)simde_mm_movemask_ps(simde_mm_cmplt_ps(a, simde_mm_setzero_ps())); }
/* !(a > 0) as a sign mask. Written from cmpgt+andnot, not cmpngt: SIMDe's
 * cmpngt disagrees with CMPNGTPS on NaN (it reads as a<=b), which flips the
 * sign of garbage-input messages; cmpgt+andnot matches both the native
 * instruction and the scalar (a > 0), NaN included. */
static inline V v_ngt0sign(V a) { return simde_mm_andnot_ps(simde_mm_cmpgt_ps(a, simde_mm_setzero_ps()), v_sign()); }

static inline V v_gather(const float *base, const int *i) {
  simde__m128 l0 = simde_mm_load_ss(base + i[0]);
  simde__m128 l1 = simde_mm_load_ss(base + i[1]);
  simde__m128 l2 = simde_mm_load_ss(base + i[2]);
  simde__m128 l3 = simde_mm_load_ss(base + i[3]);
  return simde_mm_movelh_ps(simde_mm_unpacklo_ps(l0, l1), simde_mm_unpacklo_ps(l2, l3));
}
static inline void v_scatter(float *base, const int *i, V v) {
  simde__m128 hi = simde_mm_movehl_ps(v, v);
  simde_mm_store_ss(base + i[0], v);
  simde_mm_store_ss(base + i[1], simde_mm_shuffle_ps(v, v, SIMDE_MM_SHUFFLE(1, 1, 1, 1)));
  simde_mm_store_ss(base + i[2], hi);
  simde_mm_store_ss(base + i[3], simde_mm_shuffle_ps(hi, hi, SIMDE_MM_SHUFFLE(1, 1, 1, 1)));
}

/* phi0 by scalar table lookup, one lane at a time. The x86 transpose form
 * (ldpc_simd_sse2.c) assumes x86 cvttps semantics for NaN/out-of-range
 * inputs (0x80000000), which SIMDe does not reproduce on ARM (fcvtzs
 * saturates, NaN -> 0): the same cast phi0() itself makes, in plain C, is
 * what keeps this bit-identical to phi0() on every target. */
static inline V v_phi0(V a) {
  float in[W], out[W];
  v_store(in, a);
  for (int l = 0; l < W; l++) {
    int32_t x = (int32_t)(in[l] * 65536.0f);
    if (x >= 655360) { out[l] = 0.0f; continue; }
    if (x < 1) x = 1;
    if (x > 655359) x = 655359;
    float fx = (float)x;
    uint32_t bits;
    memcpy(&bits, &fx, sizeof(bits));
    int key = (int)(bits >> LDPC_PHI0_KEY_SHIFT) - LDPC_PHI0_KEY_BIAS;
    const struct ldpc_phi0_row *row = &ldpc_phi0_lut[key];
    out[l] = x >= row->thr ? row->hi : row->lo;
  }
  return v_load(out);
}

#include "ldpc_simd_kernel.h"

#if defined(__aarch64__)
static const struct ldpc_simd_ops ops = {"neon", W, simde128_phi0_batch, simde128_decode};
#else
static const struct ldpc_simd_ops ops = {"sse2", W, simde128_phi0_batch, simde128_decode};
#endif
#endif /* SSE2 or AArch64, and not scalar-only */

const struct ldpc_simd_ops *ldpc_simd_get_sse2(void) {
#if defined(__SSE2__) && !defined(__aarch64__) && !defined(MERCURY_NO_SIMD)
  return &ops;
#else
  return NULL;
#endif
}

const struct ldpc_simd_ops *ldpc_simd_get_neon(void) {
#if defined(__aarch64__) && !defined(MERCURY_NO_SIMD)
  return &ops;
#else
  return NULL;
#endif
}
