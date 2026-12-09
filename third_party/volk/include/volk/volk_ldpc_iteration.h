/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

/* Included for each implementation with LDPC_NAME, LDPC_VECTOR and
 * LDPC_WIDTH set. SIMD implementations use their preferred block width.
 * Other layouts are handled by the generic implementation. */
static inline void LDPC_NAME(update)(unsigned int* satisfied,
                                     unsigned int* negative_data,
                                     float* vm,
                                     float* cm,
                                     float* q,
                                     float* cbuf,
                                     const float* inp,
                                     const volk_ldpc_layout* layout)
{
#if LDPC_WIDTH != 1
  if (layout->lanes != LDPC_WIDTH) {
    volk_ldpc_generic_update(satisfied, negative_data, vm, cm, q, cbuf, inp, layout);
    return;
  }
  const int lanes = LDPC_WIDTH;
#else
  const int lanes = layout->lanes;
#endif
  const int* gidx = layout->edge_indices;
  const unsigned int fullmask = (1u << lanes) - 1u;
  const unsigned int mask = (1u << LDPC_WIDTH) - 1u;
  const LDPC_VECTOR SIGN = LDPC_NAME(v_sign)();

  /* update r */
  int ssum = 0;
  for (int gi = 0; gi < layout->ncheck_groups; gi++) {
    const volk_ldpc_group *g = &layout->check_groups[gi];
    const int d = g->deg;
    for (int v = 0; v < g->nvec; v++) {
      const unsigned int real = (v == g->nvec - 1) ? (1u << g->nlast) - 1u : fullmask;
      const float *p = vm + g->pos + (size_t)v * d * lanes;
      float *o = cm + g->pos + (size_t)v * d * lanes;
      for (int lane = 0; lane < lanes; lane += LDPC_WIDTH) {
        LDPC_VECTOR x = LDPC_NAME(v_load)(p + lane);
        LDPC_VECTOR sg = x;
        LDPC_VECTOR sum = LDPC_NAME(v_abs)(x);
        for (int t = 1; t < d; t++) {
          x = LDPC_NAME(v_load)(p + t * lanes + lane);
          sg = LDPC_NAME(v_xor)(sg, x);
          sum = LDPC_NAME(v_add)(sum, LDPC_NAME(v_abs)(x));
        }
        ssum += volk_ldpc_popcount(~LDPC_NAME(v_signbits)(sg) & (real >> lane) & mask);
        const LDPC_VECTOR S = LDPC_NAME(v_and)(sg, SIGN);
        for (int t = 0; t < d; t++) {
          x = LDPC_NAME(v_load)(p + t * lanes + lane);
          LDPC_VECTOR arg = LDPC_NAME(v_sub)(sum, LDPC_NAME(v_abs)(x));
          LDPC_VECTOR ph = LDPC_NAME(v_phi0)(arg, layout->phi0);
          LDPC_NAME(v_store)(o + t * lanes + lane, LDPC_NAME(v_xor)(ph, LDPC_NAME(v_and)(LDPC_NAME(v_xor)(S, x), SIGN)));
        }
      }
    }
  }

  /* update q */
  unsigned bitAny = 0;
  for (int gi = 0; gi < layout->nvariable_groups; gi++) {
    const volk_ldpc_group *g = &layout->variable_groups[gi];
    const int d = g->deg;
    for (int v = 0; v < g->nvec; v++) {
      const int *ix = gidx + g->ibase + (size_t)v * d * lanes;
      const int qb = g->qbase + v * lanes;
      for (int lane = 0; lane < lanes; lane += LDPC_WIDTH) {
        LDPC_VECTOR Q = LDPC_NAME(v_load)(inp + qb + lane);
        for (int k = 0; k < d; k++) {
          LDPC_VECTOR c = LDPC_NAME(v_gather)(cm, ix + k * lanes + lane);
          LDPC_NAME(v_store)(cbuf + k * lanes, c);
          Q = LDPC_NAME(v_add)(Q, c);
        }
        LDPC_NAME(v_store)(q + qb + lane, Q);
        bitAny |= LDPC_NAME(v_lt0bits)(Q) & (layout->data_masks[qb / lanes] >> lane);
        for (int k = 0; k < d; k++) {
          LDPC_VECTOR temp = LDPC_NAME(v_sub)(Q, LDPC_NAME(v_load)(cbuf + k * lanes));
          LDPC_VECTOR ph = LDPC_NAME(v_phi0)(LDPC_NAME(v_abs)(temp), layout->phi0);
          LDPC_NAME(v_scatter)(vm, ix + k * lanes + lane, LDPC_NAME(v_or)(ph, LDPC_NAME(v_ngt0sign)(temp)));
        }
      }
    }
  }

  *satisfied = (unsigned int)ssum;
  *negative_data = bitAny;
}

static inline void LDPC_NAME(phi0)(float* out,
                                  const float* in,
                                  const volk_ldpc_phi0_row* table,
                                  unsigned int num_points)
{
  unsigned int p = 0;
  for (; num_points - p >= LDPC_WIDTH; p += LDPC_WIDTH)
    LDPC_NAME(v_store)(out + p, LDPC_NAME(v_phi0)(LDPC_NAME(v_load)(in + p), table));
  for (; p < num_points; p++)
    out[p] = volk_ldpc_generic_v_phi0(in[p], table);
}
