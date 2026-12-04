/*
  FILE...: ldpc_simd_layout.c

  See ldpc_simd.h: grouping of the nodes by degree into vectors of W lanes,
  and the workspace.

  Copyright (C) 2026 Rhizomatica
  SPDX-License-Identifier: LGPL-2.1-or-later
*/
#include <stdlib.h>
#include <string.h>

#include "ldpc_simd.h"

/* Aligned blocks for the SIMD loads.  MinGW (the Windows build) has no
 * posix_memalign; its _aligned_malloc must be freed with _aligned_free. */
#ifdef _WIN32
#include <malloc.h>
static void *al_alloc(size_t align, size_t n) { return _aligned_malloc(n ? n : 1, align); }
static void al_free(void *p) { _aligned_free(p); }
#else
static void *al_alloc(size_t align, size_t n)
{
  void *p = NULL;
  return posix_memalign(&p, align, n ? n : 1) ? NULL : p;
}
static void al_free(void *p) { free(p); }
#endif

#define ALIGN 64

static size_t up(size_t n) { return (n + ALIGN - 1) & ~(size_t)(ALIGN - 1); }

void ldpc_simd_stall_params(int *min_iters, int *stall_iters, float *frac) {
  /* STALL_MIN_ITERS, STALL_ITERS and STALL_FRAC of mpdecode_core.c; keep in
   * step with it (test_ldpc_flat compares the kernels with it on). */
  *min_iters = 15;
  *stall_iters = 10;
  *frac = 0.70f;
}

struct ldpc_cw *ldpc_cw_create(const struct ldpc_graph *g, const int *vperm, int P) {
  struct ldpc_cw *c = calloc(1, sizeof(*c));
  int *pos = malloc(sizeof(int) * (size_t)(g->N > 0 ? g->N : 1));
  if (c) {
    c->cstart = malloc(sizeof(int) * (size_t)(g->M + 1));
    c->eq = malloc(sizeof(int) * (size_t)(g->E > 0 ? g->E : 1));
  }
  if (!c || !pos || !c->cstart || !c->eq) {
    free(pos);
    ldpc_cw_destroy(c);
    return NULL;
  }
  c->M = g->M;
  memcpy(c->cstart, g->cstart, sizeof(int) * (size_t)(g->M + 1));
  for (int i = 0; i < g->N; i++) pos[i] = i;
  if (vperm)
    for (int p = 0; p < P; p++)
      if (vperm[p] >= 0) pos[vperm[p]] = p;
  for (int i = 0; i < g->N; i++)
    for (int k = g->vstart[i]; k < g->vstart[i + 1]; k++) c->eq[g->vedge[k]] = pos[i];
  free(pos);
  return c;
}

void ldpc_cw_destroy(struct ldpc_cw *c) {
  if (!c) return;
  free(c->cstart);
  free(c->eq);
  free(c);
}

void ldpc_simd_destroy(struct ldpc_simd *s) {
  if (!s) return;
  ldpc_cw_destroy(s->cw);
  free(s->cg);
  free(s->vg);
  free(s->cpos);
  free(s->vstart);
  free(s->vcp);
  free(s->vperm);
  al_free(s->gidx);
  free(s->databits);
  al_free(s->mem);
  free(s);
}

static int ngroups(const int *cnt, int maxd) {
  int n = 0;
  for (int d = 0; d <= maxd; d++) n += cnt[d] > 0;
  return n;
}

struct ldpc_simd *ldpc_simd_create(const struct ldpc_graph *g, int W) {
  struct ldpc_simd *s = calloc(1, sizeof(*s));
  int *ccnt = NULL, *vcnt = NULL, *cnext = NULL, *vnext = NULL;
  if (!s) return NULL;
  s->W = W;
  s->N = g->N;
  s->M = g->M;
  s->K = g->N - g->M;
  s->E = g->E;

  int maxc = 0, maxv = 0;
  for (int j = 0; j < g->M; j++) {
    int d = g->cstart[j + 1] - g->cstart[j];
    if (d < 1) goto fail; /* the kernels read a check's first edge */
    if (d > maxc) maxc = d;
  }
  for (int i = 0; i < g->N; i++) {
    int d = g->vstart[i + 1] - g->vstart[i];
    if (d > maxv) maxv = d;
  }
  s->maxdv = maxv;
  ccnt = calloc((size_t)maxc + 1, sizeof(int));
  vcnt = calloc((size_t)maxv + 1, sizeof(int));
  cnext = calloc((size_t)maxc + 1, sizeof(int));
  vnext = calloc((size_t)maxv + 1, sizeof(int));
  if (!ccnt || !vcnt || !cnext || !vnext) goto fail;
  for (int j = 0; j < g->M; j++) ccnt[g->cstart[j + 1] - g->cstart[j]]++;
  for (int i = 0; i < g->N; i++) vcnt[g->vstart[i + 1] - g->vstart[i]]++;

  s->ncg = ngroups(ccnt, maxc);
  s->nvg = ngroups(vcnt, maxv);
  s->cg = calloc((size_t)s->ncg, sizeof(*s->cg));
  s->vg = calloc((size_t)s->nvg, sizeof(*s->vg));
  s->cpos = calloc((size_t)g->E, sizeof(int));
  s->vstart = calloc((size_t)g->N + 1, sizeof(int));
  s->vcp = calloc((size_t)g->E + 1, sizeof(int));
  if (!s->cg || !s->vg || !s->cpos || !s->vstart || !s->vcp) goto fail;
  memcpy(s->vstart, g->vstart, sizeof(int) * ((size_t)g->N + 1));

  /* check groups: positions, cumulative */
  int ng = 0, pos = 0;
  for (int d = 1; d <= maxc; d++) {
    if (!ccnt[d]) continue;
    struct ldpc_simd_group *gr = &s->cg[ng++];
    gr->deg = d;
    gr->nvec = (ccnt[d] + W - 1) / W;
    gr->nlast = ccnt[d] - (gr->nvec - 1) * W;
    gr->pos = pos;
    cnext[d] = 0; /* checks of this degree placed so far */
    pos += gr->nvec * d * W;
  }
  s->Ecp = pos;
  /* find each group by degree */
  int *gofd = calloc((size_t)maxc + 1, sizeof(int));
  if (!gofd) goto fail;
  for (int k = 0; k < s->ncg; k++) gofd[s->cg[k].deg] = k;
  for (int j = 0; j < g->M; j++) {
    int d = g->cstart[j + 1] - g->cstart[j];
    struct ldpc_simd_group *gr = &s->cg[gofd[d]];
    int n = cnext[d]++, v = n / W, l = n % W;
    for (int t = 0; t < d; t++)
      s->cpos[g->cstart[j] + t] = gr->pos + (v * d + t) * W + l;
  }
  free(gofd);

  /* variable groups */
  ng = 0;
  int qb = 0, ib = 0;
  for (int d = 0; d <= maxv; d++) {
    if (!vcnt[d]) continue;
    struct ldpc_simd_group *gr = &s->vg[ng++];
    gr->deg = d;
    gr->nvec = (vcnt[d] + W - 1) / W;
    gr->nlast = vcnt[d] - (gr->nvec - 1) * W;
    gr->qbase = qb;
    gr->ibase = ib;
    qb += gr->nvec * W;
    ib += gr->nvec * d * W;
  }
  s->P = qb;
  s->vperm = malloc(sizeof(int) * (size_t)qb);
  s->gidx = al_alloc(ALIGN, up(sizeof(int) * (size_t)(ib > 0 ? ib : 1)));
  if (!s->gidx) goto fail;
  s->databits = calloc((size_t)(qb / W + 1), sizeof(unsigned));
  if (!s->vperm || !s->gidx || !s->databits) goto fail;
  for (int q = 0; q < qb; q++) s->vperm[q] = -1;
  for (int k = 0; k < ib; k++) s->gidx[k] = s->Ecp; /* the dummy slot */
  int *vgofd = calloc((size_t)maxv + 1, sizeof(int));
  if (!vgofd) goto fail;
  for (int k = 0; k < s->nvg; k++) vgofd[s->vg[k].deg] = k;
  for (int i = 0; i < g->N; i++) {
    int d = g->vstart[i + 1] - g->vstart[i];
    struct ldpc_simd_group *gr = &s->vg[vgofd[d]];
    int n = vnext[d]++, v = n / W, l = n % W;
    int q = gr->qbase + v * W + l;
    s->vperm[q] = i;
    if (i < s->K) s->databits[q / W] |= 1u << l;
    for (int k = 0; k < d; k++)
      s->gidx[gr->ibase + (v * d + k) * W + l] = s->cpos[g->vedge[g->vstart[i] + k]];
  }
  free(vgofd);
  for (int i = 0; i < g->N; i++)
    for (int k = g->vstart[i]; k < g->vstart[i + 1]; k++) s->vcp[k] = s->cpos[g->vedge[k]];

  /* workspace: one aligned block, zeroed (the padded messages stay 0) */
  size_t sz_vm = up(sizeof(float) * (size_t)(s->Ecp + 1));
  size_t sz_q = up(sizeof(float) * (size_t)s->P);
  size_t sz_cb = up(sizeof(float) * (size_t)((maxv > 0 ? maxv : 1) * W));
  size_t total = 2 * sz_vm + 2 * sz_q + sz_cb;
  void *mem = NULL;
  mem = al_alloc(ALIGN, total);
  if (!mem) goto fail;
  memset(mem, 0, total);
  s->mem = mem;
  char *p = mem;
  s->vm = (float *)p; p += sz_vm;
  s->cm = (float *)p; p += sz_vm;
  s->q = (float *)p; p += sz_q;
  s->inp = (float *)p; p += sz_q;
  s->cbuf = (float *)p;
  s->cw = ldpc_cw_create(g, s->vperm, s->P);
  if (!s->cw) goto fail;
  free(ccnt); free(vcnt); free(cnext); free(vnext);
  return s;

fail:
  free(ccnt); free(vcnt); free(cnext); free(vnext);
  ldpc_simd_destroy(s);
  return NULL;
}
