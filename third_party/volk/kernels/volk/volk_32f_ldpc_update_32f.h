/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#ifndef INCLUDED_VOLK_32F_LDPC_UPDATE_32F
#define INCLUDED_VOLK_32F_LDPC_UPDATE_32F

#include <volk/volk_ldpc_impl.h>

/* Runs one flooding sum-product iteration over degree groups. The
 * caller owns graph construction, workspace, convergence and output order.
 * Aligned implementations require 64-byte-aligned message, scratch, input
 * and posterior arrays. The counters and layout use their natural alignment.
 * Negative_data is nonzero when a marked data posterior is negative.
 * Lanes must be in [1, 16]. Other widths use the generic implementation. */

#ifdef LV_HAVE_GENERIC
static inline void volk_32f_ldpc_update_32f_generic(
    unsigned int* satisfied,
    unsigned int* negative_data,
    float* vm,
    float* cm,
    float* posterior,
    float* scratch,
    const float* input,
    const volk_ldpc_layout* layout)
{
    volk_ldpc_generic_update(satisfied, negative_data, vm, cm, posterior, scratch, input, layout);
}
#endif

#ifdef LV_HAVE_SSE2
static inline void volk_32f_ldpc_update_32f_a_sse2(
    unsigned int* satisfied,
    unsigned int* negative_data,
    float* vm,
    float* cm,
    float* posterior,
    float* scratch,
    const float* input,
    const volk_ldpc_layout* layout)
{
    volk_ldpc_sse2_update(satisfied, negative_data, vm, cm, posterior, scratch, input, layout);
}
#endif

#ifdef LV_HAVE_AVX2
static inline void volk_32f_ldpc_update_32f_a_avx2(
    unsigned int* satisfied,
    unsigned int* negative_data,
    float* vm,
    float* cm,
    float* posterior,
    float* scratch,
    const float* input,
    const volk_ldpc_layout* layout)
{
    volk_ldpc_avx2_update(satisfied, negative_data, vm, cm, posterior, scratch, input, layout);
}
#endif

#ifdef LV_HAVE_AVX512F
static inline void volk_32f_ldpc_update_32f_a_avx512f(
    unsigned int* satisfied,
    unsigned int* negative_data,
    float* vm,
    float* cm,
    float* posterior,
    float* scratch,
    const float* input,
    const volk_ldpc_layout* layout)
{
    volk_ldpc_avx512_update(satisfied, negative_data, vm, cm, posterior, scratch, input, layout);
}
#endif

#ifdef LV_HAVE_NEONV8
static inline void volk_32f_ldpc_update_32f_a_neonv8(
    unsigned int* satisfied,
    unsigned int* negative_data,
    float* vm,
    float* cm,
    float* posterior,
    float* scratch,
    const float* input,
    const volk_ldpc_layout* layout)
{
    volk_ldpc_neon_update(satisfied, negative_data, vm, cm, posterior, scratch, input, layout);
}
#endif

#endif
