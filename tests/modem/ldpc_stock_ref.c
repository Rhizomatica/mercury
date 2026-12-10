/*
  FILE...: ldpc_stock_ref.c -- the stock sum-product LDPC decoder, for tests.

  See ldpc_stock_ref.h.  This is the decoder Mercury shipped before the
  flat-array one became the only path (docs/LDPC-FAST-FINDINGS.md); it is
  built only into the tests and only as the reference test_ldpc_flat
  compares against.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: GPL-3.0-or-later
*/
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug_alloc.h"
#include "ldpc_stock_ref.h"
#include "mpdecode_core.h"
#include "mpdecode_internal.h"
#include "phi0.h"

static int decisions_are_codeword(const struct c_node c_nodes[],
                                  int NumberParityBits,
                                  const char DecodedBits[]) {
  for (int j = 0; j < NumberParityBits; j++) {
    int par = 0;
    for (int i = 0; i < c_nodes[j].degree; i++)
      par ^= DecodedBits[c_nodes[j].subs[i].index];
    if (par) return 0;
  }
  return 1;
}

static int SumProductStall(int *parityCheckCount, char DecodedBits[],
                           struct c_node c_nodes[], struct v_node v_nodes[],
                           int CodeLength, int NumberParityBits, int max_iter,
                           float r_scale_factor, float q_scale_factor,
                           int data[], int early_stop) {
  int best_ssum = -1, best_iter = 0;
  int result;
  int bitErrors;
  int i, j, iter;
  float phi_sum;
  int sign;
  float temp_sum;
  float Qi;
  int ssum;

  result = max_iter;
  for (iter = 0; iter < max_iter; iter++) {
    for (i = 0; i < CodeLength; i++) DecodedBits[i] = 0;  // Clear each pass!
    bitErrors = 0;

    /* update r */
    ssum = 0;
    for (j = 0; j < NumberParityBits; j++) {
      sign = v_nodes[c_nodes[j].subs[0].index]
                 .subs[c_nodes[j].subs[0].socket]
                 .sign;
      phi_sum = v_nodes[c_nodes[j].subs[0].index]
                    .subs[c_nodes[j].subs[0].socket]
                    .message;

      for (i = 1; i < c_nodes[j].degree; i++) {
        // Compiler should optomize this but write the best we can to start
        // from.
        struct c_sub_node *cp = &c_nodes[j].subs[i];
        struct v_sub_node *vp = &v_nodes[cp->index].subs[cp->socket];
        phi_sum += vp->message;
        sign ^= vp->sign;
      }

      if (sign == 0) ssum++;

      for (i = 0; i < c_nodes[j].degree; i++) {
        struct c_sub_node *cp = &c_nodes[j].subs[i];
        struct v_sub_node *vp = &v_nodes[cp->index].subs[cp->socket];
        if (sign ^ vp->sign) {
          cp->message = -phi0(phi_sum - vp->message);  // *r_scale_factor;
        } else
          cp->message = phi0(phi_sum - vp->message);  // *r_scale_factor;
      }
    }

    /* update q */
    for (i = 0; i < CodeLength; i++) {
      /* first compute the LLR */
      Qi = v_nodes[i].initial_value;
      for (j = 0; j < v_nodes[i].degree; j++) {
        struct v_sub_node *vp = &v_nodes[i].subs[j];
        Qi += c_nodes[vp->index].subs[vp->socket].message;
      }

      /* make hard decision */
      if (Qi < 0) {
        DecodedBits[i] = 1;
      }

      /* now subtract to get the extrinsic information */
      for (j = 0; j < v_nodes[i].degree; j++) {
        struct v_sub_node *vp = &v_nodes[i].subs[j];
        temp_sum = Qi - c_nodes[vp->index].subs[vp->socket].message;

        vp->message = phi0(fabs(temp_sum));  // *q_scale_factor;
        if (temp_sum > 0)
          vp->sign = 0;
        else
          vp->sign = 1;
      }
    }

    /* count data bit errors, assuming that it is systematic */
    for (i = 0; i < CodeLength - NumberParityBits; i++)
      if (DecodedBits[i] != data[i]) bitErrors++;

    /* Halt if zero errors */
    if (bitErrors == 0) {
      /* Report the parity of these decisions, as the flat decoder does
       * (ldpc_cw_count_bits): one meaning for "the count" in both.  Both
       * differ from 1.9.28 here, whose count was left unwritten on this
       * stop. */
      int satisfied = 0;
      for (j = 0; j < NumberParityBits; j++) {
        int par = 0;
        for (i = 0; i < c_nodes[j].degree; i++)
          par ^= DecodedBits[c_nodes[j].subs[i].index];
        satisfied += par == 0;
      }
      *parityCheckCount = satisfied;
      result = iter + 1;
      break;
    }

    // count the number of PC satisfied and exit if all OK
    *parityCheckCount = ssum;
    if (ssum == NumberParityBits) {
      result = iter + 1;
      break;
    }

    /* ssum is counted from the signs of the messages into the checks, not
     * from the decisions just made: it trails them by an iteration or more
     * and can stay a check or two short for good while every decision is
     * right, running the decode to max_iter and reporting a codeword as
     * short of one (modem/psk drops a frame on that count).  So the
     * decisions themselves stop the decode too. */
    if (decisions_are_codeword(c_nodes, NumberParityBits, DecodedBits)) {
      *parityCheckCount = NumberParityBits;
      result = iter + 1;
      break;
    }

    if (early_stop) {
      if (ssum > best_ssum) {
        best_ssum = ssum;
        best_iter = iter;
      }
      if (iter + 1 >= STALL_MIN_ITERS && iter - best_iter >= STALL_ITERS &&
          (float)best_ssum < STALL_FRAC * (float)NumberParityBits) {
        result = iter + 1;
        break;
      }
    }
  }

  return (result);
}

int stock_run_ldpc_decoder(struct LDPC *ldpc, uint8_t out_char[], float input[],
                     int *parityCheckCount) {
  int max_iter, dec_type;
  float q_scale_factor, r_scale_factor;
  int max_row_weight, max_col_weight;
  int CodeLength, NumberParityBits, NumberRowsHcols, shift, H1;
  int i;
  struct c_node *c_nodes;
  struct v_node *v_nodes;


  /* default values */

  max_iter = ldpc->max_iter;
  dec_type = ldpc->dec_type;
  q_scale_factor = ldpc->q_scale_factor;
  r_scale_factor = ldpc->r_scale_factor;

  CodeLength = ldpc->CodeLength; /* length of entire codeword */
  NumberParityBits = ldpc->NumberParityBits;
  NumberRowsHcols = ldpc->NumberRowsHcols;

  char *DecodedBits = CALLOC(CodeLength, sizeof(char));
  assert(DecodedBits);

  /* derive some parameters */

  shift = (NumberParityBits + NumberRowsHcols) - CodeLength;
  if (NumberRowsHcols == CodeLength) {
    H1 = 0;
    shift = 0;
  } else {
    H1 = 1;
  }

  max_row_weight = ldpc->max_row_weight;
  max_col_weight = ldpc->max_col_weight;

  /* initialize c-node and v-node structures */

  c_nodes = CALLOC(NumberParityBits, sizeof(struct c_node));
  assert(c_nodes);
  v_nodes = CALLOC(CodeLength, sizeof(struct v_node));
  assert(v_nodes);

  init_c_v_nodes(c_nodes, shift, NumberParityBits, max_row_weight, ldpc->H_rows,
                 H1, CodeLength, v_nodes, NumberRowsHcols, ldpc->H_cols,
                 max_col_weight, dec_type, input);

  int DataLength = CodeLength - NumberParityBits;
  int *data_int = CALLOC(DataLength, sizeof(int));

  /* need to clear these on each call */

  for (i = 0; i < CodeLength; i++) DecodedBits[i] = 0;

  /* Call function to do the actual decoding.  The rule applies to
   * STALL_CODE only, whatever the instance asked for (early_stop_code, set
   * once in ldpc_codes_setup()). */
  int early_stop = ldpc->early_stop && ldpc->early_stop_code;
  int iter = SumProductStall(parityCheckCount, DecodedBits, c_nodes, v_nodes,
                             CodeLength, NumberParityBits, max_iter,
                             r_scale_factor, q_scale_factor, data_int,
                             early_stop);

  for (i = 0; i < CodeLength; i++) out_char[i] = DecodedBits[i];

  /* Clean up memory */

  FREE(DecodedBits);
  FREE(data_int);

  for (i = 0; i < NumberParityBits; i++) FREE(c_nodes[i].subs);
  FREE(c_nodes);

  for (i = 0; i < CodeLength; i++) FREE(v_nodes[i].subs);
  FREE(v_nodes);

  return iter;
}
