/* libFuzzer target: the record layer of an encrypted ARQ session that compresses (#803).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * With compression on, each record is compressed, then sealed (arq_crypto.c).  The receive
 * side, arq_xs_rx_feed, reaches open_compressed and car_comp_decode only with a record whose
 * tag has verified, so random bytes never get there; the target holds both ends' keys and
 * builds what a peer would send.  The input's first byte picks one of three cases:
 *
 *   0  an honest peer: the rest is the client's bytes (repeated 1..8 times, so a session
 *      sees several records and a model that carries across them).  A sends it through
 *      arq_xs_tx_read in reads of a chosen size, with CLEANTXBUFFER (arq_xs_drop_held) at
 *      a chosen moment; B is fed the stream in chunks of a chosen size.  What B delivers
 *      must be the client's bytes, less those dropped, exactly.
 *   1  an authenticated peer that sends what it likes: up to four records, each a length
 *      and a body that is sealed as it is (tag byte first: 0 stored, 1 compressed, or
 *      anything else).  B must stay inside the record's cap (the output buffer is exactly
 *      ARQ_CRYPTO_REC_RAW_MAX bytes, so ASan sees an overrun), and once it fails the
 *      session it must stay failed and hand over nothing more.
 *   2  an attacker on the air: an honest stream with a few edits (a byte changed, a cut, a
 *      slice repeated or removed).  B must deliver a prefix of what A sent and nothing else.
 *
 * All three trap (abort) on a violation.
 */
#include "../../datalink_arq/arq_crypto.c"

#include <stdlib.h>
#include <string.h>

#define PLAIN_MAX (1u << 17)

typedef struct {
    const uint8_t *d;
    size_t len, off;
    uint8_t want[PLAIN_MAX];     /* what the pull callback handed the session, in order */
    size_t want_len;
} src_t;

static src_t g_src;

static size_t src_pull(uint8_t *dst, size_t max, void *ctx)
{
    src_t *s = (src_t *) ctx;
    size_t n = s->len - s->off;

    if (n > max) n = max;
    memcpy(dst, s->d + s->off, n);
    memcpy(s->want + s->want_len, s->d + s->off, n);
    s->off += n;
    s->want_len += n;
    return n;
}

static arq_xs_t g_a, g_b;
static uint8_t I_PRIV[32], I_PUB[32], R_PRIV[32], R_PUB[32];

static arq_xs_params_t params(bool initiator)
{
    arq_xs_params_t p;
    memset(&p, 0, sizeof p);
    p.initiator = initiator;
    p.initiator_call = "PU2UIT-2";
    p.responder_call = "PU2UIT-3";
    p.bw_token = 2;
    p.session_id = 0x2a;
    p.offer_bit = true;
    p.accept_bit = true;
    p.compress = true;
    return p;
}

/* Feed `in` to x a record at a time as cb_deliver_rx_data does, with the output buffer exactly
 * as large as the receiver promises to need.  Appends to sink (cap sink_cap); aborts if more
 * comes out than that, or a call neither consumes nor fails. */
static void feed(arq_xs_t *x, const uint8_t *in, size_t n, uint8_t *sink, size_t sink_cap,
                 size_t *got)
{
    uint8_t *out = malloc(ARQ_CRYPTO_REC_RAW_MAX);
    if (!out) abort();
    while (n > 0) {
        size_t used = 0;
        arq_xs_event_t ev;
        size_t p = arq_xs_rx_feed(x, in, n, &used, out, ARQ_CRYPTO_REC_RAW_MAX, &ev);
        if (p > ARQ_CRYPTO_REC_RAW_MAX || *got + p > sink_cap) abort();
        memcpy(sink + *got, out, p);
        *got += p;
        if (ev == ARQ_XS_EV_FAILED) {
            if (x->state != ARQ_XS_FAILED || p != 0) abort();    /* nothing from a failed record */
            break;
        }
        if (used == 0 || used > n) abort();
        in += used;
        n -= used;
    }
    free(out);
}

static int handshake(void)
{
    static uint8_t scratch[256];
    size_t got = 0, n;
    uint8_t buf[ARQ_CRYPTO_HS_MSG_LEN];

    memset(&g_a, 0, sizeof g_a);
    memset(&g_b, 0, sizeof g_b);
    arq_xs_params_t pi = params(true), pr = params(false);
    if (arq_xs_begin_secure_with_keys(&g_a, &pi, I_PRIV, R_PUB) != 0) return -1;
    if (arq_xs_begin_secure_with_keys(&g_b, &pr, R_PRIV, I_PUB) != 0) { arq_xs_end(&g_a); return -1; }

    n = arq_xs_tx_read(&g_a, buf, sizeof buf, NULL, NULL);
    feed(&g_b, buf, n, scratch, sizeof scratch, &got);
    n = arq_xs_tx_read(&g_b, buf, sizeof buf, NULL, NULL);
    feed(&g_a, buf, n, scratch, sizeof scratch, &got);
    if (g_a.state != ARQ_XS_SECURE || g_b.state != ARQ_XS_SECURE) abort();
    return 0;
}

/* Part of the input as a count 1..max. */
static size_t pick(uint8_t b, size_t lo, size_t hi)
{
    return lo + (size_t) b % (hi - lo + 1);
}

/* Everything A will send, until its source is dry: the stream on the air. */
static size_t seal_all(uint8_t *wire, size_t wire_cap, size_t read_len, int drop_at)
{
    size_t total = 0;
    for (int it = 0;; it++) {
        if (it == drop_at) {
            size_t dropped = arq_xs_drop_held(&g_a);
            if (dropped > g_src.want_len) abort();
            g_src.want_len -= dropped;
        }
        uint8_t buf[2048];
        size_t n = arq_xs_tx_read(&g_a, buf, read_len > sizeof buf ? sizeof buf : read_len,
                                  src_pull, &g_src);
        if (n == 0) break;
        if (total + n > wire_cap) abort();
        memcpy(wire + total, buf, n);
        total += n;
        if (g_a.state != ARQ_XS_SECURE) abort();
    }
    return total;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    static uint8_t wire[PLAIN_MAX * 2];
    static uint8_t got[PLAIN_MAX + ARQ_CRYPTO_REC_RAW_MAX];
    static uint8_t plain[PLAIN_MAX];

    if (!inited) {
        hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
        if (noise_init() != 0) abort();
        memset(I_PRIV, 0x41, 32);
        memset(R_PRIV, 0x52, 32);
        if (noise_pubkey(I_PRIV, I_PUB) != 0 || noise_pubkey(R_PRIV, R_PUB) != 0) abort();
        inited = 1;
    }
    if (size < 6)
        return 0;
    int mode = data[0] % 3;
    if (handshake() != 0)
        return 0;                                   /* out of memory: not a finding */

    size_t gl = 0;
    if (mode == 1) {
        /* data[1] is how many records; each is [len hi][len lo][body]. */
        size_t nrec = pick(data[1], 1, 4), off = 2;
        for (size_t r = 0; r < nrec && off + 2 <= size; r++) {
            size_t len = (((size_t) data[off] << 8) | data[off + 1]) % (ARQ_CRYPTO_REC_MAX + 1);
            uint8_t rec[ARQ_CRYPTO_REC_OVERHEAD + ARQ_CRYPTO_REC_MAX];
            off += 2;
            if (len > size - off) len = size - off;
            if (len == 0) break;
            size_t hdr = arq_crypto_varint_put(len, rec);
            if (noise_cipher_encrypt(&g_a.tx, rec, hdr, data + off, len, rec + hdr) < 0) abort();
            off += len;
            feed(&g_b, rec, hdr + len + ARQ_CRYPTO_TAGLEN, got, sizeof got, &gl);
            if (g_b.state == ARQ_XS_FAILED) {
                size_t before = gl;
                feed(&g_b, rec, hdr + len + ARQ_CRYPTO_TAGLEN, got, sizeof got, &gl);
                if (gl != before) abort();          /* a failed session hands over nothing */
                break;
            }
        }
        goto done;
    }

    /* Modes 0 and 2: a client's bytes, repeated. */
    size_t read_len = pick(data[1], 40, 2048), chunk = pick(data[2], 1, 700);
    int drop_at = mode == 0 ? (int) (data[3] % 6) - 1 : -1;     /* -1: never */
    size_t reps = pick(data[4], 1, 8), base = size - 5, pl = 0;
    for (size_t r = 0; r < reps && pl + base <= PLAIN_MAX; r++) {
        memcpy(plain + pl, data + 5, base);
        pl += base;
    }
    g_src.d = plain;
    g_src.len = pl;
    g_src.off = g_src.want_len = 0;

    size_t wl = seal_all(wire, sizeof wire, read_len, drop_at);

    if (mode == 2) {
        /* Edits at data[5..]: [kind][pos hi][pos lo][val], at most four, from the tail of the
         * input so the plaintext and the edits are separate bytes. */
        size_t ne = 0;
        const uint8_t *e = data + size;
        size_t avail = size > 9 ? (size - 5) / 8 : 0;
        ne = avail > 4 ? 4 : avail;
        for (size_t i = 0; i < ne; i++) {
            e -= 4;
            size_t pos = wl ? ((((size_t) e[1] << 8) | e[2]) % wl) : 0;
            switch (e[0] % 4) {
            case 0: if (wl) wire[pos] ^= e[3] | 1; break;                 /* a byte changed */
            case 1: wl = pos; break;                                      /* cut here */
            case 2: {                                                     /* a slice repeated */
                size_t sl = 1 + e[3] % 64;
                if (pos + sl > wl) sl = wl - pos;
                if (wl + sl <= sizeof wire) {
                    memmove(wire + pos + sl, wire + pos, wl - pos);
                    memcpy(wire + pos, wire + pos + sl, sl);
                    wl += sl;
                }
                break;
            }
            case 3: {                                                     /* a slice removed */
                size_t sl = 1 + e[3] % 64;
                if (pos + sl > wl) sl = wl - pos;
                memmove(wire + pos, wire + pos + sl, wl - pos - sl);
                wl -= sl;
                break;
            }
            }
        }
    }

    for (size_t off = 0; off < wl && g_b.state != ARQ_XS_FAILED;) {
        size_t take = wl - off < chunk ? wl - off : chunk;
        feed(&g_b, wire + off, take, got, sizeof got, &gl);
        off += take;
    }

    if (mode == 0) {
        if (g_b.state != ARQ_XS_SECURE) abort();              /* an honest stream is accepted */
        if (gl != g_src.want_len || memcmp(got, g_src.want, gl) != 0) abort();
    } else {
        /* Whatever came out was sealed by A, record by record, in order. */
        if (gl > g_src.want_len || memcmp(got, g_src.want, gl) != 0) abort();
    }

done:
    arq_xs_end(&g_a);
    arq_xs_end(&g_b);
    return 0;
}
