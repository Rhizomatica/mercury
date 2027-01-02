/*
  FILE...: ldpc_simd_avx2.c

  AVX2, 8 lanes, of the decoder in ldpc_simd_kernel.h.  Built with -mavx2 and
  without -mfma, and with -ffp-contract=off.  The default uses scalar loads
  and in-lane transposes: VGATHERDPS/VGATHERDPD are microcoded on AMD Zen
  1-3 (docs/LDPC-FAST-FINDINGS.md). Only the Skylake phi0 fast path uses
  a hardware gather; the edge loads stay the same.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_simd.h"

#if defined(__AVX2__)
#include <immintrin.h>

#define W 8
#define LDPC_SIMD_VECTOR_INIT 1
#define KNAME(x) avx2_##x
typedef __m256 V;

static inline V v_load(const float *p) { return _mm256_load_ps(p); }
static inline void v_store(float *p, V v) { _mm256_store_ps(p, v); }
static inline V v_add(V a, V b) { return _mm256_add_ps(a, b); }
static inline V v_sub(V a, V b) { return _mm256_sub_ps(a, b); }
static inline V v_xor(V a, V b) { return _mm256_xor_ps(a, b); }
static inline V v_and(V a, V b) { return _mm256_and_ps(a, b); }
static inline V v_or(V a, V b) { return _mm256_or_ps(a, b); }
static inline V v_sign(void) { return _mm256_set1_ps(-0.0f); }
static inline V v_abs(V a) { return _mm256_andnot_ps(v_sign(), a); }
static inline unsigned v_signbits(V a) { return (unsigned)_mm256_movemask_ps(a); }
static inline unsigned v_lt0bits(V a) {
  return (unsigned)_mm256_movemask_ps(_mm256_cmp_ps(a, _mm256_setzero_ps(), _CMP_LT_OQ));
}
static inline V v_lt0sign(V a) {
  return v_and(_mm256_cmp_ps(a, _mm256_setzero_ps(), _CMP_LT_OQ), v_sign());
}
static inline V v_ngt0sign(V a) {
  return _mm256_and_ps(_mm256_cmp_ps(a, _mm256_setzero_ps(), _CMP_NGT_UQ), v_sign());
}

static inline V v_gather(const float *base, const int *i) {
  __m128 lo = _mm_set_ps(base[i[3]], base[i[2]], base[i[1]], base[i[0]]);
  __m128 hi = _mm_set_ps(base[i[7]], base[i[6]], base[i[5]], base[i[4]]);
  return _mm256_set_m128(hi, lo);
}
static inline void v_scatter(float *base, const int *i, V v) {
  float t[8] __attribute__((aligned(32)));
  _mm256_store_ps(t, v);
  for (int l = 0; l < 8; l++) base[i[l]] = t[l];
}

static inline V v_phi0(V a) {
  __m256i xi = _mm256_cvttps_epi32(_mm256_mul_ps(a, _mm256_set1_ps(65536.0f)));
  /* x >= SI16(10.0f) = 655360, marked in the float domain, and the clamp
   * to 1..655359: see v_phi0 in ldpc_simd_sse2.c */
  __m256 big = _mm256_cmp_ps(a, _mm256_set1_ps(10.0f), _CMP_GE_OQ);
  xi = _mm256_min_epi32(_mm256_max_epi32(xi, _mm256_set1_epi32(1)), _mm256_set1_epi32(655359));
  __m256i key = _mm256_sub_epi32(
      _mm256_srli_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(xi)), LDPC_PHI0_KEY_SHIFT),
      _mm256_set1_epi32(LDPC_PHI0_KEY_BIAS));

  int k[8] __attribute__((aligned(32)));
  _mm256_store_si256((__m256i *)k, key);

  __m256 r0 = _mm256_set_m128(_mm_loadu_ps((const float *)&ldpc_phi0_lut[k[4]]),
                              _mm_loadu_ps((const float *)&ldpc_phi0_lut[k[0]]));
  __m256 r1 = _mm256_set_m128(_mm_loadu_ps((const float *)&ldpc_phi0_lut[k[5]]),
                              _mm_loadu_ps((const float *)&ldpc_phi0_lut[k[1]]));
  __m256 r2 = _mm256_set_m128(_mm_loadu_ps((const float *)&ldpc_phi0_lut[k[6]]),
                              _mm_loadu_ps((const float *)&ldpc_phi0_lut[k[2]]));
  __m256 r3 = _mm256_set_m128(_mm_loadu_ps((const float *)&ldpc_phi0_lut[k[7]]),
                              _mm_loadu_ps((const float *)&ldpc_phi0_lut[k[3]]));

  /* Dual 4x4 transpose across the two 128-bit lanes: thr, lo, hi */
  __m256 t0 = _mm256_unpacklo_ps(r0, r1);
  __m256 t1 = _mm256_unpackhi_ps(r0, r1);
  __m256 t2 = _mm256_unpacklo_ps(r2, r3);
  __m256 t3 = _mm256_unpackhi_ps(r2, r3);
  __m256 thr = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(1, 0, 1, 0));
  __m256 lo  = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(3, 2, 3, 2));
  __m256 hi  = _mm256_shuffle_ps(t1, t3, _MM_SHUFFLE(1, 0, 1, 0));

  __m256 lt = _mm256_castsi256_ps(_mm256_cmpgt_epi32(_mm256_castps_si256(thr), xi));
  __m256 res = _mm256_blendv_ps(hi, lo, lt);
  return _mm256_andnot_ps(big, res);
}

#include "ldpc_simd_kernel.h"

static const struct ldpc_simd_ops ops = {"avx2", W, avx2_phi0_batch, avx2_decode};

/* phi0 is constant over all but 14 of these buckets. Clamp first,
 * with the lower bound as the second operand so NaNs also map to
 * the first bucket. The last bucket is the zero at xf >= 10. */
static inline V v_phi0_direct(V a) {
  V xf = _mm256_max_ps(a, _mm256_set1_ps(0x1p-16f));
  xf = _mm256_min_ps(xf, _mm256_set1_ps(10.0f));
  __m256i key = _mm256_sub_epi32(
      _mm256_srli_epi32(_mm256_castps_si256(xf), LDPC_PHI0_KEY_SHIFT),
      _mm256_set1_epi32(LDPC_PHI0_DIRECT_BIAS));
  V y = _mm256_i32gather_ps(ldpc_phi0_direct, key, sizeof(float));
  return v_signbits(y) ? v_phi0(a) : y;
}

/* Select once per decoder, not in the inner loop. */
#undef KNAME
#define KNAME(x) direct_##x
#define v_phi0 v_phi0_direct
#include "ldpc_simd_kernel.h"
#undef v_phi0

static const struct ldpc_simd_ops direct = {"avx2", W, direct_phi0_batch, direct_decode};
const struct ldpc_simd_ops *ldpc_simd_get_avx2(void) {
  return __builtin_cpu_is("skylake") ? &direct : &ops;
}

#else
const struct ldpc_simd_ops *ldpc_simd_get_avx2(void) { return NULL; }
#endif
