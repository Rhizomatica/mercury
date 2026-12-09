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

#include "mpdecode_internal.h"
#include "phi0.h"

static void KNAME(phi0_batch)(const float *in, float *out, int n) {
  for (int p = 0; p < n; p += W) v_store(out + p, v_phi0(v_load(in + p)));
}

static inline void KNAME(iterate)(struct ldpc_simd *s, unsigned int *satisfied,
                                  unsigned int *negative_data) {
  float *vm = s->vm, *cm = s->cm, *q = s->q, *inp = s->inp, *cbuf = s->cbuf;
  const int *gidx = s->gidx;
  const unsigned int fullmask = (1u << W) - 1u;
  const V SIGN = v_sign();

  /* update r */
  unsigned int ssum = 0;
  for (int gi = 0; gi < s->ncg; gi++) {
    const ldpc_simd_group *g = &s->cg[gi];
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
    const ldpc_simd_group *g = &s->vg[gi];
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
      bitAny |= v_lt0bits(Q) & s->databits[qb / W];
      for (int k = 0; k < d; k++) {
        V temp = v_sub(Q, v_load(cbuf + k * W));
        V ph = v_phi0(v_abs(temp));
        v_scatter(vm, ix + k * W, v_or(ph, v_ngt0sign(temp)));
      }
    }
  }

  *satisfied = ssum;
  *negative_data = bitAny;
}

#define LDPC_SIMD_WIDTH(s) W
#include "ldpc_simd_decode.h"
#undef LDPC_SIMD_WIDTH
