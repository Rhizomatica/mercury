/*
  FILE...: ldpc_flat.c

  See ldpc_flat.h.  Every float operation below is the one run_ldpc_decoder()
  / init_c_v_nodes() / SumProductStall() does, in the same order and with
  the same types, so the results are bit for bit the stock ones; the test is
  tests/modem/test_ldpc_flat.c.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include "ldpc_flat.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug_alloc.h"
#include "ldpc_simd.h"
#include "phi0.h"
#if defined(__linux__) && defined(__arm__) && !defined(__aarch64__)
#include <sys/auxv.h>
#endif

/* The node structures of mpdecode_core.c, which keeps them private; they
 * must match it field for field, because ldpc_flat_new() hands them to the
 * stock init_c_v_nodes(). */
struct c_sub_node {
  uint16_t index;
  uint16_t socket;
  float message;
};
struct c_node {
  int degree;
  struct c_sub_node *subs;
};
struct v_sub_node {
  uint16_t index;
  uint16_t socket;
  float message;
  uint8_t sign;
};
struct v_node {
  int degree;
  float initial_value;
  struct v_sub_node *subs;
};

void init_c_v_nodes(struct c_node *c_nodes, int shift, int NumberParityBits,
                    int max_row_weight, uint16_t *H_rows, int H1,
                    int CodeLength, struct v_node *v_nodes, int NumberRowsHcols,
                    uint16_t *H_cols, int max_col_weight, int dec_type,
                    float *input);

/* The early-stop rule of SumProductStall(); keep in step with it (the
 * identity tests in tests/modem/test_ldpc_flat.c compare the two with it on).
 * It applies only where ldpc->early_stop_code is set: DATAC1's code. */
#define STALL_MIN_ITERS 15
#define STALL_ITERS 10
#define STALL_FRAC 0.70f

struct ldpc_flat {
  struct ldpc_cw *cw; /* the codeword test on the decisions (ldpc_simd.h) */
  int N, M, E;
  int *cstart;  /* M+1: first edge of each check; edge = cstart[j] + position */
  int *vstart;  /* N+1: first slot of each variable in vedge[] */
  int *vedge;   /* E: the edge of each variable's k-th connection */
  float *vmsg;  /* E: variable-to-check message (phi domain) */
  uint8_t *vsign;
  float *cmsg;  /* E: check-to-variable message */
  const struct ldpc_simd_ops *ops; /* NULL: the scalar loop below */
  long decodes;                    /* calls of ldpc_flat_decode() on this instance */
  struct ldpc_simd *simd;
};

void ldpc_flat_free(struct ldpc_flat *f) {
  if (!f) return;
  ldpc_simd_destroy(f->simd);
  ldpc_cw_destroy(f->cw);
  FREE(f->cstart);
  FREE(f->vstart);
  FREE(f->vedge);
  FREE(f->vmsg);
  FREE(f->vsign);
  FREE(f->cmsg);
  FREE(f);
}

static struct ldpc_flat *ldpc_flat_build(struct LDPC *ldpc);

/* The SIMD variants this build has and this CPU can run, best first. */
static const struct ldpc_simd_ops *simd_variant(const char *name) {
  const struct ldpc_simd_ops *o = NULL;
  if (!strcmp(name, "avx512")) {
    o = ldpc_simd_get_avx512();
#if defined(__x86_64__) || defined(__i386__)
    if (o && !__builtin_cpu_supports("avx512f")) o = NULL;
#endif
  } else if (!strcmp(name, "avx2")) {
    o = ldpc_simd_get_avx2();
#if defined(__x86_64__) || defined(__i386__)
    if (o && !__builtin_cpu_supports("avx2")) o = NULL;
#endif
  } else if (!strcmp(name, "sse2")) {
    o = ldpc_simd_get_sse2();
#if defined(__x86_64__) || defined(__i386__)
    if (o && !__builtin_cpu_supports("sse2")) o = NULL;
#endif
  } else if (!strcmp(name, "neon")) {
    o = ldpc_simd_get_neon();
#if defined(__linux__) && defined(__arm__) && !defined(__aarch64__)
    /* 32-bit ARM: glibc names the bit HWCAP_ARM_NEON, the kernel's header
     * HWCAP_NEON; it is bit 12 either way. */
#if defined(HWCAP_ARM_NEON)
    if (o && !(getauxval(AT_HWCAP) & HWCAP_ARM_NEON)) o = NULL;
#elif defined(HWCAP_NEON)
    if (o && !(getauxval(AT_HWCAP) & HWCAP_NEON)) o = NULL;
#else
    if (o && !(getauxval(AT_HWCAP) & (1UL << 12))) o = NULL;
#endif
#endif
  }
  return o;
}

/* The kernel "auto" takes: the first of these that this build has and this
 * CPU runs.  AVX2 comes before AVX-512 on purpose: AVX-512 was faster in the
 * one place it was timed (an Intel VM, 15.5 against 17.5 ms on DATAC17,
 * docs/LDPC-FAST-FINDINGS.md), an 11 % gain that is not enough evidence to
 * take it on every CPU that has it (some AMD parts, and Intel parts that
 * lower the clock under 512-bit code, were not timed).  It stays selectable
 * by name.  No process-wide state: the choice is the same on every call. */
static const char *const AUTO_ORDER[] = {"avx2", "avx512", "sse2", "neon"};

static const struct ldpc_simd_ops *fixed_variant(void) {
  const struct ldpc_simd_ops *ops = NULL;
  for (unsigned i = 0; i < sizeof(AUTO_ORDER) / sizeof(AUTO_ORDER[0]) && !ops; i++)
    ops = simd_variant(AUTO_ORDER[i]);
  return ops;
}

int ldpc_flat_variants(const char *names[], int max) {
  static const char *const all[] = {"scalar", "sse2", "avx2", "avx512", "neon"};
  int n = 0;
  for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]) && n < max; i++)
    if (i == 0 || simd_variant(all[i])) names[n++] = all[i];
  return n;
}

int ldpc_flat_phi0_batch(const char *name, const float *in, float *out, int n) {
  if (!strcmp(name, "scalar")) {
    for (int i = 0; i < n; i++) out[i] = phi0(in[i]);
    return 1;
  }
  const struct ldpc_simd_ops *o = simd_variant(name);
  if (!o) return 0;
  o->phi0_batch(in, out, n);
  return 1;
}

const char *ldpc_flat_variant(const struct ldpc_flat *f) { return f && f->ops ? f->ops->name : "scalar"; }

const char *ldpc_flat_kernel_name(const struct ldpc_flat *f) { return ldpc_flat_variant(f); }

struct ldpc_flat *ldpc_flat_new_variant(struct LDPC *ldpc, const char *name) {
  if (!ldpc) return NULL;
  const struct ldpc_simd_ops *ops = NULL;
  int want_auto = !name || !strcmp(name, "auto");
  int want_scalar = name && !strcmp(name, "scalar");

  if (want_auto) {
    ops = fixed_variant(); /* NULL: no kernel for this CPU, the scalar loop */
  } else if (!want_scalar) {
    ops = simd_variant(name);
    if (!ops) return NULL; /* asked for by name and not here */
  }

  struct ldpc_flat *f = ldpc_flat_build(ldpc);
  if (!f) return NULL;

  if (ops) {
    struct ldpc_graph g = {f->N, f->M, f->E, f->cstart, f->vstart, f->vedge};
    f->simd = ldpc_simd_create(&g, ops->lanes);
    if (f->simd) f->ops = ops; /* else the scalar loop */
  }
  return f;
}

struct ldpc_flat *ldpc_flat_new(struct LDPC *ldpc) { return ldpc_flat_new_variant(ldpc, NULL); }

static struct ldpc_flat *ldpc_flat_build(struct LDPC *ldpc) {
  int N = ldpc->CodeLength, M = ldpc->NumberParityBits;
  int NumberRowsHcols = ldpc->NumberRowsHcols;
  int shift = (M + NumberRowsHcols) - N;
  int H1 = 1;
  if (NumberRowsHcols == N) {
    H1 = 0;
    shift = 0;
  }

  struct c_node *c_nodes = CALLOC(M, sizeof(struct c_node));
  struct v_node *v_nodes = CALLOC(N, sizeof(struct v_node));
  float *zeros = CALLOC(N, sizeof(float));
  struct ldpc_flat *f = CALLOC(1, sizeof(struct ldpc_flat));
  if (!c_nodes || !v_nodes || !zeros || !f) goto fail;

  init_c_v_nodes(c_nodes, shift, M, ldpc->max_row_weight, ldpc->H_rows, H1, N,
                 v_nodes, NumberRowsHcols, ldpc->H_cols, ldpc->max_col_weight,
                 ldpc->dec_type, zeros);

  f->N = N;
  f->M = M;
  f->cstart = CALLOC(M + 1, sizeof(int));
  f->vstart = CALLOC(N + 1, sizeof(int));
  if (!f->cstart || !f->vstart) goto fail;
  for (int j = 0; j < M; j++) f->cstart[j + 1] = f->cstart[j] + c_nodes[j].degree;
  for (int i = 0; i < N; i++) f->vstart[i + 1] = f->vstart[i] + v_nodes[i].degree;
  int E = f->cstart[M];
  if (f->vstart[N] != E) goto fail;
  f->E = E;
  f->vedge = CALLOC(E, sizeof(int));
  f->vmsg = CALLOC(E, sizeof(float));
  f->vsign = CALLOC(E, sizeof(uint8_t));
  f->cmsg = CALLOC(E, sizeof(float));
  uint8_t *seen = CALLOC(E, 1);
  if (!f->vedge || !f->vmsg || !f->vsign || !f->cmsg || !seen) {
    FREE(seen);
    goto fail;
  }

  /* The stock decoder reads a check's k-th message from variable
   * (index, socket) and a variable's messages from check (index, socket);
   * one array per edge is the same thing only if those two maps are
   * inverses of each other (true unless a check holds a variable twice). */
  int ok = 1;
  for (int i = 0; i < N && ok; i++)
    for (int k = 0; k < v_nodes[i].degree; k++) {
      struct v_sub_node *vp = &v_nodes[i].subs[k];
      int e = f->cstart[vp->index] + vp->socket;
      if (vp->socket >= c_nodes[vp->index].degree || seen[e]) { ok = 0; break; }
      seen[e] = 1;
      f->vedge[f->vstart[i] + k] = e;
    }
  for (int j = 0; j < M && ok; j++)
    for (int t = 0; t < c_nodes[j].degree; t++) {
      struct c_sub_node *cp = &c_nodes[j].subs[t];
      struct v_sub_node *vp = &v_nodes[cp->index].subs[cp->socket];
      if (cp->socket >= v_nodes[cp->index].degree || vp->index != j ||
          vp->socket != t) {
        ok = 0;
        break;
      }
    }
  FREE(seen);
  if (!ok) goto fail;
  {
    struct ldpc_graph g = {f->N, f->M, f->E, f->cstart, f->vstart, f->vedge};
    f->cw = ldpc_cw_create(&g, NULL, 0);
    if (!f->cw) goto fail;
  }

  for (int j = 0; j < M; j++) FREE(c_nodes[j].subs);
  for (int i = 0; i < N; i++) FREE(v_nodes[i].subs);
  FREE(c_nodes);
  FREE(v_nodes);
  FREE(zeros);
  return f;

fail:
  if (c_nodes) {
    for (int j = 0; j < M; j++) FREE(c_nodes[j].subs);
    FREE(c_nodes);
  }
  if (v_nodes) {
    for (int i = 0; i < N; i++) FREE(v_nodes[i].subs);
    FREE(v_nodes);
  }
  FREE(zeros);
  ldpc_flat_free(f);
  return NULL;
}

int ldpc_flat_n(const struct ldpc_flat *f) { return f->N; }
int ldpc_flat_simd_p(const struct ldpc_flat *f) { return f->simd ? f->simd->P : 0; }

int ldpc_flat_decode(struct ldpc_flat *f, struct LDPC *ldpc, uint8_t out_char[],
                     float input[], int *parityCheckCount, float *posterior) {
  f->decodes++;
  if (f->simd)
    return f->ops->decode(f->simd, ldpc, out_char, input, parityCheckCount,
                          posterior, NULL, NULL, ldpc->max_iter, 1, NULL);
  const int N = f->N, M = f->M, K = N - M;
  const int max_iter = ldpc->max_iter, dec_type = ldpc->dec_type;
  const int early_stop = ldpc->early_stop && ldpc->early_stop_code;
  const int *cstart = f->cstart, *vstart = f->vstart, *vedge = f->vedge;
  float *vmsg = f->vmsg, *cmsg = f->cmsg;
  uint8_t *vsign = f->vsign;
  int best_ssum = -1, best_iter = 0;
  int result = max_iter;

  /* init_c_v_nodes(): every message of a variable starts as its input */
  memset(cmsg, 0, sizeof(float) * (size_t)f->E);
  memset(vsign, 0, (size_t)f->E);
  for (int i = 0; i < N; i++) {
    float m = (dec_type == 1) ? (float)fabs(input[i]) : phi0(fabs(input[i]));
    uint8_t s = input[i] < 0;
    for (int k = vstart[i]; k < vstart[i + 1]; k++) {
      vmsg[vedge[k]] = m;
      vsign[vedge[k]] = s;
    }
  }
  memset(out_char, 0, (size_t)N);

  for (int iter = 0; iter < max_iter; iter++) {
    /* update r */
    int ssum = 0;
    for (int j = 0; j < M; j++) {
      const int s = cstart[j], e = cstart[j + 1];
      int sign = vsign[s];
      float phi_sum = vmsg[s];
      for (int t = s + 1; t < e; t++) {
        phi_sum += vmsg[t];
        sign ^= vsign[t];
      }
      if (sign == 0) ssum++;
      for (int t = s; t < e; t++) {
        if (sign ^ vsign[t])
          cmsg[t] = -phi0(phi_sum - vmsg[t]);
        else
          cmsg[t] = phi0(phi_sum - vmsg[t]);
      }
    }

    /* update q; out_char takes the hard decisions (every entry is assigned
     * on every iteration, as the stock decoder's clear-and-set does) */
    for (int i = 0; i < N; i++) {
      const int s = vstart[i], e = vstart[i + 1];
      float Qi = input[i];
      for (int k = s; k < e; k++) Qi += cmsg[vedge[k]];
      out_char[i] = Qi < 0;
      if (posterior) posterior[i] = Qi;
      for (int k = s; k < e; k++) {
        const int ed = vedge[k];
        float temp_sum = Qi - cmsg[ed];
        vmsg[ed] = phi0(fabs(temp_sum));
        vsign[ed] = temp_sum > 0 ? 0 : 1;
      }
    }

    /* halt if no data bit is decoded as 1 (the stock data[] is all zeros) */
    int bitErrors = 0;
    for (int i = 0; i < K; i++)
      if (out_char[i]) { bitErrors = 1; break; }
    if (bitErrors == 0) {
      result = iter + 1;
      break;
    }

    *parityCheckCount = ssum;
    if (ssum == M) {
      result = iter + 1;
      break;
    }
    /* the stock decoder's second stop (mpdecode_core.c,
     * decisions_are_codeword): this iteration's decisions are a codeword */
    if (ldpc_cw_bits(f->cw, out_char)) {
      *parityCheckCount = M;
      result = iter + 1;
      break;
    }

    if (early_stop) {
      if (ssum > best_ssum) {
        best_ssum = ssum;
        best_iter = iter;
      }
      if (iter + 1 >= STALL_MIN_ITERS && iter - best_iter >= STALL_ITERS &&
          (float)best_ssum < STALL_FRAC * (float)M) {
        result = iter + 1;
        break;
      }
    }
  }
  return result;
}

long ldpc_flat_decodes(const struct ldpc_flat *f) { return f ? f->decodes : 0; }
