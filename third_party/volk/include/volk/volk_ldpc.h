/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#ifndef INCLUDED_VOLK_LDPC
#define INCLUDED_VOLK_LDPC

#include <stdint.h>

/* For each degree group, messages are indexed by [block][edge][lane].
 * The final block contains nlast real nodes and may contain dummy lanes. */
typedef struct volk_ldpc_group {
    int deg, nvec, nlast;
    int pos;   /* first check message */
    int qbase; /* first posterior and input sample */
    int ibase; /* first variable-side edge index */
} volk_ldpc_group;

typedef struct volk_ldpc_phi0_row {
    int32_t thr;
    float lo, hi;
    int32_t pad;
} volk_ldpc_phi0_row;

/* Read-only layout for one flooding sum-product iteration. Input and
 * posterior arrays use variable-group order. Every edge index addresses
 * both message arrays; padded variable lanes share an extra dummy slot.
 * The check-side padding has its own message slots. */
typedef struct volk_ldpc_layout {
    const volk_ldpc_group* check_groups;
    const volk_ldpc_group* variable_groups;
    const int* edge_indices;
    const unsigned int* data_masks;
    const volk_ldpc_phi0_row* phi0;
    int ncheck_groups;
    int nvariable_groups;
    int lanes;
} volk_ldpc_layout;

#endif
