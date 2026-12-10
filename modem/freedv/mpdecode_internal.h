/*
  FILE...: mpdecode_internal.h

  What mpdecode_core.c keeps and the flat decoder (ldpc_flat.c,
  ldpc_simd_layout.c, the kernels) must agree with it on, in one place:
  the node structures init_c_v_nodes() fills, and the constants of the
  early-stop rule.  Not part of the decoder's interface (mpdecode_core.h).

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#ifndef MPDECODE_INTERNAL_H
#define MPDECODE_INTERNAL_H

#include <stdint.h>

// c_nodes will be an array of NumberParityBits of struct c_node
// Each c_node contains an array of <degree> c_sub_node elements
// This structure reduces the indexing calclations in SumProduct()

struct c_sub_node {  // Order is important here to keep total size small.
  uint16_t index;    // Values from H_rows (except last 2 entries)
  uint16_t socket;   // The socket number at the v_node
  float message;     // modified during operation!
};

struct c_node {
  int degree;  // A count of elements in the following arrays
  struct c_sub_node *subs;
};

// v_nodes will be an array of CodeLength of struct v_node

struct v_sub_node {
  uint16_t index;   //    the index of a c_node it is connected to
                    //    Filled with values from H_cols (except last 2 entries)
  uint16_t socket;  //    socket number at the c_node
  float message;    //    Loaded with input data
                    //    modified during operation!
  uint8_t sign;     //    1 if input is negative
                    //    modified during operation!
};

struct v_node {
  int degree;  // A count of ???
  float initial_value;
  struct v_sub_node *subs;
};

/* Builds the graph (and the stock decoder's per-node arrays) of a code;
 * ldpc_flat.c calls it to get exactly the stock graph.  Returns 0 on
 * allocation failure (the caller frees any subnodes already allocated). */
int init_c_v_nodes(struct c_node *c_nodes, int shift, int NumberParityBits,
                    int max_row_weight, uint16_t *H_rows, int H1,
                    int CodeLength, struct v_node *v_nodes, int NumberRowsHcols,
                    uint16_t *H_cols, int max_col_weight, int dec_type,
                    float *input);

/* The early-stop rule's constants (the reasoning and the measurements are
 * in tests/modem/ldpc_stock_ref.c).  The flat decoder and its kernels stop
 * on the same ones; test_ldpc_flat compares them with it on. */
#define STALL_MIN_ITERS 15
#define STALL_ITERS 10
#define STALL_FRAC 0.70f

#endif
