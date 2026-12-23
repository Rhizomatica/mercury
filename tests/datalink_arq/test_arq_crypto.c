/* ARQ session encryption tests
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Two sessions talk to each other over a byte stream, cut into arbitrary
 * chunks the way ARQ frames would cut it.  No radio, no ARQ: this pins the
 * record layer, the handshake sequencing, the negotiation rules and the
 * airtime overhead, all of which the protocol depends on.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "unity.h"
#include "arq_crypto.h"
#include "noise_kk.h"

void setUp(void) { TEST_ASSERT_EQUAL_INT(0, noise_init()); }
static char s_dir[256];

/* Remove DIR and what the crypto tests put in it (files, one level of
 * subdirectories): runs must not pile up in /tmp. */
static void rm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[512];
    struct stat st;

    if (d == NULL)
        return;
    while ((e = readdir(d)) != NULL)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            rm_tree(path);
        else
            remove(path);
    }
    closedir(d);
    rmdir(dir);
}

void tearDown(void)
{
    if (s_dir[0])
        rm_tree(s_dir);
    s_dir[0] = '\0';
}

/* ---- a client TX queue for the pull callback -------------------------- */

typedef struct {
    uint8_t data[1 << 17];
    size_t  len, off;
} queue_t;

static size_t q_pull(uint8_t *dst, size_t max, void *ctx)
{
    queue_t *q = (queue_t *) ctx;
    size_t n = q->len - q->off;

    if (n > max)
        n = max;
    memcpy(dst, q->data + q->off, n);
    q->off += n;
    return n;
}

static void q_put(queue_t *q, const uint8_t *d, size_t n)
{
    memcpy(q->data + q->len, d, n);
    q->len += n;
}

/* ---- two endpoints ----------------------------------------------------- */

typedef struct {
    arq_xs_t x;
    queue_t  q;                     /* plaintext the client wants to send */
    uint8_t  got[1 << 17];          /* plaintext delivered to the client */
    size_t   got_len;
    size_t   sent_app;              /* the client's bytes tx_read said it carried */
    int      secure_events;
    int      failed_events;
} end_t;

static uint8_t I_PRIV[32], I_PUB[32], R_PRIV[32], R_PUB[32];

static void keys(void)
{
    memset(I_PRIV, 0x41, 32);
    memset(R_PRIV, 0x52, 32);
    TEST_ASSERT_EQUAL_INT(0, noise_pubkey(I_PRIV, I_PUB));
    TEST_ASSERT_EQUAL_INT(0, noise_pubkey(R_PRIV, R_PUB));
}

static arq_xs_params_t params(bool initiator)
{
    arq_xs_params_t p;

    p.initiator = initiator;
    p.initiator_call = "PU2UIT-2";
    p.responder_call = "PU2UIT-3";
    p.bw_token = 2;
    p.session_id = 0x2a;
    p.offer_bit = true;
    p.accept_bit = true;
    p.compress = false;
    return p;
}

static end_t *new_end(void)
{
    end_t *e = (end_t *) calloc(1, sizeof(end_t));

    TEST_ASSERT_NOT_NULL(e);
    return e;
}

static void start_pair_comp(end_t *ini, end_t *res, bool ini_comp, bool res_comp)
{
    arq_xs_params_t pi = params(true), pr = params(false);

    pi.compress = ini_comp;
    pr.compress = res_comp;

    keys();
    TEST_ASSERT_EQUAL_INT(0, arq_xs_begin_secure_with_keys(&ini->x, &pi, I_PRIV, R_PUB));
    TEST_ASSERT_EQUAL_INT(0, arq_xs_begin_secure_with_keys(&res->x, &pr, R_PRIV, I_PUB));
}

static void start_pair(end_t *ini, end_t *res) { start_pair_comp(ini, res, false, false); }

/* Feed all of `in`, a record at a time as cb_deliver_rx_data does; the last
 * event that happened is the one returned. */
static size_t feed(arq_xs_t *x, const uint8_t *in, size_t n,
                   uint8_t *out, size_t cap, arq_xs_event_t *ev)
{
    size_t got = 0;

    *ev = ARQ_XS_EV_NONE;
    while (n > 0)
    {
        static uint8_t rec[ARQ_CRYPTO_REC_RAW_MAX];
        arq_xs_event_t e;
        size_t used, p = arq_xs_rx_feed(x, in, n, &used, rec, sizeof(rec), &e);

        TEST_ASSERT_TRUE(used > 0 && used <= n && got + p <= cap);
        memcpy(out + got, rec, p);
        got += p;
        in += used;
        n -= used;
        if (e != ARQ_XS_EV_NONE) *ev = e;
        if (e == ARQ_XS_EV_FAILED) break;
    }
    return got;
}

/* Carry what `from` will send to `to`, in reads of `chunk` bytes, as the
 * carousel's blocks would.  Returns the bytes that went "on air". */
static size_t carry(end_t *from, end_t *to, size_t chunk)
{
    uint8_t buf[4096];
    static uint8_t out[1 << 17];
    size_t on_air = 0;

    for (;;)
    {
        size_t n = arq_xs_tx_read(&from->x, buf, chunk, q_pull, &from->q);
        arq_xs_event_t ev;
        size_t p;

        if (n == 0)
            break;
        on_air += n;
        from->sent_app += from->x.tx_app;
        p = feed(&to->x, buf, n, out, sizeof(out), &ev);
        memcpy(to->got + to->got_len, out, p);
        to->got_len += p;
        if (ev == ARQ_XS_EV_SECURE) to->secure_events++;
        if (ev == ARQ_XS_EV_FAILED) to->failed_events++;
    }
    return on_air;
}

static void handshake(end_t *ini, end_t *res)
{
    TEST_ASSERT_EQUAL_UINT(48, carry(ini, res, 7));    /* msg1 */
    TEST_ASSERT_EQUAL_INT(1, res->secure_events);
    TEST_ASSERT_EQUAL_UINT(48, carry(res, ini, 11));   /* msg2 */
    TEST_ASSERT_EQUAL_INT(1, ini->secure_events);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_SECURE, ini->x.state);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_SECURE, res->x.state);
}

static void fill(uint8_t *p, size_t n, unsigned seed)
{
    size_t i;

    for (i = 0; i < n; i++)
    {
        seed = seed * 1103515245u + 12345u;
        p[i] = (uint8_t) (seed >> 16);
    }
}

/* ---- the handshake ----------------------------------------------------- */

/* Nothing but the 48-byte handshake message leaves before the session is
 * secure -- not even if the client has already queued data. */
static void test_no_client_byte_leaves_before_the_handshake_completes(void)
{
    end_t *ini = new_end(), *res = new_end();
    uint8_t buf[512];

    start_pair(ini, res);
    q_put(&ini->q, (const uint8_t *) "secret", 6);

    TEST_ASSERT_EQUAL_UINT(48, arq_xs_tx_pending(&ini->x, 6));
    TEST_ASSERT_EQUAL_UINT(48, arq_xs_tx_read(&ini->x, buf, sizeof(buf), q_pull, &ini->q));
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_tx_read(&ini->x, buf, sizeof(buf), q_pull, &ini->q));
    TEST_ASSERT_EQUAL_UINT(0, ini->q.off);            /* untouched */
    TEST_ASSERT_NULL(memmem(buf, 48, "secret", 6));
    free(ini); free(res);
}

static void test_both_sides_agree_and_carry_data_both_ways(void)
{
    end_t *ini = new_end(), *res = new_end();
    static uint8_t a[9000], b[5000];

    start_pair(ini, res);
    handshake(ini, res);

    fill(a, sizeof(a), 1);
    fill(b, sizeof(b), 2);
    q_put(&ini->q, a, sizeof(a));
    q_put(&res->q, b, sizeof(b));

    carry(ini, res, 97);
    carry(res, ini, 130);

    TEST_ASSERT_EQUAL_UINT(sizeof(a), res->got_len);
    TEST_ASSERT_EQUAL_MEMORY(a, res->got, sizeof(a));
    TEST_ASSERT_EQUAL_UINT(sizeof(b), ini->got_len);
    TEST_ASSERT_EQUAL_MEMORY(b, ini->got, sizeof(b));
    TEST_ASSERT_EQUAL_STRING(res->x.fingerprint[0] ? res->x.fingerprint : "x",
                             res->x.fingerprint);
    TEST_ASSERT_EQUAL_UINT(ARQ_CRYPTO_FP_HEXLEN, strlen(ini->x.fingerprint));
    free(ini); free(res);
}

/* The receiver must not rely on deliveries ending where records do (the
 * carousel's do, a block a record): every cut of the stream, down to one byte
 * at a time, must reassemble to the same plaintext. */
static void test_any_chunking_of_the_stream_reassembles(void)
{
    static const size_t chunks[] = { 1, 2, 3, 17, 18, 19, 255, 1205 };
    size_t c;

    for (c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++)
    {
        end_t *ini = new_end(), *res = new_end();
        static uint8_t a[3000], wire[4000], out[4000 + ARQ_CRYPTO_REC_MAX];
        size_t len = 0, n, o;

        start_pair(ini, res);
        handshake(ini, res);
        fill(a, sizeof(a), (unsigned) c + 7);
        q_put(&ini->q, a, sizeof(a));
        while ((n = arq_xs_tx_read(&ini->x, wire + len, 700, q_pull, &ini->q)) > 0)
            len += n;
        for (o = 0; o < len; o += chunks[c])
        {
            arq_xs_event_t ev;
            size_t k = len - o < chunks[c] ? len - o : chunks[c];
            size_t p = feed(&res->x, wire + o, k, out, sizeof(out), &ev);
            memcpy(res->got + res->got_len, out, p);
            res->got_len += p;
            TEST_ASSERT_NOT_EQUAL(ARQ_XS_EV_FAILED, ev);
        }
        TEST_ASSERT_EQUAL_UINT(sizeof(a), res->got_len);
        TEST_ASSERT_EQUAL_MEMORY(a, res->got, sizeof(a));
        free(ini); free(res);
    }
}

/* ---- failing closed ------------------------------------------------------ */

/* BUFFER counts the client's queued bytes before the session is SECURE too,
 * as they will go out; the FSM's figure (tx_pending) still leaves them out, so
 * nothing is sent in the clear during the handshake. */
static void test_buffer_counts_the_clients_bytes_before_the_session_is_secure(void)
{
    end_t *ini = new_end(), *res = new_end();
    arq_xs_t idle;

    memset(&idle, 0, sizeof(idle));                   /* ARQ_XS_IDLE: no session yet */
    TEST_ASSERT_EQUAL_UINT(300, arq_xs_buffer_pending(&idle, 300));
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_tx_pending(&idle, 300));

    start_pair(ini, res);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_HANDSHAKE, ini->x.state);
    TEST_ASSERT_EQUAL_UINT(48 + 300 + ARQ_CRYPTO_REC_OVERHEAD, arq_xs_buffer_pending(&ini->x, 300));
    TEST_ASSERT_EQUAL_UINT(48, arq_xs_buffer_pending(&ini->x, 0));
    TEST_ASSERT_EQUAL_UINT(48, arq_xs_tx_pending(&ini->x, 300));

    handshake(ini, res);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_SECURE, ini->x.state);
    TEST_ASSERT_EQUAL_UINT(arq_xs_tx_pending(&ini->x, 300), arq_xs_buffer_pending(&ini->x, 300));
    TEST_ASSERT_EQUAL_UINT(300 + ARQ_CRYPTO_REC_OVERHEAD, arq_xs_buffer_pending(&ini->x, 300));

    ini->x.state = ARQ_XS_FAILED;                     /* a failed session's bytes are dropped */
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_buffer_pending(&ini->x, 300));
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_buffer_pending(NULL, 300));
    arq_xs_end(&ini->x); arq_xs_end(&res->x);
    free(ini); free(res);
}

static void test_wrong_key_fails_the_handshake(void)
{
    end_t *ini = new_end(), *res = new_end();
    arq_xs_params_t pi = params(true), pr = params(false);
    uint8_t other[32], other_pub[32];

    keys();
    memset(other, 0x77, 32);
    noise_pubkey(other, other_pub);
    arq_xs_begin_secure_with_keys(&ini->x, &pi, I_PRIV, R_PUB);
    /* The responder expects a different caller key. */
    arq_xs_begin_secure_with_keys(&res->x, &pr, R_PRIV, other_pub);

    carry(ini, res, 48);
    TEST_ASSERT_EQUAL_INT(1, res->failed_events);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_FAILED, res->x.state);
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_tx_pending(&res->x, 100));
    free(ini); free(res);
}

/* A mismatch in anything bound into the prologue -- here the session id --
 * fails the handshake. */
static void test_prologue_mismatch_fails_the_handshake(void)
{
    end_t *ini = new_end(), *res = new_end();
    arq_xs_params_t pi = params(true), pr = params(false);

    keys();
    pr.session_id = 0x2b;
    arq_xs_begin_secure_with_keys(&ini->x, &pi, I_PRIV, R_PUB);
    arq_xs_begin_secure_with_keys(&res->x, &pr, R_PRIV, I_PUB);
    carry(ini, res, 48);
    TEST_ASSERT_EQUAL_INT(1, res->failed_events);
    free(ini); free(res);
}

/* One flipped bit anywhere in a record ends the session, and that record's
 * plaintext is never delivered -- not even its prefix. */
static void test_tampered_record_is_never_delivered(void)
{
    end_t *ini = new_end(), *res = new_end();
    uint8_t buf[512], out[512 + ARQ_CRYPTO_REC_MAX];
    arq_xs_event_t ev;
    size_t n, p;

    start_pair(ini, res);
    handshake(ini, res);

    q_put(&ini->q, (const uint8_t *) "launch codes follow", 19);
    n = arq_xs_tx_read(&ini->x, buf, sizeof(buf), q_pull, &ini->q);
    TEST_ASSERT_EQUAL_UINT(1 + 19 + 16, n);

    buf[5] ^= 0x01;
    p = feed(&res->x, buf, n, out, sizeof(out), &ev);
    TEST_ASSERT_EQUAL_UINT(0, p);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_EV_FAILED, ev);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_FAILED, res->x.state);
    free(ini); free(res);
}

/* A length above the record limit is refused on the header alone, before a
 * body byte is buffered for it. */
static void test_oversized_length_is_refused_on_the_header(void)
{
    end_t *ini = new_end(), *res = new_end();
    uint8_t hdr[2], out[64];
    arq_xs_event_t ev;

    start_pair(ini, res);
    handshake(ini, res);

    arq_crypto_varint_put(ARQ_CRYPTO_REC_MAX + 1, hdr);
    feed(&res->x, hdr, 2, out, sizeof(out), &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_EV_FAILED, ev);
    free(ini); free(res);
}

/* The initiator cannot send records before it has the reply, so bytes glued
 * after its handshake message are a protocol violation. */
static void test_data_before_the_reply_is_refused(void)
{
    end_t *ini = new_end(), *res = new_end();
    uint8_t buf[64], out[64 + ARQ_CRYPTO_REC_MAX];
    arq_xs_event_t ev;

    start_pair(ini, res);
    arq_xs_tx_read(&ini->x, buf, 48, q_pull, &ini->q);
    buf[48] = 0x05;
    feed(&res->x, buf, 49, out, sizeof(out), &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_XS_EV_FAILED, ev);
    free(ini); free(res);
}

/* ---- overhead -------------------------------------------------------------- */

/* What encryption costs on air for a bulk transfer at each rung.  These are
 * the numbers the record-size policy was chosen for; if one moves, the
 * trade-off in arq_crypto.h needs re-examining. */
static void test_bulk_overhead_per_mode(void)
{
    /* One record per carousel block (open_block reads a block's room): 1-2 B
     * of length and a 16 B tag on the block's plaintext. */
    static const struct { size_t frame; double max_pct; } modes[] = {
        {  188, 10.7 },  /* the smallest block, BLOCK_MIN_K pieces    */
        {  452,  4.2 },
        { 1148,  1.7 },
        { 2300,  0.8 },  /* the largest, CAR_MAX_K pieces            */
    };
    size_t m;

    for (m = 0; m < sizeof(modes) / sizeof(modes[0]); m++)
    {
        end_t *ini = new_end(), *res = new_end();
        static uint8_t a[64 * 1024];
        size_t wire;
        double pct;
        char msg[96];

        start_pair(ini, res);
        handshake(ini, res);
        fill(a, sizeof(a), (unsigned) m);
        q_put(&ini->q, a, sizeof(a));
        wire = carry(ini, res, modes[m].frame);
        TEST_ASSERT_EQUAL_UINT(sizeof(a), res->got_len);

        pct = 100.0 * (double) (wire - sizeof(a)) / (double) sizeof(a);
        snprintf(msg, sizeof(msg), "block %zu B: %.2f%% overhead", modes[m].frame, pct);
        TEST_ASSERT_TRUE_MESSAGE(pct <= modes[m].max_pct, msg);
        printf("    %s\n", msg);
        free(ini); free(res);
    }
}

/* ---- compression (#506): the records carry the client's bytes compressed -- */

static void end_pair(end_t *ini, end_t *res)
{
    arq_xs_end(&ini->x); arq_xs_end(&res->x);
    free(ini); free(res);
}

static void fill_text(uint8_t *p, size_t size)
{
    size_t len = 0;

    while (len < size)
    {
        char line[96];
        int n = snprintf(line, sizeof(line), "Message %zu from the clinic: %zu patients, road %s.\n",
                         len, len * 7919 % 43, len % 3 ? "open" : "closed");
        for (int k = 0; k < n && len < size; k++)
            p[len++] = (uint8_t) line[k];
    }
}

/* Text and data that does not shrink, both ways, in blocks of every size the
 * carousel reads: what arrives is what was written, text takes far fewer bytes
 * on air, the rest almost none more, and tx_app counts the client's bytes. */
static void test_compressed_records_carry_the_same_bytes(void)
{
    static const size_t blocks[] = { 24, 60, 183, 500, 700, 2300 };
    static uint8_t text[30000], noise[30000];
    size_t i;

    fill_text(text, sizeof(text));
    fill(noise, sizeof(noise), 3);
    for (i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++)
    {
        end_t *ini = new_end(), *res = new_end();
        size_t t, z;

        start_pair_comp(ini, res, true, true);
        handshake(ini, res);
        ini->sent_app = res->sent_app = 0;
        q_put(&ini->q, text, sizeof(text));
        q_put(&res->q, noise, sizeof(noise));
        t = carry(ini, res, blocks[i]);
        z = carry(res, ini, blocks[i]);
        q_put(&ini->q, noise, 5000);               /* the model goes on from one kind to the other */
        q_put(&ini->q, text, 5000);
        carry(ini, res, blocks[i]);

        TEST_ASSERT_EQUAL_INT(0, ini->failed_events + res->failed_events);
        TEST_ASSERT_EQUAL_UINT(sizeof(text) + 10000, res->got_len);
        TEST_ASSERT_EQUAL_MEMORY(text, res->got, sizeof(text));
        TEST_ASSERT_EQUAL_MEMORY(noise, res->got + sizeof(text), 5000);
        TEST_ASSERT_EQUAL_MEMORY(text, res->got + sizeof(text) + 5000, 5000);
        TEST_ASSERT_EQUAL_UINT(sizeof(noise), ini->got_len);
        TEST_ASSERT_EQUAL_MEMORY(noise, ini->got, sizeof(noise));
        TEST_ASSERT_EQUAL_UINT(sizeof(text) + 10000, ini->sent_app);
        TEST_ASSERT_EQUAL_UINT(sizeof(noise), res->sent_app);
        if (blocks[i] >= 183)
        {
            TEST_ASSERT_LESS_THAN_UINT(sizeof(text) / 2, t);
            TEST_ASSERT_LESS_THAN_UINT(sizeof(noise) * 118 / 100, z);
        }
        end_pair(ini, res);
    }
}

/* Data that does not shrink costs a compressing session a tag byte a record and
 * nothing else: every record but the last is full, past the 18432 bytes a
 * session reads of the client at once too. */
static void test_noise_costs_a_tag_byte_a_record(void)
{
    static const size_t blocks[] = { 60, 183, 276, 700, 2300 };
    static uint8_t noise[60000];
    size_t i;

    fill(noise, sizeof(noise), 3);
    for (i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++)
    {
        end_t *ini = new_end(), *res = new_end();
        const size_t own = ARQ_CRYPTO_REC_OVERHEAD + 1, full = blocks[i] - own;
        const size_t records = (sizeof(noise) + full - 1) / full;

        start_pair_comp(ini, res, true, true);
        handshake(ini, res);
        q_put(&ini->q, noise, sizeof(noise));
        TEST_ASSERT_LESS_OR_EQUAL_UINT(sizeof(noise) + records * own, carry(ini, res, blocks[i]));
        TEST_ASSERT_EQUAL_UINT(sizeof(noise), res->got_len);
        TEST_ASSERT_EQUAL_MEMORY(noise, res->got, sizeof(noise));
        end_pair(ini, res);
    }
}

/* A record sealed by a read fits in it, compressed too, and is delivered at
 * once. */
static void test_a_compressed_record_fits_the_read(void)
{
    static const size_t reads[] = { 100, 24, 18, 600, 128, 129, 300 };
    end_t *ini = new_end(), *res = new_end();
    static uint8_t buf[600], out[1 << 17], text[30000];
    size_t i;

    start_pair_comp(ini, res, true, true);
    handshake(ini, res);
    fill_text(text, sizeof(text));
    q_put(&ini->q, text, sizeof(text));
    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
    {
        arq_xs_event_t ev;
        size_t n = arq_xs_tx_read(&ini->x, buf, reads[i], q_pull, &ini->q), app = ini->x.tx_app;

        TEST_ASSERT_TRUE(n <= reads[i]);
        TEST_ASSERT_EQUAL_UINT(app, feed(&res->x, buf, n, out, sizeof(out), &ev));
        TEST_ASSERT_EQUAL(reads[i] > ARQ_CRYPTO_REC_OVERHEAD + 1, app > 0);
    }
    end_pair(ini, res);
}

/* The two ends must agree that the session compresses: a CALL or ACCEPT
 * altered on the air fails the handshake, before any data. */
static void test_compression_on_one_side_fails_the_handshake(void)
{
    for (int i = 0; i <= 1; i++)
    {
        end_t *ini = new_end(), *res = new_end();

        start_pair_comp(ini, res, i, !i);
        carry(ini, res, 48);
        TEST_ASSERT_EQUAL_INT(0, res->secure_events);
        TEST_ASSERT_EQUAL_INT(1, res->failed_events);
        end_pair(ini, res);
    }
}

/* CLEANTXBUFFER: the client's bytes read ahead of the records are still the
 * client's to drop, and the session goes on. */
static void test_held_bytes_are_pending_and_can_be_dropped(void)
{
    end_t *ini = new_end(), *res = new_end();
    static uint8_t a[4000], buf[300], out[1 << 17];
    arq_xs_event_t ev;
    size_t n, app;

    start_pair_comp(ini, res, true, true);
    handshake(ini, res);
    fill(a, sizeof(a), 9);
    q_put(&ini->q, a, sizeof(a));
    n = arq_xs_tx_read(&ini->x, buf, sizeof(buf), q_pull, &ini->q);
    app = ini->x.tx_app;
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(sizeof(a) - app, arq_xs_tx_pending(&ini->x, 0));
    TEST_ASSERT_EQUAL_UINT(sizeof(a) - app, arq_xs_drop_held(&ini->x));
    TEST_ASSERT_EQUAL_UINT(0, arq_xs_tx_pending(&ini->x, 0));
    TEST_ASSERT_EQUAL_UINT(app, feed(&res->x, buf, n, out, sizeof(out), &ev));
    res->got_len = 0;
    q_put(&ini->q, (const uint8_t *) "after", 5);
    carry(ini, res, 200);
    TEST_ASSERT_EQUAL_UINT(5, res->got_len);
    TEST_ASSERT_EQUAL_MEMORY("after", res->got, 5);
    end_pair(ini, res);
}

/* Lazy sealing: many small client writes queued before ARQ pulls cost one
 * record, not one each. */
static void test_small_writes_coalesce_into_one_record(void)
{
    end_t *ini = new_end(), *res = new_end();
    uint8_t buf[4096];
    size_t i, n;

    start_pair(ini, res);
    handshake(ini, res);
    for (i = 0; i < 20; i++)
        q_put(&ini->q, (const uint8_t *) "0123456789", 10);

    n = arq_xs_tx_read(&ini->x, buf, sizeof(buf), q_pull, &ini->q);
    TEST_ASSERT_EQUAL_UINT(2 + 200 + 16, n);   /* one record */
    free(ini); free(res);
}

/* ---- helpers ------------------------------------------------------------ */

static void test_varint_is_minimal_and_bounded(void)
{
    uint8_t b[2];
    size_t v, len;

    for (v = 1; v <= 16383; v++)
    {
        size_t got = 0;

        len = arq_crypto_varint_put(v, b);
        TEST_ASSERT_EQUAL_INT((int) len, arq_crypto_varint_get(b, len, &got));
        TEST_ASSERT_EQUAL_UINT(v, got);
        TEST_ASSERT_EQUAL_UINT(v < 128 ? 1 : 2, len);
    }

    b[0] = 0x85; b[1] = 0x00;                  /* 5 encoded in two bytes */
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_varint_get(b, 2, &v));
    b[0] = 0x80; b[1] = 0x81;                  /* would need a third byte */
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_varint_get(b, 2, &v));
    b[0] = 0x80;
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_varint_get(b, 1, &v));   /* need more */
}

/* A record sealed by a read fits in it: the carousel block it goes in is
 * released at once, never held for the next block's tag. */
static void test_a_record_fits_the_read(void)
{
    end_t *ini = new_end(), *res = new_end();
    static uint8_t a[6000], buf[600], out[600 + ARQ_CRYPTO_REC_MAX];
    size_t reads[] = { 100, 19, 18, 600, 128, 129, 300 };
    size_t delivered = 0, i;

    start_pair(ini, res);
    handshake(ini, res);
    fill(a, sizeof(a), 7);
    q_put(&ini->q, a, sizeof(a));
    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
    {
        arq_xs_event_t ev;
        size_t n = arq_xs_tx_read(&ini->x, buf, reads[i], q_pull, &ini->q);
        size_t p = feed(&res->x, buf, n, out, sizeof(out), &ev);

        TEST_ASSERT_TRUE(n <= reads[i]);
        if (reads[i] <= ARQ_CRYPTO_REC_OVERHEAD)
            TEST_ASSERT_EQUAL_UINT(0, n);      /* no room for a byte of data */
        else
            TEST_ASSERT_TRUE(n >= reads[i] - 1);   /* a 1-B length where 2 were kept */
        TEST_ASSERT_EQUAL_UINT(n ? n - (n - 16 > 129 ? 2 : 1) - 16 : 0, p);   /* all of it, now */
        if (p) TEST_ASSERT_EQUAL_MEMORY(a + delivered, out, p);
        delivered += p;
    }
    free(ini); free(res);
}

/* Swapping the callsigns, or moving a byte between them, must not produce the
 * same prologue. */
static void test_prologue_is_unambiguous(void)
{
    arq_xs_params_t a = params(true), b = params(true);
    uint8_t pa[128], pb[128];
    size_t la, lb;

    a.initiator_call = "AB"; a.responder_call = "C";
    b.initiator_call = "A";  b.responder_call = "BC";
    la = arq_crypto_prologue(&a, pa, sizeof(pa));
    lb = arq_crypto_prologue(&b, pb, sizeof(pb));
    TEST_ASSERT_TRUE(la != lb || memcmp(pa, pb, la) != 0);

    b = a;
    b.accept_bit = false;
    lb = arq_crypto_prologue(&b, pb, sizeof(pb));
    TEST_ASSERT_TRUE(memcmp(pa, pb, la) != 0);

    /* Case must NOT matter: the air uppercases callsigns, so a station
     * configured in lowercase has to bind the same prologue as its peer. */
    a = params(true);
    b = params(true);
    b.initiator_call = "pu2uit-2";
    la = arq_crypto_prologue(&a, pa, sizeof(pa));
    lb = arq_crypto_prologue(&b, pb, sizeof(pb));
    TEST_ASSERT_EQUAL_UINT(la, lb);
    TEST_ASSERT_EQUAL_MEMORY(pa, pb, la);
}

/* ---- negotiation --------------------------------------------------------- */


static void write_file(const char *path, const uint8_t *d, size_t n, int mode)
{
    FILE *f = fopen(path, "wb");

    TEST_ASSERT_NOT_NULL(f);
    fwrite(d, 1, n, f);
    fclose(f);
    chmod(path, (mode_t) mode);
}

static void make_keys_dir(void)
{
    char path[400];

    keys();
    snprintf(s_dir, sizeof(s_dir), "/tmp/mercury-crypto-test-%d", (int) getpid());
    mkdir(s_dir, 0700);
    snprintf(path, sizeof(path), "%s/peers", s_dir);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/station.key", s_dir);
    write_file(path, I_PRIV, 32, 0600);
    snprintf(path, sizeof(path), "%s/peers/PU2UIT-3.pub", s_dir);
    write_file(path, R_PUB, 32, 0644);
}

static void configure(arq_crypto_mode_t mode)
{
    char key[400], peers[400];

    snprintf(key, sizeof(key), "%s/station.key", s_dir);
    snprintf(peers, sizeof(peers), "%s/peers", s_dir);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(mode, key, peers));
}

static void test_negotiation_follows_the_mode(void)
{
    make_keys_dir();

    configure(ARQ_CRYPTO_OFF);
    TEST_ASSERT_FALSE(arq_crypto_should_offer("PU2UIT-3"));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_CLEAR, arq_crypto_answer_call("PU2UIT-3", true));

    configure(ARQ_CRYPTO_OPTIONAL);
    TEST_ASSERT_TRUE(arq_crypto_should_offer("PU2UIT-3"));
    TEST_ASSERT_TRUE(arq_crypto_should_offer("pu2uit-3"));        /* case-folded */
    TEST_ASSERT_FALSE(arq_crypto_should_offer("PU2UIT-9"));       /* no key */
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_SECURE, arq_crypto_answer_call("PU2UIT-3", true));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_CLEAR,  arq_crypto_answer_call("PU2UIT-3", false));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_CLEAR,  arq_crypto_answer_call("PU2UIT-9", true));
    TEST_ASSERT_TRUE(arq_crypto_may_call("PU2UIT-9", NULL));

    /* ENCRYPT OFF for clients that encrypt end to end. */
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_set_client_off(true));
    TEST_ASSERT_FALSE(arq_crypto_should_offer("PU2UIT-3"));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_CLEAR, arq_crypto_answer_call("PU2UIT-3", true));

    configure(ARQ_CRYPTO_REQUIRED);
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_set_client_off(true));  /* refused */
    TEST_ASSERT_TRUE(arq_crypto_should_offer("PU2UIT-3"));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_SECURE, arq_crypto_answer_call("PU2UIT-3", true));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_REFUSE, arq_crypto_answer_call("PU2UIT-3", false));
    TEST_ASSERT_EQUAL_INT(ARQ_CRYPTO_ANSWER_REFUSE, arq_crypto_answer_call("PU2UIT-9", true));
    TEST_ASSERT_FALSE(arq_crypto_may_call("PU2UIT-9", NULL));
    TEST_ASSERT_TRUE(arq_crypto_may_call("PU2UIT-3", NULL));
}

/* A callsign off the air must never become a path outside peers_dir. */
static void test_callsign_cannot_escape_the_peers_dir(void)
{
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OPTIONAL);
    TEST_ASSERT_EQUAL_INT(0,  arq_crypto_peer_key("PU2UIT-3", pub));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("../station", pub));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("..", pub));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("A/B", pub));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("", pub));
}

static void test_missing_station_key_refuses_to_start(void)
{
    make_keys_dir();
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_configure(ARQ_CRYPTO_OPTIONAL,
                                                   "/nonexistent/station.key", s_dir));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF,
                                                  "/nonexistent/station.key", s_dir));
}

/* ---- key management from the control port (#732) ---------------------- */

static void test_station_pubkey_is_the_public_half_only(void)
{
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OPTIONAL);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_station_pubkey(pub));
    TEST_ASSERT_EQUAL_MEMORY(I_PUB, pub, 32);

    /* [crypto] off loads nothing, but the key on disk is still reported. */
    configure(ARQ_CRYPTO_OFF);
    memset(pub, 0, sizeof(pub));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_station_pubkey(pub));
    TEST_ASSERT_EQUAL_MEMORY(I_PUB, pub, 32);

    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF,
                                                  "/nonexistent/station.key", s_dir));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_station_pubkey(pub));
}

static void test_peer_add_writes_a_key_the_lookup_finds(void)
{
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OPTIONAL);
    TEST_ASSERT_FALSE(arq_crypto_should_offer("PY2NEW"));

    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_add("py2new", R_PUB));   /* uppercased */
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_key("PY2NEW", pub));
    TEST_ASSERT_EQUAL_MEMORY(R_PUB, pub, 32);
    TEST_ASSERT_TRUE(arq_crypto_should_offer("PY2NEW"));             /* at once */

    /* the same key again is fine; another key is never written over */
    TEST_ASSERT_EQUAL_INT(0,  arq_crypto_peer_add("PY2NEW", R_PUB));
    TEST_ASSERT_EQUAL_INT(-2, arq_crypto_peer_add("PY2NEW", I_PUB));
    TEST_ASSERT_EQUAL_INT(0,  arq_crypto_peer_key("PY2NEW", pub));
    TEST_ASSERT_EQUAL_MEMORY(R_PUB, pub, 32);
}

static void test_peer_add_refuses_bad_names_and_keys(void)
{
    static const uint8_t zero[32];
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OFF);
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add("../station", R_PUB));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add("A/B", R_PUB));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add("", R_PUB));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add("PY2ZERO", zero));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2ZERO", pub));

    /* the station key is never touched */
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_station_pubkey(pub));
    TEST_ASSERT_EQUAL_MEMORY(I_PUB, pub, 32);
}

static void test_peer_del_removes_only_that_key(void)
{
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OPTIONAL);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_add("PY2NEW", R_PUB));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_del("py2new"));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2NEW", pub));
    TEST_ASSERT_FALSE(arq_crypto_should_offer("PY2NEW"));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_del("PY2NEW"));         /* gone */
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_del("../station"));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_key("PU2UIT-3", pub));   /* kept */
}

typedef struct {
    int  n;
    char calls[8][20];
} listed_t;

static int collect(const char *call, const char *fp, void *ctx)
{
    listed_t *l = (listed_t *) ctx;

    TEST_ASSERT_EQUAL_size_t(ARQ_CRYPTO_FP_HEXLEN, strlen(fp));
    if (l->n < 8)
        snprintf(l->calls[l->n++], 20, "%s", call);
    return 0;
}

static void test_peer_list_shows_what_the_lookup_would_find(void)
{
    char path[400];
    listed_t l;
    int i, saw_old = 0, saw_new = 0;

    make_keys_dir();
    configure(ARQ_CRYPTO_OFF);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_add("PY2NEW", R_PUB));
    /* never looked up, so never listed: a lowercase name, a short key */
    snprintf(path, sizeof(path), "%s/peers/py2low.pub", s_dir);
    write_file(path, R_PUB, 32, 0644);
    snprintf(path, sizeof(path), "%s/peers/PY2SHORT.pub", s_dir);
    write_file(path, R_PUB, 31, 0644);

    memset(&l, 0, sizeof(l));
    TEST_ASSERT_EQUAL_INT(2, arq_crypto_peer_list(collect, &l));
    for (i = 0; i < l.n; i++)
    {
        saw_old |= strcmp(l.calls[i], "PU2UIT-3") == 0;
        saw_new |= strcmp(l.calls[i], "PY2NEW") == 0;
    }
    TEST_ASSERT_TRUE(saw_old && saw_new);

    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF, NULL, "/nonexistent"));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_list(collect, &l));
}

/* "Never replaced" holds for a file that is not a valid key too. */
static void test_peer_add_never_replaces_a_malformed_file(void)
{
    char path[400];
    uint8_t pub[32];

    make_keys_dir();
    configure(ARQ_CRYPTO_OFF);
    snprintf(path, sizeof(path), "%s/peers/PY2BAD.pub", s_dir);
    write_file(path, R_PUB, 31, 0644);
    TEST_ASSERT_EQUAL_INT(-2, arq_crypto_peer_add("PY2BAD", R_PUB));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2BAD", pub));  /* untouched */
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_del("PY2BAD"));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_add("PY2BAD", R_PUB));
}

static void test_keys_as_hex(void)
{
    char hex[65], want[65], line[80];
    uint8_t pub[32];
    int i;

    make_keys_dir();
    configure(ARQ_CRYPTO_OFF);
    for (i = 0; i < 32; i++)
        snprintf(want + 2 * i, 3, "%02x", I_PUB[i]);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_station_pubkey_hex(hex));
    TEST_ASSERT_EQUAL_STRING(want, hex);

    for (i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02X", R_PUB[i]);              /* either case */
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_add_hex("PY2HEX", hex));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_key("PY2HEX", pub));
    TEST_ASSERT_EQUAL_MEMORY(R_PUB, pub, 32);

    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add_hex("PY2H2", "0011"));
    snprintf(line, sizeof(line), "%s00", hex);                    /* too long */
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add_hex("PY2H2", line));
    snprintf(line, sizeof(line), "%s", hex);
    line[10] = 'g';
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add_hex("PY2H2", line));
    line[10] = ':';                     /* a separator sodium_hex2bin could skip */
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add_hex("PY2H2", line));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_add_hex("PY2H2", NULL));
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2H2", pub));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_no_client_byte_leaves_before_the_handshake_completes);
    RUN_TEST(test_buffer_counts_the_clients_bytes_before_the_session_is_secure);
    RUN_TEST(test_both_sides_agree_and_carry_data_both_ways);
    RUN_TEST(test_any_chunking_of_the_stream_reassembles);
    RUN_TEST(test_wrong_key_fails_the_handshake);
    RUN_TEST(test_prologue_mismatch_fails_the_handshake);
    RUN_TEST(test_tampered_record_is_never_delivered);
    RUN_TEST(test_oversized_length_is_refused_on_the_header);
    RUN_TEST(test_data_before_the_reply_is_refused);
    RUN_TEST(test_bulk_overhead_per_mode);
    RUN_TEST(test_small_writes_coalesce_into_one_record);
    RUN_TEST(test_compressed_records_carry_the_same_bytes);
    RUN_TEST(test_noise_costs_a_tag_byte_a_record);
    RUN_TEST(test_a_compressed_record_fits_the_read);
    RUN_TEST(test_compression_on_one_side_fails_the_handshake);
    RUN_TEST(test_held_bytes_are_pending_and_can_be_dropped);
    RUN_TEST(test_varint_is_minimal_and_bounded);
    RUN_TEST(test_a_record_fits_the_read);
    RUN_TEST(test_prologue_is_unambiguous);
    RUN_TEST(test_negotiation_follows_the_mode);
    RUN_TEST(test_callsign_cannot_escape_the_peers_dir);
    RUN_TEST(test_missing_station_key_refuses_to_start);
    RUN_TEST(test_station_pubkey_is_the_public_half_only);
    RUN_TEST(test_peer_add_writes_a_key_the_lookup_finds);
    RUN_TEST(test_peer_add_refuses_bad_names_and_keys);
    RUN_TEST(test_peer_del_removes_only_that_key);
    RUN_TEST(test_peer_list_shows_what_the_lookup_would_find);
    RUN_TEST(test_peer_add_never_replaces_a_malformed_file);
    RUN_TEST(test_keys_as_hex);
    return UNITY_END();
}
