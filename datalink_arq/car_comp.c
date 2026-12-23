/* car_comp -- the carousel's payload-compression backend (see car_comp.h).
 *
 * An encoded block is: a u16 length of the application's bytes, then the
 * range coder's bytes minus the leading zero byte every 7z-style stream
 * starts with (the decoder is given it back).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "car_comp.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ppmd7/Ppmd7.h"

typedef struct { CPpmd7 p; } comp_t;

static void *sz_alloc(ISzAllocPtr a, size_t n) { (void)a; return malloc(n); }
static void sz_free(ISzAllocPtr a, void *p) { (void)a; free(p); }
static const ISzAlloc g_alloc = { sz_alloc, sz_free };

/* The range coder's byte sink and source. */
typedef struct {
    IByteOut vt;
    uint8_t *out;
    size_t cap, n;
    bool over, first;           /* first: drop the always-zero first byte */
} wr_t;

static void wr_write(IByteOutPtr vt, Byte b)
{
    wr_t *w = (wr_t *)(const void *)vt;
    if (w->first) { w->first = false; return; }
    if (!w->out) return;        /* the absorb replay: output discarded */
    if (w->n < w->cap) w->out[w->n++] = b; else w->over = true;
}

typedef struct {
    IByteIn vt;
    const uint8_t *in;
    size_t len, pos;
    bool lead;                  /* the zero byte the encoder never sent */
} rd_t;

static Byte rd_read(IByteInPtr vt)
{
    rd_t *r = (rd_t *)(const void *)vt;
    if (r->lead) { r->lead = false; return 0; }
    return r->pos < r->len ? r->in[r->pos++] : (r->pos++, 0);   /* zero-padded past the end */
}

void *car_comp_open(void)
{
    comp_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    Ppmd7_Construct(&s->p);
    if (!Ppmd7_Alloc(&s->p, CAR_COMP_MEM, &g_alloc)) { free(s); return NULL; }
    Ppmd7_Init(&s->p, CAR_COMP_ORDER);
    return s;
}

/* A memset the compiler keeps though the memory is freed next. */
static void *(*const volatile wipe_fn)(void *, int, size_t) = memset;
static void wipe(void *p, size_t n) { wipe_fn(p, 0, n); }

void car_comp_free(void *model)
{
    comp_t *s = model;
    if (!s) return;
    /* It holds the session's text, an encrypted session's included. */
    if (s->p.Base) wipe(s->p.Base, s->p.Size);
    Ppmd7_Free(&s->p, &g_alloc);
    free(s);
}

size_t car_comp_bound(size_t len) { return len + len / 4 + 16; }

/* What must still fit before the next symbol is encoded.  The flush writes what
 * is pending (CacheSize, the carry cache) and four more.  One symbol is not one
 * range-coder step: a byte new in its context codes an escape and moves to the
 * suffix context, once per order down to the root (Ppmd7Enc.c, the loop over
 * mc->Suffix), so at most CAR_COMP_ORDER + 2 steps, and each step normalises at
 * most twice, each shift adding one pending byte.  Before each symbol the output,
 * the pending bytes, the flush and the whole symbol's worst case must fit, so
 * the output can never pass the room.  The leading zero byte the coder starts
 * with is dropped, which only helps.  The price is the last ~20 bytes of a
 * block's room, about 1 %. */
#define ENC_RESERVE (4 + 1 + 2 * (CAR_COMP_ORDER + 2))

size_t car_comp_encode(void *model, const uint8_t *in, size_t avail,
                       uint8_t *out, size_t out_cap, size_t *used)
{
    comp_t *s = model;
    *used = 0;
    if (!s || !avail || out_cap < 3) return 0;
    if (avail > 0xFFFF) avail = 0xFFFF;
    wr_t w = { .vt = { wr_write }, .out = out + 2, .cap = out_cap - 2, .first = true };
    s->p.rc.enc.Stream = &w.vt;
    Ppmd7z_Init_RangeEnc(&s->p);
    size_t k = 0;
    while (k < avail && w.n + (size_t)s->p.rc.enc.CacheSize + ENC_RESERVE <= w.cap)
    {
        Ppmd7z_EncodeSymbols(&s->p, in + k, in + k + 1);
        k++;
    }
    Ppmd7z_Flush_RangeEnc(&s->p);
    if (!k) return 0;
    *used = k;
    if (w.over) return (size_t)-1;       /* cannot happen by the bound above: the model has taken k bytes and cannot give them back */
    out[0] = (uint8_t)k; out[1] = (uint8_t)(k >> 8);
    return w.n + 2;
}

size_t car_comp_decode(void *model, const uint8_t *in, size_t len,
                       uint8_t *out, size_t app_max)
{
    comp_t *s = model;
    if (!s || len < 2) return (size_t)-1;
    size_t n = (size_t)in[0] | ((size_t)in[1] << 8);
    if (!n || n > app_max) return (size_t)-1;
    rd_t r = { .vt = { rd_read }, .in = in + 2, .len = len - 2, .lead = true };
    s->p.rc.dec.Stream = &r.vt;
    if (!Ppmd7z_RangeDec_Init(&s->p.rc.dec)) return (size_t)-1;
    for (size_t i = 0; i < n; i++) {
        int sym = Ppmd7z_DecodeSymbol(&s->p);
        if (sym < 0 || r.pos > r.len + 8) return (size_t)-1;
        out[i] = (uint8_t)sym;
    }
    if (!Ppmd7z_RangeDec_IsFinishedOK(&s->p.rc.dec)) return (size_t)-1;
    return n;
}

void car_comp_absorb(void *model, const uint8_t *in, size_t len)
{
    comp_t *s = model;
    if (!s || !len) return;
    wr_t w = { .vt = { wr_write }, .out = NULL, .cap = 0, .first = false };
    s->p.rc.enc.Stream = &w.vt;
    Ppmd7z_Init_RangeEnc(&s->p);
    Ppmd7z_EncodeSymbols(&s->p, in, in + len);
}
