/*
 * Mercury adapter for VOLK's fused sum-product iteration.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "ldpc_simd.h"

#ifdef MERCURY_LDPC_VOLK
#include <stdio.h>
#include <volk/volk.h>

#if defined(MERCURY_LDPC_VOLK_AVX2)
#if !defined(LV_HAVE_AVX2)
#error The installed VOLK headers must use the AVX2 static dispatch machine
#endif
#define VOLK_LDPC_LANES 8
#elif defined(MERCURY_LDPC_VOLK_SSE2)
#if !defined(LV_HAVE_SSE2) || defined(LV_HAVE_SSE3) || defined(LV_HAVE_AVX)
#error The installed VOLK headers must use the SSE2 static dispatch machine
#endif
#define VOLK_LDPC_LANES 4
#elif defined(MERCURY_LDPC_VOLK_NEON)
#if !defined(__aarch64__) || !defined(LV_HAVE_NEONV8)
#error The installed VOLK headers must use the AArch64 NEON static dispatch machine
#endif
#define VOLK_LDPC_LANES 4
#else
#if defined(LV_HAVE_AVX2) || defined(LV_HAVE_NEONV8) || defined(LV_HAVE_SSE2)
#error The installed VOLK headers must use the generic static dispatch machine
#endif
#define VOLK_LDPC_LANES 1
#endif

static void volk_phi0_batch(const float *in, float *out, int n) {
  volk_32f_ldpc_phi0_32f_a(out, in, ldpc_phi0_lut, (unsigned int)n);
}

static inline void volk_iterate(struct ldpc_simd *s, unsigned int *satisfied,
                                unsigned int *negative_data) {
  const volk_ldpc_layout layout = {
      .check_groups = s->cg,
      .variable_groups = s->vg,
      .edge_indices = s->gidx,
      .data_masks = s->databits,
      .phi0 = ldpc_phi0_lut,
      .ncheck_groups = s->ncg,
      .nvariable_groups = s->nvg,
      .lanes = VOLK_LDPC_LANES,
  };
  volk_32f_ldpc_update_32f_a(satisfied, negative_data, s->vm, s->cm, s->q,
                             s->cbuf, s->inp, &layout);
}

#define KNAME(x) volk_##x
#define LDPC_SIMD_WIDTH(s) VOLK_LDPC_LANES
#include "ldpc_simd_decode.h"

static const struct ldpc_simd_ops ops = {
    "volk", VOLK_LDPC_LANES, volk_phi0_batch, volk_decode,
};

const struct ldpc_simd_ops *ldpc_simd_get_volk(void) { return &ops; }
#else
const struct ldpc_simd_ops *ldpc_simd_get_volk(void) { return NULL; }
#endif
