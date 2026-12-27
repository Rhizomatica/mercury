/*
  FILE...: ldpc_simd_sse2.c

  SSE2, 4 lanes, of the decoder in ldpc_simd_kernel.h.  phi0 reads each
  lane's table row with one unaligned 16-byte load and transposes the four
  rows (thr, lo, hi; the pad column is dropped); the keys and the scatter take
  the lanes out of the register directly, with no spill to a stack array.
  Built with -msse2 and -ffp-contract=off.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_simd.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#include <xmmintrin.h>

#define W 4
#define KNAME(x) sse2_##x
typedef __m128 V;

static inline V v_load(const float *p) { return _mm_load_ps(p); }
static inline void v_store(float *p, V v) { _mm_store_ps(p, v); }
static inline V v_add(V a, V b) { return _mm_add_ps(a, b); }
static inline V v_sub(V a, V b) { return _mm_sub_ps(a, b); }
static inline V v_xor(V a, V b) { return _mm_xor_ps(a, b); }
static inline V v_and(V a, V b) { return _mm_and_ps(a, b); }
static inline V v_or(V a, V b) { return _mm_or_ps(a, b); }
static inline V v_sign(void) { return _mm_set1_ps(-0.0f); }
static inline V v_abs(V a) { return _mm_andnot_ps(v_sign(), a); }
static inline unsigned v_signbits(V a) { return (unsigned)_mm_movemask_ps(a); }
static inline unsigned v_lt0bits(V a) { return (unsigned)_mm_movemask_ps(_mm_cmplt_ps(a, _mm_setzero_ps())); }
static inline V v_ngt0sign(V a) { return _mm_and_ps(_mm_cmpngt_ps(a, _mm_setzero_ps()), v_sign()); }

static inline V v_gather(const float *base, const int *i) {
  __m128 l0 = _mm_load_ss(base + i[0]);
  __m128 l1 = _mm_load_ss(base + i[1]);
  __m128 l2 = _mm_load_ss(base + i[2]);
  __m128 l3 = _mm_load_ss(base + i[3]);
  return _mm_movelh_ps(_mm_unpacklo_ps(l0, l1), _mm_unpacklo_ps(l2, l3));
}
static inline void v_scatter(float *base, const int *i, V v) {
  __m128 hi = _mm_movehl_ps(v, v);
  _mm_store_ss(base + i[0], v);
  _mm_store_ss(base + i[1], _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
  _mm_store_ss(base + i[2], hi);
  _mm_store_ss(base + i[3], _mm_shuffle_ps(hi, hi, _MM_SHUFFLE(1, 1, 1, 1)));
}

static inline V v_phi0(V a) {
  __m128i xi = _mm_cvttps_epi32(_mm_mul_ps(a, _mm_set1_ps(65536.0f)));
  /* phi0() is 0 for x >= SI16(10.0f) = 655360, with x = (int32)(a * 65536).
   * `big` marks a >= 10, in the float domain: a * 65536 overflows int32 at
   * a >= 32768, where cvttps saturates to 0x80000000 and an integer
   * compare would miss the cutoff.  x is then held to 1..655359 for the
   * table, so a NaN or negative input looks up a valid row.
   * test_ldpc_flat checks every kernel's phi0 against phi0() over every
   * x, the floats beside each, and random bit patterns. */
  __m128 big = _mm_cmpge_ps(a, _mm_set1_ps(10.0f));
  __m128i one = _mm_set1_epi32(1), top = _mm_set1_epi32(655359);
  __m128i pos = _mm_cmpgt_epi32(xi, _mm_setzero_si128());
  xi = _mm_or_si128(_mm_and_si128(pos, xi), _mm_andnot_si128(pos, one));
  __m128i over = _mm_cmpgt_epi32(xi, top);
  xi = _mm_or_si128(_mm_and_si128(over, top), _mm_andnot_si128(over, xi));
  __m128i key = _mm_sub_epi32(_mm_srli_epi32(_mm_castps_si128(_mm_cvtepi32_ps(xi)), LDPC_PHI0_KEY_SHIFT),
                              _mm_set1_epi32(LDPC_PHI0_KEY_BIAS));

  __m128i khi = _mm_unpackhi_epi64(key, key);
  int k0 = _mm_cvtsi128_si32(key);
  int k1 = _mm_cvtsi128_si32(_mm_srli_si128(key, 4));
  int k2 = _mm_cvtsi128_si32(khi);
  int k3 = _mm_cvtsi128_si32(_mm_srli_si128(khi, 4));

  __m128 r0 = _mm_loadu_ps((const float *)&ldpc_phi0_lut[k0]);
  __m128 r1 = _mm_loadu_ps((const float *)&ldpc_phi0_lut[k1]);
  __m128 r2 = _mm_loadu_ps((const float *)&ldpc_phi0_lut[k2]);
  __m128 r3 = _mm_loadu_ps((const float *)&ldpc_phi0_lut[k3]);

  /* 4x4 transpose skipping pad (column 3): thr, lo, hi */
  __m128 t0 = _mm_unpacklo_ps(r0, r1);
  __m128 t1 = _mm_unpackhi_ps(r0, r1);
  __m128 t2 = _mm_unpacklo_ps(r2, r3);
  __m128 t3 = _mm_unpackhi_ps(r2, r3);
  __m128 thr = _mm_movelh_ps(t0, t2);
  __m128 lo  = _mm_movehl_ps(t2, t0);
  __m128 hi  = _mm_movelh_ps(t1, t3);

  __m128 lt = _mm_castsi128_ps(_mm_cmpgt_epi32(_mm_castps_si128(thr), xi));
  __m128 res = _mm_or_ps(_mm_and_ps(lt, lo), _mm_andnot_ps(lt, hi));
  return _mm_andnot_ps(big, res);
}

#include "ldpc_simd_kernel.h"

static const struct ldpc_simd_ops ops = {"sse2", W, sse2_phi0_batch, sse2_decode};
const struct ldpc_simd_ops *ldpc_simd_get_sse2(void) { return &ops; }

#else
const struct ldpc_simd_ops *ldpc_simd_get_sse2(void) { return NULL; }
#endif
