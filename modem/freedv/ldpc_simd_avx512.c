/*
  FILE...: ldpc_simd_avx512.c

  AVX-512F, 16 lanes, of the decoder in ldpc_simd_kernel.h.  Built with
  -mavx512f and -ffp-contract=off.  Only AVX512F is used (the logic is done
  in the integer domain, so no DQ), with mask registers for the comparisons,
  the sign tests and the select, and the hardware gather and scatter.  The
  last vector of a degree group is padded rather than masked: the padded
  lanes are never counted (the real-lane mask in the kernel) nor written
  back (they scatter to the dummy slot).

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_simd.h"

#if !defined(MERCURY_NO_SIMD) && defined(__AVX512F__)
#include <immintrin.h>

#define W 16
#define KNAME(x) avx512_##x
typedef __m512 V;

static inline __m512i bits(V v) { return _mm512_castps_si512(v); }
static inline V fl(__m512i v) { return _mm512_castsi512_ps(v); }

static inline V v_load(const float *p) { return _mm512_load_ps(p); }
static inline void v_store(float *p, V v) { _mm512_store_ps(p, v); }
static inline V v_add(V a, V b) { return _mm512_add_ps(a, b); }
static inline V v_sub(V a, V b) { return _mm512_sub_ps(a, b); }
static inline V v_xor(V a, V b) { return fl(_mm512_xor_si512(bits(a), bits(b))); }
static inline V v_and(V a, V b) { return fl(_mm512_and_si512(bits(a), bits(b))); }
static inline V v_or(V a, V b) { return fl(_mm512_or_si512(bits(a), bits(b))); }
static inline V v_sign(void) { return fl(_mm512_set1_epi32((int)0x80000000u)); }
static inline V v_abs(V a) { return fl(_mm512_andnot_si512(bits(v_sign()), bits(a))); }
static inline unsigned v_signbits(V a) { return (unsigned)_mm512_test_epi32_mask(bits(a), bits(v_sign())); }
static inline unsigned v_lt0bits(V a) { return (unsigned)_mm512_cmp_ps_mask(a, _mm512_setzero_ps(), _CMP_LT_OQ); }
static inline V v_ngt0sign(V a) {
  __mmask16 m = _mm512_cmp_ps_mask(a, _mm512_setzero_ps(), _CMP_NGT_UQ);
  return fl(_mm512_maskz_mov_epi32(m, bits(v_sign())));
}

static inline V v_gather(const float *base, const int *i) {
  return _mm512_i32gather_ps(_mm512_loadu_si512((const void *)i), base, 4);
}
static inline void v_scatter(float *base, const int *i, V v) {
  _mm512_i32scatter_ps(base, _mm512_loadu_si512((const void *)i), v, 4);
}

static inline V v_phi0(V a) {
  __m512i xi = _mm512_cvttps_epi32(_mm512_mul_ps(a, _mm512_set1_ps(65536.0f)));
  /* x >= SI16(10.0f) = 655360 and the clamp to 1..655359: see v_phi0 in
   * ldpc_simd_sse2.c */
  __mmask16 big = _mm512_cmp_epi32_mask(xi, _mm512_set1_epi32(655360), _MM_CMPINT_GE);
  xi = _mm512_min_epi32(_mm512_max_epi32(xi, _mm512_set1_epi32(1)), _mm512_set1_epi32(655359));
  __m512i key = _mm512_sub_epi32(
      _mm512_srli_epi32(bits(_mm512_cvtepi32_ps(xi)), LDPC_PHI0_KEY_SHIFT),
      _mm512_set1_epi32(LDPC_PHI0_KEY_BIAS));
  __m512i ix = _mm512_slli_epi32(key, 2);
  const float *lf = (const float *)ldpc_phi0_lut;
  __m512i thr = _mm512_i32gather_epi32(ix, (const int *)lf, 4);
  __m512 lo = _mm512_i32gather_ps(ix, lf + 1, 4);
  __m512 hi = _mm512_i32gather_ps(ix, lf + 2, 4);
  __mmask16 ge = _mm512_cmp_epi32_mask(xi, thr, _MM_CMPINT_GE); /* x >= thr: past the step */
  V res = _mm512_mask_blend_ps(ge, lo, hi);
  return _mm512_maskz_mov_ps((__mmask16)~big, res);
}

#include "ldpc_simd_kernel.h"

static const struct ldpc_simd_ops ops = {"avx512", W, avx512_phi0_batch, avx512_decode};
const struct ldpc_simd_ops *ldpc_simd_get_avx512(void) { return &ops; }

#else
const struct ldpc_simd_ops *ldpc_simd_get_avx512(void) { return NULL; }
#endif
