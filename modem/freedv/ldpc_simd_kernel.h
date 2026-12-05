/*
  FILE...: ldpc_simd_kernel.h

  The decoder of ldpc_simd.h written once over a small set of vector
  primitives; each ldpc_simd_<isa>.c defines them and includes this file.
  Not a stand-alone header.  The primitives (V is the float vector, W its
  lanes, KNAME(x) the ISA-qualified name):

    v_load / v_store / v_add / v_sub / v_xor / v_and / v_or / v_abs
    v_signbits(v)      lane bitmask of the sign bits
    v_lt0bits(v)       lane bitmask of v < 0 (false for NaN)
    v_ngt0sign(v)      sign bit set where !(v > 0), else 0
    v_gather(base, i)  base[i[l]]
    v_scatter(base, i, v)
    v_phi0(v)          the exact phi0 (table; see ldpc_simd.h)
    v_sign()           the sign-bit constant

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include <math.h>
#include <string.h>

#include "phi0.h"

static void KNAME(phi0_batch)(const float *in, float *out, int n) {
  for (int p = 0; p < n; p += W) v_store(out + p, v_phi0(v_load(in + p)));
}

static int KNAME(decode)(struct ldpc_simd *s, const struct LDPC *ldpc, uint8_t out_char[],
                         const float input[], int *parityCheckCount, float *posterior,
                         float *acc_perm, float *acc_out, int max_iter, int init,
                         int *converged) {
  const int N = s->N, M = s->M;
  const int dec_type = ldpc->dec_type;
  const int early_stop = ldpc->early_stop && ldpc->early_stop_code;
  float *vm = s->vm, *cm = s->cm, *q = s->q, *inp = s->inp, *cbuf = s->cbuf;
  const int *gidx = s->gidx;
  const unsigned fullmask = (W >= 32) ? 0xffffffffu : ((1u << W) - 1u);
  int best_ssum = -1, best_iter = 0;
  int result = max_iter;
  int ran = 0;
  /* the stall rule's constants and the sign-bit vector are the same on every
   * iteration: fetched once (the call is into another object file) */
  int tmin, tstall;
  float tfrac;
  ldpc_simd_stall_params(&tmin, &tstall, &tfrac);
  const V SIGN = v_sign();

  if (init) {
    /* the inputs in permuted order; the first messages of every edge */
    for (int p = 0; p < s->P; p++) inp[p] = s->vperm[p] >= 0 ? input[s->vperm[p]] : 0.0f;
    for (int i = 0; i < N; i++) {
      float m = (dec_type == 1) ? (float)fabs(input[i]) : phi0(fabs(input[i]));
      uint32_t b;
      memcpy(&b, &m, 4);
      if (input[i] < 0) b |= 0x80000000u;
      memcpy(&m, &b, 4);
      for (int k = s->vstart[i]; k < s->vstart[i + 1]; k++) vm[s->vcp[k]] = m;
    }
    memset(out_char, 0, (size_t)N);
  }

  for (int iter = 0; iter < max_iter; iter++) {
    ran = 1;
    /* update r */
    int ssum = 0;
    for (int gi = 0; gi < s->ncg; gi++) {
      const struct ldpc_simd_group *g = &s->cg[gi];
      const int d = g->deg;
      for (int v = 0; v < g->nvec; v++) {
        const float *p = vm + g->pos + (size_t)v * d * W;
        float *o = cm + g->pos + (size_t)v * d * W;
        V x = v_load(p);
        V sg = x;
        V sum = v_abs(x);
        for (int t = 1; t < d; t++) {
          x = v_load(p + t * W);
          sg = v_xor(sg, x);
          sum = v_add(sum, v_abs(x));
        }
        unsigned real = (v == g->nvec - 1) ? ((1u << g->nlast) - 1u) : fullmask;
        ssum += __builtin_popcount(~v_signbits(sg) & real);
        const V S = v_and(sg, SIGN);
        for (int t = 0; t < d; t++) {
          x = v_load(p + t * W);
          V arg = v_sub(sum, v_abs(x));
          V ph = v_phi0(arg);
          v_store(o + t * W, v_xor(ph, v_and(v_xor(S, x), SIGN)));
        }
      }
    }

    /* update q */
    unsigned bitAny = 0;
    for (int gi = 0; gi < s->nvg; gi++) {
      const struct ldpc_simd_group *g = &s->vg[gi];
      const int d = g->deg;
      for (int v = 0; v < g->nvec; v++) {
        const int *ix = gidx + g->ibase + (size_t)v * d * W;
        const int qb = g->qbase + v * W;
        V Q = v_load(inp + qb);
        for (int k = 0; k < d; k++) {
          V c = v_gather(cm, ix + k * W);
          v_store(cbuf + k * W, c);
          Q = v_add(Q, c);
        }
        v_store(q + qb, Q);
        if (acc_perm) v_store(acc_perm + qb, v_add(v_load(acc_perm + qb), Q));
        bitAny |= v_lt0bits(Q) & s->databits[qb / W];
        for (int k = 0; k < d; k++) {
          V temp = v_sub(Q, v_load(cbuf + k * W));
          V ph = v_phi0(v_abs(temp));
          v_scatter(vm, ix + k * W, v_or(ph, v_ngt0sign(temp)));
        }
      }
    }

    if (bitAny == 0) {
      if (converged) *converged = 1;
      result = iter + 1;
      break;
    }
    *parityCheckCount = ssum;
    if (ssum == M) {
      if (converged) *converged = 1;
      result = iter + 1;
      break;
    }
    /* the stock decoder's second stop: this iteration's decisions are a
     * codeword (ldpc_simd.h, ldpc_cw) */
    if (ldpc_cw_q(s->cw, q, sizeof(float))) {
      *parityCheckCount = M;
      if (converged) *converged = 1;
      result = iter + 1;
      break;
    }
    if (early_stop) {
      if (ssum > best_ssum) {
        best_ssum = ssum;
        best_iter = iter;
      }
      if (iter + 1 >= tmin && iter - best_iter >= tstall && (float)best_ssum < tfrac * (float)M) {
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
      if (acc_out) acc_out[i] = acc_perm[p];
    }
  }
  return result;
}
