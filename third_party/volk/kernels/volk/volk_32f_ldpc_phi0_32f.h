/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#ifndef INCLUDED_VOLK_32F_LDPC_PHI0_32F
#define INCLUDED_VOLK_32F_LDPC_PHI0_32F

#include <volk/volk_ldpc_impl.h>

/* Applies the fixed-point table used by the LDPC iteration. An input
 * at or above 10 produces zero. Nonpositive inputs and NaNs use the low
 * end of the table. The table contains 1280 rows keyed by the exponent
 * and high mantissa bits of the positive fixed-point argument. */

#ifdef LV_HAVE_GENERIC
static inline void volk_32f_ldpc_phi0_32f_generic(
    float* out,
    const float* in,
    const volk_ldpc_phi0_row* table,
    unsigned int num_points)
{
    volk_ldpc_generic_phi0(out, in, table, num_points);
}
#endif

#ifdef LV_HAVE_SSE2
static inline void volk_32f_ldpc_phi0_32f_a_sse2(
    float* out,
    const float* in,
    const volk_ldpc_phi0_row* table,
    unsigned int num_points)
{
    volk_ldpc_sse2_phi0(out, in, table, num_points);
}
#endif

#ifdef LV_HAVE_AVX2
static inline void volk_32f_ldpc_phi0_32f_a_avx2(
    float* out,
    const float* in,
    const volk_ldpc_phi0_row* table,
    unsigned int num_points)
{
    volk_ldpc_avx2_phi0(out, in, table, num_points);
}
#endif

#ifdef LV_HAVE_AVX512F
static inline void volk_32f_ldpc_phi0_32f_a_avx512f(
    float* out,
    const float* in,
    const volk_ldpc_phi0_row* table,
    unsigned int num_points)
{
    volk_ldpc_avx512_phi0(out, in, table, num_points);
}
#endif

#ifdef LV_HAVE_NEONV8
static inline void volk_32f_ldpc_phi0_32f_a_neonv8(
    float* out,
    const float* in,
    const volk_ldpc_phi0_row* table,
    unsigned int num_points)
{
    volk_ldpc_neon_phi0(out, in, table, num_points);
}
#endif

#endif
