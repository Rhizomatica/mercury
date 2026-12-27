/*
  FILE...: ldpc_stock_ref.h -- the stock sum-product LDPC decoder, as a
  reference for tests only.

  Mercury's library decodes with the flat-array decoder (ldpc_flat.c) only.
  The stock implementation it replaced lives here, out of the library, so
  that test_ldpc_flat can compare the two bit for bit on every code and
  kernel.  Same arithmetic, same order, same phi0() as the library's
  ldpc_flat.c; the graph is built by the library's init_c_v_nodes().

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: GPL-3.0-or-later
*/
#ifndef LDPC_STOCK_REF_H
#define LDPC_STOCK_REF_H

#include <stdint.h>

struct LDPC;

/* Same contract and results as the library's run_ldpc_decoder() before the
 * one-decoder change.  A reference, not a decoder to ship. */
int stock_run_ldpc_decoder(struct LDPC *ldpc, uint8_t out_char[], float input[],
                           int *parityCheckCount);

#endif
