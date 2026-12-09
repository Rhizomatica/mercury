/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "ldpc_simd.h"

#if !defined(MERCURY_NO_SIMD) && defined(__AVX2__)
#define LV_HAVE_AVX2 1
#define VOLK_LDPC_LANES 8
#define VOLK_KERNEL(name) name##_a_avx2
#include "ldpc_simd_volk.h"

static const struct ldpc_simd_ops ops = {"avx2", VOLK_LDPC_LANES, volk_phi0_batch, volk_decode};
const struct ldpc_simd_ops *ldpc_simd_get_avx2(void) { return &ops; }
#else
const struct ldpc_simd_ops *ldpc_simd_get_avx2(void) { return NULL; }
#endif
