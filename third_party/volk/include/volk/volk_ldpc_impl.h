/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#ifndef INCLUDED_VOLK_LDPC_IMPL
#define INCLUDED_VOLK_LDPC_IMPL

#include <math.h>
#include <stddef.h>
#include <string.h>
#include <volk/volk_ldpc.h>

#define LDPC_PHI0_KEY_SHIFT 17
#define LDPC_PHI0_KEY_BIAS (127 << 6)

static inline uint32_t volk_ldpc_bits(float value)
{
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static inline float volk_ldpc_float(uint32_t bits)
{
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static inline unsigned int volk_ldpc_popcount(unsigned int bits)
{
  /* At most sixteen lanes. Compilers can use POPCNT when it is available. */
#if defined(__GNUC__) || defined(__clang__)
  return (unsigned int)__builtin_popcount(bits);
#else
  bits -= (bits >> 1) & 0x5555u;
  bits = (bits & 0x3333u) + ((bits >> 2) & 0x3333u);
  bits = (bits + (bits >> 4)) & 0x0f0fu;
  return (bits + (bits >> 8)) & 0x1fu;
#endif
}

static inline float volk_ldpc_generic_v_load(const float* p) { return *p; }
static inline void volk_ldpc_generic_v_store(float* p, float v) { *p = v; }
static inline float volk_ldpc_generic_v_add(float a, float b) { return a + b; }
static inline float volk_ldpc_generic_v_sub(float a, float b) { return a - b; }
static inline float volk_ldpc_generic_v_abs(float a) { return fabsf(a); }
static inline float volk_ldpc_generic_v_sign(void) { return -0.0f; }
static inline float volk_ldpc_generic_v_xor(float a, float b)
{
  return volk_ldpc_float(volk_ldpc_bits(a) ^ volk_ldpc_bits(b));
}
static inline float volk_ldpc_generic_v_and(float a, float b)
{
  return volk_ldpc_float(volk_ldpc_bits(a) & volk_ldpc_bits(b));
}
static inline float volk_ldpc_generic_v_or(float a, float b)
{
  return volk_ldpc_float(volk_ldpc_bits(a) | volk_ldpc_bits(b));
}
static inline unsigned int volk_ldpc_generic_v_signbits(float a) { return volk_ldpc_bits(a) >> 31; }
static inline unsigned int volk_ldpc_generic_v_lt0bits(float a) { return a < 0.0f; }
static inline float volk_ldpc_generic_v_ngt0sign(float a) { return a > 0.0f ? 0.0f : -0.0f; }
static inline float volk_ldpc_generic_v_gather(const float* base, const int* i)
{
  return base[*i];
}
static inline void volk_ldpc_generic_v_scatter(float* base, const int* i, float v)
{
  base[*i] = v;
}

static inline float volk_ldpc_generic_v_phi0(float value, const volk_ldpc_phi0_row* table)
{
  /* This guard also handles NaN and protects the C conversion. */
  if (value >= 10.0f) return 0.0f;
  if (!(value > 0.0f)) value = 0.0f;
  int32_t x = (int32_t)(value * 65536.0f);
  if (x < 1) x = 1;
  const uint32_t key = (volk_ldpc_bits((float)x) >> LDPC_PHI0_KEY_SHIFT) - LDPC_PHI0_KEY_BIAS;
  return x >= table[key].thr ? table[key].hi : table[key].lo;
}

#define LDPC_NAME(x) volk_ldpc_generic_##x
#define LDPC_WIDTH 1
#define LDPC_VECTOR float
#include <volk/volk_ldpc_iteration.h>
#undef LDPC_VECTOR
#undef LDPC_WIDTH
#undef LDPC_NAME

#ifdef LV_HAVE_SSE2
#include <emmintrin.h>
#include <xmmintrin.h>

static inline __m128 volk_ldpc_sse2_v_load(const float *p) { return _mm_load_ps(p); }
static inline void volk_ldpc_sse2_v_store(float *p, __m128 v) { _mm_store_ps(p, v); }
static inline __m128 volk_ldpc_sse2_v_add(__m128 a, __m128 b) { return _mm_add_ps(a, b); }
static inline __m128 volk_ldpc_sse2_v_sub(__m128 a, __m128 b) { return _mm_sub_ps(a, b); }
static inline __m128 volk_ldpc_sse2_v_xor(__m128 a, __m128 b) { return _mm_xor_ps(a, b); }
static inline __m128 volk_ldpc_sse2_v_and(__m128 a, __m128 b) { return _mm_and_ps(a, b); }
static inline __m128 volk_ldpc_sse2_v_or(__m128 a, __m128 b) { return _mm_or_ps(a, b); }
static inline __m128 volk_ldpc_sse2_v_sign(void) { return _mm_set1_ps(-0.0f); }
static inline __m128 volk_ldpc_sse2_v_abs(__m128 a) { return _mm_andnot_ps(volk_ldpc_sse2_v_sign(), a); }
static inline unsigned volk_ldpc_sse2_v_signbits(__m128 a) { return (unsigned)_mm_movemask_ps(a); }
static inline unsigned volk_ldpc_sse2_v_lt0bits(__m128 a) { return (unsigned)_mm_movemask_ps(_mm_cmplt_ps(a, _mm_setzero_ps())); }
static inline __m128 volk_ldpc_sse2_v_ngt0sign(__m128 a) { return _mm_and_ps(_mm_cmpngt_ps(a, _mm_setzero_ps()), volk_ldpc_sse2_v_sign()); }

static inline __m128 volk_ldpc_sse2_v_gather(const float *base, const int *i) {
  __m128 l0 = _mm_load_ss(base + i[0]);
  __m128 l1 = _mm_load_ss(base + i[1]);
  __m128 l2 = _mm_load_ss(base + i[2]);
  __m128 l3 = _mm_load_ss(base + i[3]);
  return _mm_movelh_ps(_mm_unpacklo_ps(l0, l1), _mm_unpacklo_ps(l2, l3));
}
static inline void volk_ldpc_sse2_v_scatter(float *base, const int *i, __m128 v) {
  __m128 hi = _mm_movehl_ps(v, v);
  _mm_store_ss(base + i[0], v);
  _mm_store_ss(base + i[1], _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
  _mm_store_ss(base + i[2], hi);
  _mm_store_ss(base + i[3], _mm_shuffle_ps(hi, hi, _MM_SHUFFLE(1, 1, 1, 1)));
}

static inline __m128 volk_ldpc_sse2_v_phi0(__m128 a, const volk_ldpc_phi0_row* table) {
  __m128i xi = _mm_cvttps_epi32(_mm_mul_ps(a, _mm_set1_ps(65536.0f)));
  /* Check the float cutoff directly: out-of-range conversions return
   * INT32_MIN on x86. Clamp the table index, then zero lanes at or above
   * the cutoff. */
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

  __m128 r0 = _mm_loadu_ps((const float *)&table[k0]);
  __m128 r1 = _mm_loadu_ps((const float *)&table[k1]);
  __m128 r2 = _mm_loadu_ps((const float *)&table[k2]);
  __m128 r3 = _mm_loadu_ps((const float *)&table[k3]);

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

#define LDPC_NAME(x) volk_ldpc_sse2_##x
#define LDPC_WIDTH 4
#define LDPC_VECTOR __m128
#include <volk/volk_ldpc_iteration.h>
#undef LDPC_VECTOR
#undef LDPC_WIDTH
#undef LDPC_NAME
#endif

#ifdef LV_HAVE_AVX2
#include <immintrin.h>

static inline __m256 volk_ldpc_avx2_v_load(const float *p) { return _mm256_load_ps(p); }
static inline void volk_ldpc_avx2_v_store(float *p, __m256 v) { _mm256_store_ps(p, v); }
static inline __m256 volk_ldpc_avx2_v_add(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }
static inline __m256 volk_ldpc_avx2_v_sub(__m256 a, __m256 b) { return _mm256_sub_ps(a, b); }
static inline __m256 volk_ldpc_avx2_v_xor(__m256 a, __m256 b) { return _mm256_xor_ps(a, b); }
static inline __m256 volk_ldpc_avx2_v_and(__m256 a, __m256 b) { return _mm256_and_ps(a, b); }
static inline __m256 volk_ldpc_avx2_v_or(__m256 a, __m256 b) { return _mm256_or_ps(a, b); }
static inline __m256 volk_ldpc_avx2_v_sign(void) { return _mm256_set1_ps(-0.0f); }
static inline __m256 volk_ldpc_avx2_v_abs(__m256 a) { return _mm256_andnot_ps(volk_ldpc_avx2_v_sign(), a); }
static inline unsigned volk_ldpc_avx2_v_signbits(__m256 a) { return (unsigned)_mm256_movemask_ps(a); }
static inline unsigned volk_ldpc_avx2_v_lt0bits(__m256 a) {
  return (unsigned)_mm256_movemask_ps(_mm256_cmp_ps(a, _mm256_setzero_ps(), _CMP_LT_OQ));
}
static inline __m256 volk_ldpc_avx2_v_ngt0sign(__m256 a) {
  return _mm256_and_ps(_mm256_cmp_ps(a, _mm256_setzero_ps(), _CMP_NGT_UQ), volk_ldpc_avx2_v_sign());
}

static inline __m256 volk_ldpc_avx2_v_gather(const float *base, const int *i) {
  __m128 lo = _mm_set_ps(base[i[3]], base[i[2]], base[i[1]], base[i[0]]);
  __m128 hi = _mm_set_ps(base[i[7]], base[i[6]], base[i[5]], base[i[4]]);
  return _mm256_set_m128(hi, lo);
}
static inline void volk_ldpc_avx2_v_scatter(float *base, const int *i, __m256 v) {
  float t[8] __attribute__((aligned(32)));
  _mm256_store_ps(t, v);
  for (int l = 0; l < 8; l++) base[i[l]] = t[l];
}

static inline __m256 volk_ldpc_avx2_v_phi0(__m256 a, const volk_ldpc_phi0_row* table) {
  __m256i xi = _mm256_cvttps_epi32(_mm256_mul_ps(a, _mm256_set1_ps(65536.0f)));
  /* x >= SI16(10.0f) = 655360 and the clamp to 1..655359: see volk_ldpc_avx2_v_phi0 in
   * ldpc_simd_sse2.c */
  __m256 big = _mm256_cmp_ps(a, _mm256_set1_ps(10.0f), _CMP_GE_OQ);
  xi = _mm256_min_epi32(_mm256_max_epi32(xi, _mm256_set1_epi32(1)), _mm256_set1_epi32(655359));
  __m256i key = _mm256_sub_epi32(
      _mm256_srli_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(xi)), LDPC_PHI0_KEY_SHIFT),
      _mm256_set1_epi32(LDPC_PHI0_KEY_BIAS));

  int k[8] __attribute__((aligned(32)));
  _mm256_store_si256((__m256i *)k, key);

  __m256 r0 = _mm256_set_m128(_mm_loadu_ps((const float *)&table[k[4]]),
                              _mm_loadu_ps((const float *)&table[k[0]]));
  __m256 r1 = _mm256_set_m128(_mm_loadu_ps((const float *)&table[k[5]]),
                              _mm_loadu_ps((const float *)&table[k[1]]));
  __m256 r2 = _mm256_set_m128(_mm_loadu_ps((const float *)&table[k[6]]),
                              _mm_loadu_ps((const float *)&table[k[2]]));
  __m256 r3 = _mm256_set_m128(_mm_loadu_ps((const float *)&table[k[7]]),
                              _mm_loadu_ps((const float *)&table[k[3]]));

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

#define LDPC_NAME(x) volk_ldpc_avx2_##x
#define LDPC_WIDTH 8
#define LDPC_VECTOR __m256
#include <volk/volk_ldpc_iteration.h>
#undef LDPC_VECTOR
#undef LDPC_WIDTH
#undef LDPC_NAME
#endif

#ifdef LV_HAVE_AVX512F
#include <immintrin.h>

static inline __m512i volk_ldpc_avx512_bits(__m512 v) { return _mm512_castps_si512(v); }
static inline __m512 fl(__m512i v) { return _mm512_castsi512_ps(v); }

static inline __m512 volk_ldpc_avx512_v_load(const float *p) { return _mm512_load_ps(p); }
static inline void volk_ldpc_avx512_v_store(float *p, __m512 v) { _mm512_store_ps(p, v); }
static inline __m512 volk_ldpc_avx512_v_add(__m512 a, __m512 b) { return _mm512_add_ps(a, b); }
static inline __m512 volk_ldpc_avx512_v_sub(__m512 a, __m512 b) { return _mm512_sub_ps(a, b); }
static inline __m512 volk_ldpc_avx512_v_xor(__m512 a, __m512 b) { return fl(_mm512_xor_si512(volk_ldpc_avx512_bits(a), volk_ldpc_avx512_bits(b))); }
static inline __m512 volk_ldpc_avx512_v_and(__m512 a, __m512 b) { return fl(_mm512_and_si512(volk_ldpc_avx512_bits(a), volk_ldpc_avx512_bits(b))); }
static inline __m512 volk_ldpc_avx512_v_or(__m512 a, __m512 b) { return fl(_mm512_or_si512(volk_ldpc_avx512_bits(a), volk_ldpc_avx512_bits(b))); }
static inline __m512 volk_ldpc_avx512_v_sign(void) { return fl(_mm512_set1_epi32((int)0x80000000u)); }
static inline __m512 volk_ldpc_avx512_v_abs(__m512 a) { return fl(_mm512_andnot_si512(volk_ldpc_avx512_bits(volk_ldpc_avx512_v_sign()), volk_ldpc_avx512_bits(a))); }
static inline unsigned volk_ldpc_avx512_v_signbits(__m512 a) { return (unsigned)_mm512_test_epi32_mask(volk_ldpc_avx512_bits(a), volk_ldpc_avx512_bits(volk_ldpc_avx512_v_sign())); }
static inline unsigned volk_ldpc_avx512_v_lt0bits(__m512 a) { return (unsigned)_mm512_cmp_ps_mask(a, _mm512_setzero_ps(), _CMP_LT_OQ); }
static inline __m512 volk_ldpc_avx512_v_ngt0sign(__m512 a) {
  __mmask16 m = _mm512_cmp_ps_mask(a, _mm512_setzero_ps(), _CMP_NGT_UQ);
  return fl(_mm512_maskz_mov_epi32(m, volk_ldpc_avx512_bits(volk_ldpc_avx512_v_sign())));
}

static inline __m512 volk_ldpc_avx512_v_gather(const float *base, const int *i) {
  return _mm512_i32gather_ps(_mm512_loadu_si512((const void *)i), base, 4);
}
static inline void volk_ldpc_avx512_v_scatter(float *base, const int *i, __m512 v) {
  _mm512_i32scatter_ps(base, _mm512_loadu_si512((const void *)i), v, 4);
}

static inline __m512 volk_ldpc_avx512_v_phi0(__m512 a, const volk_ldpc_phi0_row* table) {
  __m512i xi = _mm512_cvttps_epi32(_mm512_mul_ps(a, _mm512_set1_ps(65536.0f)));
  /* x >= SI16(10.0f) = 655360 and the clamp to 1..655359: see volk_ldpc_avx512_v_phi0 in
   * ldpc_simd_sse2.c */
  __mmask16 big = _mm512_cmp_ps_mask(a, _mm512_set1_ps(10.0f), _CMP_GE_OQ);
  xi = _mm512_min_epi32(_mm512_max_epi32(xi, _mm512_set1_epi32(1)), _mm512_set1_epi32(655359));
  __m512i key = _mm512_sub_epi32(
      _mm512_srli_epi32(volk_ldpc_avx512_bits(_mm512_cvtepi32_ps(xi)), LDPC_PHI0_KEY_SHIFT),
      _mm512_set1_epi32(LDPC_PHI0_KEY_BIAS));
  __m512i ix = _mm512_slli_epi32(key, 2);
  const float *lf = (const float *)table;
  __m512i thr = _mm512_i32gather_epi32(ix, (const int *)lf, 4);
  __m512 lo = _mm512_i32gather_ps(ix, lf + 1, 4);
  __m512 hi = _mm512_i32gather_ps(ix, lf + 2, 4);
  __mmask16 ge = _mm512_cmp_epi32_mask(xi, thr, _MM_CMPINT_GE); /* x >= thr: past the step */
  __m512 res = _mm512_mask_blend_ps(ge, lo, hi);
  return _mm512_maskz_mov_ps((__mmask16)~big, res);
}

#define LDPC_NAME(x) volk_ldpc_avx512_##x
#define LDPC_WIDTH 16
#define LDPC_VECTOR __m512
#include <volk/volk_ldpc_iteration.h>
#undef LDPC_VECTOR
#undef LDPC_WIDTH
#undef LDPC_NAME
#endif

#ifdef LV_HAVE_NEONV8
#include <arm_neon.h>

static inline uint32x4_t volk_ldpc_neon_u(float32x4_t v) { return vreinterpretq_u32_f32(v); }
static inline float32x4_t volk_ldpc_neon_f(uint32x4_t v) { return vreinterpretq_f32_u32(v); }

static inline float32x4_t volk_ldpc_neon_v_load(const float *p) { return vld1q_f32(p); }
static inline void volk_ldpc_neon_v_store(float *p, float32x4_t v) { vst1q_f32(p, v); }
static inline float32x4_t volk_ldpc_neon_v_add(float32x4_t a, float32x4_t b) { return vaddq_f32(a, b); }
static inline float32x4_t volk_ldpc_neon_v_sub(float32x4_t a, float32x4_t b) { return vsubq_f32(a, b); }
static inline float32x4_t volk_ldpc_neon_v_xor(float32x4_t a, float32x4_t b) { return volk_ldpc_neon_f(veorq_u32(volk_ldpc_neon_u(a), volk_ldpc_neon_u(b))); }
static inline float32x4_t volk_ldpc_neon_v_and(float32x4_t a, float32x4_t b) { return volk_ldpc_neon_f(vandq_u32(volk_ldpc_neon_u(a), volk_ldpc_neon_u(b))); }
static inline float32x4_t volk_ldpc_neon_v_or(float32x4_t a, float32x4_t b) { return volk_ldpc_neon_f(vorrq_u32(volk_ldpc_neon_u(a), volk_ldpc_neon_u(b))); }
static inline float32x4_t volk_ldpc_neon_v_sign(void) { return volk_ldpc_neon_f(vdupq_n_u32(0x80000000u)); }
static inline float32x4_t volk_ldpc_neon_v_abs(float32x4_t a) { return volk_ldpc_neon_f(vbicq_u32(volk_ldpc_neon_u(a), vdupq_n_u32(0x80000000u))); }
static inline unsigned lanebits(uint32x4_t m) { /* m lanes are all-ones or zero */
  uint32x4_t s = vshrq_n_u32(m, 31);
  return vgetq_lane_u32(s, 0) | (vgetq_lane_u32(s, 1) << 1) | (vgetq_lane_u32(s, 2) << 2) |
         (vgetq_lane_u32(s, 3) << 3);
}
static inline unsigned volk_ldpc_neon_v_signbits(float32x4_t a) { return lanebits(volk_ldpc_neon_u(a)); } /* the top bit is the sign */
static inline unsigned volk_ldpc_neon_v_lt0bits(float32x4_t a) { return lanebits(vcltq_f32(a, vdupq_n_f32(0.0f))); }
static inline float32x4_t volk_ldpc_neon_v_ngt0sign(float32x4_t a) {
  return volk_ldpc_neon_f(vandq_u32(vmvnq_u32(vcgtq_f32(a, vdupq_n_f32(0.0f))), vdupq_n_u32(0x80000000u)));
}

static inline float32x4_t volk_ldpc_neon_v_gather(const float *base, const int *i) {
  float t[4] = {base[i[0]], base[i[1]], base[i[2]], base[i[3]]};
  return vld1q_f32(t);
}
static inline void volk_ldpc_neon_v_scatter(float *base, const int *i, float32x4_t v) {
  float t[4];
  vst1q_f32(t, v);
  base[i[0]] = t[0];
  base[i[1]] = t[1];
  base[i[2]] = t[2];
  base[i[3]] = t[3];
}

static inline float32x4_t volk_ldpc_neon_v_phi0(float32x4_t a, const volk_ldpc_phi0_row* table) {
  int32x4_t xi = vcvtq_s32_f32(vmulq_f32(a, vdupq_n_f32(65536.0f)));
  /* FCVTZS saturates large positive inputs and converts NaN to zero. */
  uint32x4_t big = vcgeq_s32(xi, vdupq_n_s32(655360));
  xi = vminq_s32(vmaxq_s32(xi, vdupq_n_s32(1)), vdupq_n_s32(655359));
  uint32x4_t key = vsubq_u32(vshrq_n_u32(volk_ldpc_neon_u(vcvtq_f32_s32(xi)), LDPC_PHI0_KEY_SHIFT),
                             vdupq_n_u32(LDPC_PHI0_KEY_BIAS));
  uint32_t k[4];
  vst1q_u32(k, key);
  int32_t th[4] = {table[k[0]].thr, table[k[1]].thr, table[k[2]].thr, table[k[3]].thr};
  float lo[4] = {table[k[0]].lo, table[k[1]].lo, table[k[2]].lo, table[k[3]].lo};
  float hi[4] = {table[k[0]].hi, table[k[1]].hi, table[k[2]].hi, table[k[3]].hi};
  uint32x4_t ge = vcgeq_s32(xi, vld1q_s32(th));
  float32x4_t res = vbslq_f32(ge, vld1q_f32(hi), vld1q_f32(lo));
  return volk_ldpc_neon_f(vbicq_u32(volk_ldpc_neon_u(res), big));
}

#define LDPC_NAME(x) volk_ldpc_neon_##x
#define LDPC_WIDTH 4
#define LDPC_VECTOR float32x4_t
#include <volk/volk_ldpc_iteration.h>
#undef LDPC_VECTOR
#undef LDPC_WIDTH
#undef LDPC_NAME
#endif

#undef LDPC_PHI0_KEY_SHIFT
#undef LDPC_PHI0_KEY_BIAS

#endif
