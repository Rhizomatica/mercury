/*
  FILE...: ldpc_simd_neon.c

  NEON, 4 lanes (float32x4_t), of the decoder in ldpc_simd_kernel.h, for
  aarch64 only.  32-bit ARM does not get this kernel: ARMv7 Advanced SIMD
  always flushes denormals to zero while the scalar VFP code on Linux does
  not, so the results of a lane and of the plain C loop could differ, and the
  identity tests have only been run on aarch64.  There the plain C loop runs.
  Compiled with -ffp-contract=off.  The vector adds and subtracts are separate
  instructions (vaddq_f32, vsubq_f32), never vmlaq/vfmaq, so each lane does
  the scalar's operations.  Lookups of the phi0 table and gather/scatter are
  per-lane scalar code.  Where the identity test has run with this kernel:
  an earlier version of it on a Raspberry Pi 3B+, the present test_ldpc_flat
  on Apple Silicon and under qemu-aarch64; not yet on a Cortex-A since the
  codeword stop went in (docs/LDPC-FAST-FINDINGS.md, Caveats).

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_simd.h"

#if defined(__aarch64__)
#include <arm_neon.h>

#define W 4
#define KNAME(x) neon_##x
typedef float32x4_t V;

static inline uint32x4_t u(V v) { return vreinterpretq_u32_f32(v); }
static inline V f(uint32x4_t v) { return vreinterpretq_f32_u32(v); }

static inline V v_load(const float *p) { return vld1q_f32(p); }
static inline void v_store(float *p, V v) { vst1q_f32(p, v); }
static inline V v_add(V a, V b) { return vaddq_f32(a, b); }
static inline V v_sub(V a, V b) { return vsubq_f32(a, b); }
static inline V v_xor(V a, V b) { return f(veorq_u32(u(a), u(b))); }
static inline V v_and(V a, V b) { return f(vandq_u32(u(a), u(b))); }
static inline V v_or(V a, V b) { return f(vorrq_u32(u(a), u(b))); }
static inline V v_sign(void) { return f(vdupq_n_u32(0x80000000u)); }
static inline V v_abs(V a) { return f(vbicq_u32(u(a), vdupq_n_u32(0x80000000u))); }
static inline unsigned lanebits(uint32x4_t m) { /* m lanes are all-ones or zero */
  uint32x4_t s = vshrq_n_u32(m, 31);
  return vgetq_lane_u32(s, 0) | (vgetq_lane_u32(s, 1) << 1) | (vgetq_lane_u32(s, 2) << 2) |
         (vgetq_lane_u32(s, 3) << 3);
}
static inline unsigned v_signbits(V a) { return lanebits(u(a)); } /* the top bit is the sign */
static inline unsigned v_lt0bits(V a) { return lanebits(vcltq_f32(a, vdupq_n_f32(0.0f))); }
static inline V v_ngt0sign(V a) {
  return f(vandq_u32(vmvnq_u32(vcgtq_f32(a, vdupq_n_f32(0.0f))), vdupq_n_u32(0x80000000u)));
}

static inline V v_gather(const float *base, const int *i) {
  float t[4] = {base[i[0]], base[i[1]], base[i[2]], base[i[3]]};
  return vld1q_f32(t);
}
static inline void v_scatter(float *base, const int *i, V v) {
  float t[4];
  vst1q_f32(t, v);
  base[i[0]] = t[0];
  base[i[1]] = t[1];
  base[i[2]] = t[2];
  base[i[3]] = t[3];
}

static inline V v_phi0(V a) {
  int32x4_t xi = vcvtq_s32_f32(vmulq_f32(a, vdupq_n_f32(65536.0f)));
  /* x >= SI16(10.0f), as integers (vcvtq saturates, as the scalar fcvtzs does) */
  uint32x4_t big = vcgeq_s32(xi, vdupq_n_s32(655360));
  xi = vminq_s32(vmaxq_s32(xi, vdupq_n_s32(1)), vdupq_n_s32(655359));
  uint32x4_t key = vsubq_u32(vshrq_n_u32(u(vcvtq_f32_s32(xi)), LDPC_PHI0_KEY_SHIFT),
                             vdupq_n_u32(LDPC_PHI0_KEY_BIAS));
  uint32_t k[4];
  vst1q_u32(k, key);
  int32_t th[4] = {ldpc_phi0_lut[k[0]].thr, ldpc_phi0_lut[k[1]].thr, ldpc_phi0_lut[k[2]].thr, ldpc_phi0_lut[k[3]].thr};
  float lo[4] = {ldpc_phi0_lut[k[0]].lo, ldpc_phi0_lut[k[1]].lo, ldpc_phi0_lut[k[2]].lo, ldpc_phi0_lut[k[3]].lo};
  float hi[4] = {ldpc_phi0_lut[k[0]].hi, ldpc_phi0_lut[k[1]].hi, ldpc_phi0_lut[k[2]].hi, ldpc_phi0_lut[k[3]].hi};
  uint32x4_t ge = vcgeq_s32(xi, vld1q_s32(th));
  V res = vbslq_f32(ge, vld1q_f32(hi), vld1q_f32(lo));
  return f(vbicq_u32(u(res), big));
}

#include "ldpc_simd_kernel.h"

static const struct ldpc_simd_ops ops = {"neon", W, neon_phi0_batch, neon_decode};
const struct ldpc_simd_ops *ldpc_simd_get_neon(void) { return &ops; }

#else
const struct ldpc_simd_ops *ldpc_simd_get_neon(void) { return NULL; }
#endif
