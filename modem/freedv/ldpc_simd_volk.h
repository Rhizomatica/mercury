/*
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
/* Included once per ISA, with its VOLK implementation and lane count. */
#include <math.h>
#include <string.h>

#include "mpdecode_internal.h"
#include "phi0.h"

#include <volk/volk_32f_ldpc_phi0_32f.h>
#include <volk/volk_32f_ldpc_update_32f.h>

static void volk_phi0_batch(const float *in, float *out, int n) {
  VOLK_KERNEL(volk_32f_ldpc_phi0_32f)(out, in, ldpc_phi0_lut, (unsigned int)n);
}

static inline void volk_iterate(struct ldpc_simd *s, unsigned int *satisfied,
                                unsigned int *negative_data) {
  const volk_ldpc_layout layout = {
      .check_groups = s->cg,
      .variable_groups = s->vg,
      .edge_indices = s->gidx,
      .data_masks = s->databits,
      .phi0 = ldpc_phi0_lut,
      .ncheck_groups = s->ncg,
      .nvariable_groups = s->nvg,
      .lanes = VOLK_LDPC_LANES,
  };
  VOLK_KERNEL(volk_32f_ldpc_update_32f)(satisfied, negative_data, s->vm, s->cm, s->q,
                                          s->cbuf, s->inp, &layout);
}

static int volk_decode(struct ldpc_simd *s, const struct LDPC *ldpc, uint8_t out_char[],
                         const float input[], int *parityCheckCount, float *posterior) {
  const int N = s->N, M = s->M;
  const int width = VOLK_LDPC_LANES;
  const int dec_type = ldpc->dec_type, max_iter = ldpc->max_iter;
  const int early_stop = ldpc->early_stop && ldpc->early_stop_code;
  float *vm = s->vm, *q = s->q, *inp = s->inp;
  const int *gidx = s->gidx;
  int best_ssum = -1, best_iter = 0;
  int result = max_iter;
  int ran = 0;

  /* the inputs in permuted order; the first messages of every edge */
  for (int p = 0; p < s->P; p++) inp[p] = s->vperm[p] >= 0 ? input[s->vperm[p]] : 0.0f;
  /* walked in the permuted order, through the same position table the
   * iterations gather with, so that no second table of edge positions is
   * kept: one vector of variables at a time, edge by edge (contiguous in
   * gidx) */
  for (int gi = 0; gi < s->nvg; gi++) {
    const ldpc_simd_group *g = &s->vg[gi];
    for (int v = 0; v < g->nvec; v++) {
      float mm[width];
      int live[width];
      for (int l = 0; l < width; l++) {
        const int i = s->vperm[g->qbase + v * width + l];
        live[l] = i >= 0; /* else padding */
        mm[l] = 0.0f;
        if (!live[l]) continue;
        float m = (dec_type == 1) ? (float)fabs(input[i]) : phi0(fabs(input[i]));
        uint32_t b;
        memcpy(&b, &m, 4);
        if (input[i] < 0) b |= 0x80000000u;
        memcpy(&m, &b, 4);
        mm[l] = m;
      }
      const int *ix = gidx + g->ibase + (size_t)v * g->deg * width;
      for (int k = 0; k < g->deg; k++)
        for (int l = 0; l < width; l++)
          if (live[l]) vm[ix[k * width + l]] = mm[l];
    }
  }
  memset(out_char, 0, (size_t)N);

  for (int iter = 0; iter < max_iter; iter++) {
    ran = 1;
    unsigned int ssum, bitAny;
    volk_iterate(s, &ssum, &bitAny);

    if (bitAny == 0) {
      result = iter + 1;
      break;
    }
    *parityCheckCount = (int)ssum;
    if (ssum == (unsigned int)M) {
      result = iter + 1;
      break;
    }
    /* the stock decoder's second stop: this iteration's decisions are a
     * codeword (ldpc_simd.h, ldpc_cw) */
    if (ldpc_cw_q(s->cw, q, sizeof(float))) {
      *parityCheckCount = M;
      result = iter + 1;
      break;
    }
    if (early_stop) {
      if ((int)ssum > best_ssum) {
        best_ssum = (int)ssum;
        best_iter = iter;
      }
      if (iter + 1 >= STALL_MIN_ITERS && iter - best_iter >= STALL_ITERS &&
          (float)best_ssum < STALL_FRAC * (float)M) {
        result = iter + 1;
        break;
      }
    }
  }

  if (ran) {
    for (int p = 0; p < s->P; p++) {
      int i = s->vperm[p];
      if (i < 0) continue;
      out_char[i] = q[p] < 0;
      if (posterior) posterior[i] = q[p];
    }
  }
  return result;
}
