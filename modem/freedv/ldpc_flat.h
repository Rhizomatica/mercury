/*
  FILE...: ldpc_flat.h

  The sum-product LDPC decoder of mpdecode_core.c on flat arrays
  (docs/LDPC-FAST-FINDINGS.md).  The same arithmetic in the same order, so
  out_char, the iteration count and *parityCheckCount are bit-identical to
  run_ldpc_decoder(); only the memory layout changes: messages in arrays in
  check-node order, an index table for the variable-node side, and a
  workspace built once per LDPC instance instead of two allocations per node
  on every decode.  On top of that layout, SIMD kernels (ldpc_simd.h) that do
  the same operations on several nodes of equal degree at a time.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#ifndef LDPC_FLAT_H
#define LDPC_FLAT_H

#include <stddef.h>
#include <stdint.h>

#include "mpdecode_core.h"

struct ldpc_flat;

/* Build the decoder's graph and workspace for this LDPC instance (the graph
 * is derived with the stock init_c_v_nodes(), so it is the stock graph).
 * Returns NULL if the graph is not one the flat layout reproduces exactly
 * (or on allocation failure); the caller then fails the open: there is no
 * second decoder. */
struct ldpc_flat *ldpc_flat_new(struct LDPC *ldpc);

/* Build the instance's decoder, once, at open: ldpc->flat = ldpc_flat_new().
 * Returns 1 when the instance can decode, 0 when the graph cannot be built
 * or memory ran out (the caller then fails the open: there is no second
 * decoder to fall back to).  Calling it again returns the same decoder. */
int ldpc_flat_attach(struct LDPC *ldpc);
/* Free the instance's decoder (the instance is going away). */
void ldpc_flat_detach(struct LDPC *ldpc);

/* The same, with the kernel named: "scalar" (the plain C loop, on every
 * CPU), "sse2", "avx2", "avx512", "neon" (aarch64 only), or "auto" (NULL =
 * auto): the first of avx2, avx512, sse2, neon that this build has and this
 * CPU runs, else the scalar loop. "volk" selects the preferred available SIMD
 * kernel explicitly. The reported name identifies its instruction set.  Every kernel gives the same results bit for
 * bit.  A kernel asked for by name that is not available, or whose tables
 * cannot be allocated, gives NULL; auto then falls back to the scalar loop.  This
 * call is how a test forces each path: the decoder reads no environment
 * variable and keeps no process-wide state. */
struct ldpc_flat *ldpc_flat_new_variant(struct LDPC *ldpc, const char *name);
/* The kernels available here, "scalar" first; returns how many (<= max). */
int ldpc_flat_variants(const char *names[], int max);
const char *ldpc_flat_variant(const struct ldpc_flat *f);
const char *ldpc_flat_kernel_name(const struct ldpc_flat *f);
/* A kernel's phi0 over n floats (n a multiple of 16, arrays 64-byte aligned);
 * 0 if there is no such kernel here.  "scalar" runs phi0() itself.  Test hook. */
int ldpc_flat_phi0_batch(const char *name, const float *in, float *out, int n);
void ldpc_flat_free(struct ldpc_flat *f);

/* Same contract and results as run_ldpc_decoder(ldpc, ...), with the
 * same ldpc the flat decoder was built from.  posterior, when not NULL,
 * receives the decoder's last soft value of each of the CodeLength bits
 * (positive: 0); run_ldpc_decoder() passes NULL.  Does not allocate.  Not
 * reentrant on one ldpc_flat (the workspace is shared). */
int ldpc_flat_decode(struct ldpc_flat *f, struct LDPC *ldpc, uint8_t out_char[],
                     float input[], int *parityCheckCount, float *posterior);

/* The codeword length, and the padded edge count of the SIMD layout (0 for
 * the scalar loop): test hooks. */
int ldpc_flat_n(const struct ldpc_flat *f);
int ldpc_flat_simd_p(const struct ldpc_flat *f);
/* Heap bytes this instance holds (its own allocations, the allocator's
 * overhead not counted): a test hook, and how docs/LDPC-FAST-FINDINGS.md
 * (Memory) gets its figures. */
size_t ldpc_flat_bytes(const struct ldpc_flat *f);
/* How many decodes this instance has run (the tests use it to see that the
 * switch reaches the decoder: the results alone cannot tell). */
long ldpc_flat_decodes(const struct ldpc_flat *f);

#endif
