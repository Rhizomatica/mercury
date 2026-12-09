/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "ldpc_simd.h"

#if !defined(MERCURY_NO_SIMD) && defined(__SSE2__)
#define LV_HAVE_SSE2 1
#define VOLK_LDPC_LANES 4
#define VOLK_KERNEL(name) name##_a_sse2
#include "ldpc_simd_volk.h"

static const struct ldpc_simd_ops ops = {"sse2", VOLK_LDPC_LANES, volk_phi0_batch, volk_decode};
const struct ldpc_simd_ops *ldpc_simd_get_sse2(void) { return &ops; }
#else
const struct ldpc_simd_ops *ldpc_simd_get_sse2(void) { return NULL; }
#endif
