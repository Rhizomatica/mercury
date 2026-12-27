/* Optional encryption of ARQ sessions
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * See arq_crypto.h for the wire format and for why the record layer sits
 * where it does.
 */

#include <ctype.h>
#include <dirent.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "arq_crypto.h"
#include "car_comp.h"
#include "hermes_log.h"

#if defined(ARQ_HAVE_CRYPTO)
#include <sodium.h>
#endif

#define LOG_COMP "crypto"

static arq_crypto_mode_t s_mode = ARQ_CRYPTO_OFF;
/* Set from the TNC thread, read on the ARQ threads. */
static atomic_bool       s_client_off = false;
static bool              s_have_station_key = false;
static uint8_t           s_station_priv[ARQ_CRYPTO_KEYLEN];
static char              s_peers_dir[512];
static char              s_key_file[512];

/* ---- small helpers ---------------------------------------------------- */

static void wipe(void *p, size_t n)
{
#if defined(ARQ_HAVE_CRYPTO)
    sodium_memzero(p, n);
#else
    volatile uint8_t *v = (volatile uint8_t *) p;
    while (n--) *v++ = 0;
#endif
}

/* Read a file that must be exactly `len` bytes. */
static int read_exact_file(const char *path, uint8_t *out, size_t len)
{
    FILE *f;
    size_t got;
    int extra;

    if (path == NULL || path[0] == '\0')
        return -1;

    f = fopen(path, "rb");
    if (f == NULL)
        return -1;

    got = fread(out, 1, len, f);
    extra = fgetc(f);
    fclose(f);

    /* Too short or too long is a malformed key, not a truncated one. */
    return (got == len && extra == EOF) ? 0 : -1;
}

/* ---- configuration ---------------------------------------------------- */

bool arq_crypto_available(void)
{
#if defined(ARQ_HAVE_CRYPTO)
    return true;
#else
    return false;
#endif
}

const char *arq_crypto_mode_name(arq_crypto_mode_t mode)
{
    switch (mode)
    {
    case ARQ_CRYPTO_OPTIONAL: return "optional";
    case ARQ_CRYPTO_REQUIRED: return "required";
    default:                  return "off";
    }
}

int arq_crypto_mode_from_name(const char *name, arq_crypto_mode_t *out)
{
    if (name == NULL || out == NULL)
        return -1;
    if (strcmp(name, "off") == 0)      { *out = ARQ_CRYPTO_OFF;      return 0; }
    if (strcmp(name, "optional") == 0) { *out = ARQ_CRYPTO_OPTIONAL; return 0; }
    if (strcmp(name, "required") == 0) { *out = ARQ_CRYPTO_REQUIRED; return 0; }
    return -1;
}

arq_crypto_mode_t arq_crypto_mode(void)
{
    return s_mode;
}

int arq_crypto_configure(arq_crypto_mode_t mode, const char *key_file,
                         const char *peers_dir)
{
    wipe(s_station_priv, sizeof(s_station_priv));
    s_have_station_key = false;
    atomic_store(&s_client_off, false);
    s_mode = mode;
    snprintf(s_peers_dir, sizeof(s_peers_dir), "%s", peers_dir ? peers_dir : "");
    snprintf(s_key_file, sizeof(s_key_file), "%s", key_file ? key_file : "");

    if (mode == ARQ_CRYPTO_OFF)
        return 0;

    if (!arq_crypto_available())
    {
        HLOGE(LOG_COMP, "[crypto] mode = %s, but this build has no crypto "
              "backend (libsodium); refusing to run unencrypted",
              arq_crypto_mode_name(mode));
        return -1;
    }

#if defined(ARQ_HAVE_CRYPTO)
    if (noise_init() != 0)
    {
        HLOGE(LOG_COMP, "libsodium failed to initialise");
        return -1;
    }
#endif

    if (read_exact_file(key_file, s_station_priv, sizeof(s_station_priv)) != 0)
    {
        HLOGE(LOG_COMP, "cannot read the station key from \"%s\" "
              "(it must be exactly 32 bytes)", key_file ? key_file : "");
        return -1;
    }

#if !defined(_WIN32)
    {
        struct stat st;

        /* The same hygiene ssh applies to its private keys, as a warning:
         * the installer writes 0600, so anything else is worth a look. */
        if (stat(key_file, &st) == 0 && (st.st_mode & 077) != 0)
            HLOGW(LOG_COMP, "station key \"%s\" is readable by other users "
                  "(mode %03o); it should be 0600", key_file,
                  (unsigned) (st.st_mode & 0777));
    }
#endif

    s_have_station_key = true;
    HLOGI(LOG_COMP, "ARQ encryption %s (Noise_KK_25519_ChaChaPoly_SHA256), "
          "peer keys in \"%s\"", arq_crypto_mode_name(mode), s_peers_dir);
    return 0;
}

int arq_crypto_set_client_off(bool off)
{
    if (off && s_mode == ARQ_CRYPTO_REQUIRED)
        return -1;
    atomic_store(&s_client_off, off);
    return 0;
}

bool arq_crypto_client_off(void)
{
    return atomic_load(&s_client_off);
}

/* CALLSIGN as a peer file is named: uppercased, and only letters, digits and
 * '-'.  It may have come off the air unauthenticated, so nothing else ever
 * reaches the filesystem and it cannot name anything outside peers_dir. */
static int normalise_call(const char *callsign, char call[ARQ_CRYPTO_CALL_BUF])
{
    size_t i, n;

    if (callsign == NULL)
        return -1;
    n = strlen(callsign);
    if (n == 0 || n >= ARQ_CRYPTO_CALL_BUF - 1)
        return -1;
    for (i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char) callsign[i];

        if (!(isalnum(c) || c == '-'))
            return -1;
        call[i] = (char) toupper(c);
    }
    call[n] = '\0';
    return 0;
}

static int peer_path(const char *callsign, char *path, size_t cap)
{
    char call[ARQ_CRYPTO_CALL_BUF];

    if (s_peers_dir[0] == '\0' || normalise_call(callsign, call) != 0)
        return -1;
    snprintf(path, cap, "%s/%s.pub", s_peers_dir, call);
    return 0;
}

int arq_crypto_peer_key(const char *callsign, uint8_t pub_out[ARQ_CRYPTO_KEYLEN])
{
    char path[600];

    if (pub_out == NULL || peer_path(callsign, path, sizeof(path)) != 0)
        return -1;
    return read_exact_file(path, pub_out, ARQ_CRYPTO_KEYLEN);
}

/* ---- key management from the control port ----------------------------- */

int arq_crypto_station_pubkey(uint8_t pub_out[ARQ_CRYPTO_KEYLEN])
{
#if defined(ARQ_HAVE_CRYPTO)
    uint8_t priv[ARQ_CRYPTO_KEYLEN];
    int rc;

    if (pub_out == NULL)
        return -1;
    if (s_have_station_key)
        return noise_pubkey(s_station_priv, pub_out) == 0 ? 0 : -1;

    /* [crypto] off: nothing was loaded.  Read the key now, derive, forget. */
    if (noise_init() != 0 ||
        read_exact_file(s_key_file, priv, sizeof(priv)) != 0)
    {
        wipe(priv, sizeof(priv));
        return -1;
    }
    rc = noise_pubkey(priv, pub_out) == 0 ? 0 : -1;
    wipe(priv, sizeof(priv));
    return rc;
#else
    (void) pub_out;
    return -1;
#endif
}

int arq_crypto_station_pubkey_hex(char hex_out[ARQ_CRYPTO_KEY_HEXLEN + 1])
{
#if defined(ARQ_HAVE_CRYPTO)
    uint8_t pub[ARQ_CRYPTO_KEYLEN];

    if (hex_out == NULL || arq_crypto_station_pubkey(pub) != 0)
        return -1;
    sodium_bin2hex(hex_out, ARQ_CRYPTO_KEY_HEXLEN + 1, pub, sizeof(pub));
    return 0;
#else
    (void) hex_out;
    return -1;
#endif
}

int arq_crypto_peer_add(const char *callsign, const uint8_t pub[ARQ_CRYPTO_KEYLEN])
{
#if defined(ARQ_HAVE_CRYPTO)
    char path[600], tmp[620];
    uint8_t have[ARQ_CRYPTO_KEYLEN];
    static const uint8_t zero[ARQ_CRYPTO_KEYLEN];
    FILE *f;
    size_t put;
    int closed;

    if (pub == NULL || peer_path(callsign, path, sizeof(path)) != 0 ||
        sodium_memcmp(pub, zero, ARQ_CRYPTO_KEYLEN) == 0)
        return -1;

    if (read_exact_file(path, have, sizeof(have)) == 0)
        return memcmp(have, pub, sizeof(have)) == 0 ? 0 : -2;
    /* A file that is not a valid key is not ours to fix either: the operator
     * put it there, or something went wrong worth a look. */
    f = fopen(path, "rb");
    if (f != NULL)
    {
        fclose(f);
        HLOGW(LOG_COMP, "\"%s\" is there but is not a 32-byte key; not replacing it",
              path);
        return -2;
    }

    /* Under another name first, then into place: the ARQ threads read peer
     * files at any moment and must never see half a key. */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (f == NULL)
    {
        HLOGW(LOG_COMP, "cannot write \"%s\"", tmp);
        return -1;
    }
    put = fwrite(pub, 1, ARQ_CRYPTO_KEYLEN, f);
    closed = fclose(f);
    if (put != ARQ_CRYPTO_KEYLEN || closed != 0 || rename(tmp, path) != 0)
    {
        HLOGW(LOG_COMP, "cannot write \"%s\"", path);
        (void) remove(tmp);
        return -1;
    }
    HLOGI(LOG_COMP, "peer key added: \"%s\"", path);
    return 0;
#else
    (void) callsign; (void) pub;
    return -1;
#endif
}

int arq_crypto_peer_add_hex(const char *callsign, const char *hex)
{
#if defined(ARQ_HAVE_CRYPTO)
    uint8_t pub[ARQ_CRYPTO_KEYLEN];
    size_t got = 0;
    const char *end = NULL;

    if (hex == NULL || strlen(hex) != ARQ_CRYPTO_KEY_HEXLEN ||
        sodium_hex2bin(pub, sizeof(pub), hex, ARQ_CRYPTO_KEY_HEXLEN, NULL,
                       &got, &end) != 0 ||
        got != sizeof(pub) || end != hex + ARQ_CRYPTO_KEY_HEXLEN)
        return -1;
    return arq_crypto_peer_add(callsign, pub);
#else
    (void) callsign; (void) hex;
    return -1;
#endif
}

int arq_crypto_peer_del(const char *callsign)
{
#if defined(ARQ_HAVE_CRYPTO)
    char path[600];

    if (peer_path(callsign, path, sizeof(path)) != 0 || remove(path) != 0)
        return -1;
    HLOGI(LOG_COMP, "peer key removed: \"%s\"", path);
    return 0;
#else
    (void) callsign;
    return -1;
#endif
}

int arq_crypto_peer_list(arq_crypto_peer_cb cb, void *ctx)
{
#if defined(ARQ_HAVE_CRYPTO)
    DIR *d;
    struct dirent *e;
    int count = 0;

    if (cb == NULL || s_peers_dir[0] == '\0')
        return -1;
    d = opendir(s_peers_dir);
    if (d == NULL)
        return -1;

    while ((e = readdir(d)) != NULL)
    {
        char name[ARQ_CRYPTO_CALL_BUF], call[ARQ_CRYPTO_CALL_BUF];
        char fp[ARQ_CRYPTO_FP_HEXLEN + 1];
        uint8_t pub[ARQ_CRYPTO_KEYLEN];
        size_t n = strlen(e->d_name);

        /* <CALL>.pub as Mercury looks it up: anything else in the directory
         * (a .tmp, a lowercase name it would never read) is not listed. */
        if (n <= 4 || n - 4 >= sizeof(name) || strcmp(e->d_name + n - 4, ".pub") != 0)
            continue;
        memcpy(name, e->d_name, n - 4);
        name[n - 4] = '\0';
        if (normalise_call(name, call) != 0 || strcmp(name, call) != 0 ||
            arq_crypto_peer_key(call, pub) != 0)
            continue;
        arq_crypto_fingerprint(pub, fp);
        count++;
        if (cb(call, fp, ctx) != 0)
            break;
    }
    closedir(d);
    return count;
#else
    (void) cb; (void) ctx;
    return -1;
#endif
}

/* ---- negotiation ------------------------------------------------------- */

static bool can_secure_with(const char *peer)
{
    uint8_t pub[ARQ_CRYPTO_KEYLEN];
    bool ok;

    if (s_mode == ARQ_CRYPTO_OFF || !arq_crypto_available() ||
        !s_have_station_key || atomic_load(&s_client_off))
        return false;

    ok = (arq_crypto_peer_key(peer, pub) == 0);
    wipe(pub, sizeof(pub));
    return ok;
}

bool arq_crypto_should_offer(const char *callee)
{
    return can_secure_with(callee);
}

bool arq_crypto_may_call(const char *callee, const char **why)
{
    if (s_mode != ARQ_CRYPTO_REQUIRED)
        return true;

    if (!can_secure_with(callee))
    {
        if (why != NULL)
            *why = "encryption is required and there is no key for this station";
        return false;
    }
    return true;
}

arq_crypto_answer_t arq_crypto_answer_call(const char *caller, bool offered)
{
    if (offered && can_secure_with(caller))
        return ARQ_CRYPTO_ANSWER_SECURE;

    /* Required mode never lets a session go clear.  Not answering is the
     * refusal: there is no session yet to disconnect. */
    if (s_mode == ARQ_CRYPTO_REQUIRED)
        return ARQ_CRYPTO_ANSWER_REFUSE;

    return ARQ_CRYPTO_ANSWER_CLEAR;
}

/* ---- helpers ------------------------------------------------------------ */

size_t arq_crypto_varint_put(size_t v, uint8_t out[ARQ_CRYPTO_REC_HDR_MAX])
{
    if (v < 0x80)
    {
        out[0] = (uint8_t) v;
        return 1;
    }
    out[0] = (uint8_t) (0x80 | (v & 0x7F));
    out[1] = (uint8_t) (v >> 7);
    return 2;
}

int arq_crypto_varint_get(const uint8_t *in, size_t in_len, size_t *v_out)
{
    size_t v;

    if (in_len < 1)
        return 0;
    if ((in[0] & 0x80) == 0)
    {
        *v_out = in[0];
        return 1;
    }
    if (in_len < 2)
        return 0;
    if ((in[1] & 0x80) != 0)
        return -1;                       /* no third byte: records are small */
    v = (size_t) (in[0] & 0x7F) | ((size_t) in[1] << 7);
    if (v < 0x80)
        return -1;                       /* not the minimal encoding */
    *v_out = v;
    return 2;
}

size_t arq_crypto_prologue(const arq_xs_params_t *p, uint8_t *out, size_t cap)
{
    size_t n = 0;
    size_t tag_len = strlen(ARQ_CRYPTO_PROLOGUE_TAG);
    size_t ic = strlen(p->initiator_call);
    size_t rc = strlen(p->responder_call);

    if (cap < tag_len + 2 + ic + rc + 5 || ic > 255 || rc > 255)
        return 0;

    /* Length-prefixed callsigns, so "AB"+"C" and "A"+"BC" cannot collide.
     * Uppercased, because that is how they travel: the CALL frame's encoder
     * uppercases the source callsign, so a station configured as "pu2uit-2"
     * is "PU2UIT-2" to its peer -- and a case difference here would fail
     * every handshake. */
    memcpy(out + n, ARQ_CRYPTO_PROLOGUE_TAG, tag_len);  n += tag_len;
    out[n++] = (uint8_t) ic;
    for (size_t i = 0; i < ic; i++)
        out[n++] = (uint8_t) toupper((unsigned char) p->initiator_call[i]);
    out[n++] = (uint8_t) rc;
    for (size_t i = 0; i < rc; i++)
        out[n++] = (uint8_t) toupper((unsigned char) p->responder_call[i]);
    out[n++] = p->bw_token;
    out[n++] = p->session_id;
    /* The literal negotiation bits, even though a handshake only runs when
     * both are set: it keeps the transcript unambiguous if that field ever
     * grows more meanings. */
    out[n++] = p->offer_bit ? 1 : 0;
    out[n++] = p->accept_bit ? 1 : 0;
    /* Only when it compresses: any other session's prologue is 1.9.28's. */
    if (p->compress)
        out[n++] = 'z';
    return n;
}

void arq_crypto_fingerprint(const uint8_t pub[ARQ_CRYPTO_KEYLEN],
                            char out[ARQ_CRYPTO_FP_HEXLEN + 1])
{
#if defined(ARQ_HAVE_CRYPTO)
    uint8_t digest[crypto_hash_sha256_BYTES];
    int i;

    crypto_hash_sha256(digest, pub, ARQ_CRYPTO_KEYLEN);
    for (i = 0; i < ARQ_CRYPTO_FP_HEXLEN / 2; i++)
        snprintf(out + 2 * i, 3, "%02x", digest[i]);
#else
    (void) pub;
    out[0] = '\0';
#endif
}

/* ---- sessions ------------------------------------------------------------ */

void arq_xs_begin_clear(arq_xs_t *x)
{
    arq_xs_end(x);
    x->state = ARQ_XS_CLEAR;
}

void arq_xs_end(arq_xs_t *x)
{
    if (x == NULL)
        return;
    /* Keys, the partial inbound record and any unsent sealed bytes all go:
     * a record cut off by a disconnect never delivers its plaintext prefix.
     * The models hold the session's text, and car_comp_free wipes them. */
    if (x->held != NULL)
    {
        wipe(x->held, ARQ_CRYPTO_REC_RAW_MAX);
        free(x->held);
    }
    car_comp_free(x->comp_tx);
    car_comp_free(x->comp_rx);
    wipe(x, sizeof(*x));
    x->state = ARQ_XS_IDLE;
}

static void xs_fail(arq_xs_t *x, arq_xs_event_t *ev)
{
    arq_xs_end(x);
    x->state = ARQ_XS_FAILED;
    if (ev != NULL)
        *ev = ARQ_XS_EV_FAILED;
}

int arq_xs_begin_secure_with_keys(arq_xs_t *x, const arq_xs_params_t *p,
                                  const uint8_t self_priv[ARQ_CRYPTO_KEYLEN],
                                  const uint8_t peer_pub[ARQ_CRYPTO_KEYLEN])
{
#if defined(ARQ_HAVE_CRYPTO)
    uint8_t prologue[128];
    size_t plen;
    int n;

    if (x == NULL || p == NULL || self_priv == NULL || peer_pub == NULL)
        return -1;

    arq_xs_end(x);
    x->initiator = p->initiator;
    arq_crypto_fingerprint(peer_pub, x->fingerprint);
    if (p->compress)
    {
        x->comp    = true;
        x->comp_tx = car_comp_open();
        x->comp_rx = car_comp_open();
        x->held    = malloc(ARQ_CRYPTO_REC_RAW_MAX);
        if (x->comp_tx == NULL || x->comp_rx == NULL || x->held == NULL)
        {
            /* The peer took the offer and will compress: no plain session. */
            HLOGE(LOG_COMP, "no memory for the compression models");
            xs_fail(x, NULL);
            return -1;
        }
    }

    plen = arq_crypto_prologue(p, prologue, sizeof(prologue));
    if (plen == 0 ||
        noise_kk_init(&x->hs, p->initiator, prologue, plen, self_priv, peer_pub) != 0)
    {
        xs_fail(x, NULL);
        return -1;
    }

    if (p->initiator)
    {
        /* Handshake payloads stay empty: KK's first message offers only weak
         * forward secrecy, so nothing is sent in it. */
        n = noise_kk_write(&x->hs, NULL, 0, x->hs_out, sizeof(x->hs_out));
        if (n != ARQ_CRYPTO_HS_MSG_LEN)
        {
            xs_fail(x, NULL);
            return -1;
        }
        x->hs_out_len = (size_t) n;
    }

    x->state = ARQ_XS_HANDSHAKE;
    return 0;
#else
    (void) p; (void) self_priv; (void) peer_pub;
    if (x != NULL)
        xs_fail(x, NULL);
    return -1;
#endif
}

int arq_xs_begin_secure(arq_xs_t *x, const arq_xs_params_t *p,
                        const uint8_t peer_pub[ARQ_CRYPTO_KEYLEN])
{
    if (!s_have_station_key)
    {
        if (x != NULL)
            xs_fail(x, NULL);
        return -1;
    }
    return arq_xs_begin_secure_with_keys(x, p, s_station_priv, peer_pub);
}

/* Plaintext as it will go out: one record's overhead per ARQ_CRYPTO_REC_MAX,
 * as tx_read seals at most that much a record (#410 review). */
static size_t sealed_size(size_t plaintext)
{
    if (plaintext == 0)
        return 0;
    return plaintext + ARQ_CRYPTO_REC_OVERHEAD *
           ((plaintext + ARQ_CRYPTO_REC_MAX - 1) / ARQ_CRYPTO_REC_MAX);
}

size_t arq_xs_buffer_pending(const arq_xs_t *x, size_t plaintext_waiting)
{
    if (x == NULL)
        return 0;
    switch (x->state)
    {
    case ARQ_XS_IDLE:
        /* No session yet: they go in the clear or sealed, as it turns out;
         * counted as they are. */
        return plaintext_waiting;
    case ARQ_XS_HANDSHAKE:
        return (x->hs_out_len - x->hs_out_off) + sealed_size(plaintext_waiting);
    default:
        return arq_xs_tx_pending(x, plaintext_waiting);
    }
}

size_t arq_xs_tx_pending(const arq_xs_t *x, size_t plaintext_waiting)
{
    size_t n;

    if (x == NULL)
        return 0;

    switch (x->state)
    {
    case ARQ_XS_CLEAR:
        return plaintext_waiting;
    case ARQ_XS_HANDSHAKE:
        /* Only our own handshake message: client bytes wait for SECURE. */
        return x->hs_out_len - x->hs_out_off;
    case ARQ_XS_SECURE:
        n = (x->hs_out_len - x->hs_out_off) + (x->sealed_len - x->sealed_off);
        plaintext_waiting += x->held_len - x->held_off;
        return n + sealed_size(plaintext_waiting);
    default:
        return 0;
    }
}

/* The least room worth another record in the same block: 18 bytes of it are
 * the record's own. */
#define COMP_RECORD_MIN 32

size_t arq_xs_drop_held(arq_xs_t *x)
{
    size_t n = x->held_len - x->held_off;

    x->held_len = x->held_off = 0;
    return n;
}

#if defined(ARQ_HAVE_CRYPTO)
/* A record's plaintext with compression on, at most `cap` bytes: the tag and
 * the client's bytes that fill it (the carousel's open_block does the same for
 * a session in the clear).  *app is how many of the client's bytes it carries;
 * 0, and returns 0, when there are none. */
static size_t fill_compressed(arq_xs_t *x, uint8_t *pt, size_t cap,
                              arq_xs_pull_fn pull, void *ctx, size_t *app)
{
    const uint8_t *in;
    size_t avail, raw, used = 0, n;

    *app = 0;
    /* Topped up before every record, as the carousel's buffer is: one emptied
     * first would end each read with a short record. */
    avail = x->held_len - x->held_off;
    if (x->held_off > 0)
        memmove(x->held, x->held + x->held_off, avail);
    x->held_off = 0;
    if (avail < ARQ_CRYPTO_REC_RAW_MAX)
        avail += pull(x->held + avail, ARQ_CRYPTO_REC_RAW_MAX - avail, ctx);
    x->held_len = avail;
    in = x->held;
    if (avail == 0 || cap < 2)
        return 0;

    /* Compressed, or as they came, whichever carries more (car_comp_wins). */
    n = car_comp_encode(x->comp_tx, in, avail, pt + 1, cap - 1, &used);
    if (n == (size_t) -1)
        return (size_t) -1;
    raw = avail < cap - 1 ? avail : cap - 1;
    if (car_comp_wins(used, n, raw))
        pt[0] = 1;
    else
    {
        car_comp_absorb(x->comp_tx, in + used, raw - used);
        pt[0] = 0;
        memcpy(pt + 1, in, raw);
        n = used = raw;
    }
    x->held_off += used;
    *app = used;
    return n + 1;
}
#endif

size_t arq_xs_tx_read(arq_xs_t *x, uint8_t *buf, size_t len,
                      arq_xs_pull_fn pull, void *ctx)
{
    size_t n = 0;

    if (x == NULL || buf == NULL || len == 0)
        return 0;
    x->tx_app = 0;

    if (x->state == ARQ_XS_CLEAR)
        return x->tx_app = pull != NULL ? pull(buf, len, ctx) : 0;

    /* Our handshake message goes first, ahead of anything else. */
    while (n < len && x->hs_out_off < x->hs_out_len)
        buf[n++] = x->hs_out[x->hs_out_off++];

    if (x->state != ARQ_XS_SECURE)
        return n;

#if defined(ARQ_HAVE_CRYPTO)
    while (n < len)
    {
        uint8_t pt[ARQ_CRYPTO_REC_MAX];
        size_t cap, got, app, hdr;
        int ct;

        if (x->sealed_off < x->sealed_len)
        {
            size_t take = x->sealed_len - x->sealed_off;

            if (take > len - n)
                take = len - n;
            memcpy(buf + n, x->sealed + x->sealed_off, take);
            x->sealed_off += take;
            n += take;
            continue;
        }

        /* Seal as late as possible and as much as is queued: this is the
         * moment ARQ is about to transmit, so whatever the client has written
         * so far goes into one record -- one that fits the rest of buf, so a
         * record never waits for the next block to be released. */
        if (pull == NULL || len - n <= ARQ_CRYPTO_REC_OVERHEAD)
            break;
        cap = len - n - ARQ_CRYPTO_REC_OVERHEAD;
        if (cap > ARQ_CRYPTO_REC_MAX)
            cap = ARQ_CRYPTO_REC_MAX;
        if (x->comp)
        {
            /* What a compressed record left of the block is a few bytes: not
             * worth a record of their own. */
            if (n > 0 && cap < COMP_RECORD_MIN)
                break;
            got = fill_compressed(x, pt, cap, pull, ctx, &app);
            if (got == (size_t) -1)
            {
                HLOGE(LOG_COMP, "the compression encoder overran a record");
                xs_fail(x, NULL);
                break;
            }
        }
        else
            got = app = pull(pt, cap, ctx);
        if (got == 0)
            break;
        x->tx_app += app;

        hdr = arq_crypto_varint_put(got, x->sealed);
        ct = noise_cipher_encrypt(&x->tx, x->sealed, hdr, pt, got, x->sealed + hdr);
        wipe(pt, got);
        if (ct < 0)
        {
            /* Only reachable at counter exhaustion.  Fail closed. */
            xs_fail(x, NULL);
            break;
        }
        x->sealed_len = hdr + (size_t) ct;
        x->sealed_off = 0;
    }
#else
    (void) ctx;
#endif

    return n;
}

#if defined(ARQ_HAVE_CRYPTO)
/* The client's bytes of a record's plaintext, or (size_t)-1. */
static size_t open_compressed(arq_xs_t *x, const uint8_t *pt, size_t n,
                              uint8_t *out, size_t out_cap)
{
    if (n < 2 || pt[0] > 1 || (pt[0] == 0 && n - 1 > out_cap))
        return (size_t) -1;
    if (pt[0] == 1)
        return car_comp_decode(x->comp_rx, pt + 1, n - 1, out, out_cap);
    memcpy(out, pt + 1, n - 1);
    car_comp_absorb(x->comp_rx, out, n - 1);
    return n - 1;
}
#endif

size_t arq_xs_rx_feed(arq_xs_t *x, const uint8_t *in, size_t in_len, size_t *used,
                      uint8_t *out, size_t out_cap, arq_xs_event_t *ev)
{
    const uint8_t *start = in;
    arq_xs_event_t local_ev = ARQ_XS_EV_NONE;

    if (ev == NULL)
        ev = &local_ev;
    *ev = ARQ_XS_EV_NONE;
    *used = in_len;

    if (x == NULL || in == NULL || out == NULL)
        return 0;

    if (x->state == ARQ_XS_CLEAR)
    {
        size_t take = in_len < out_cap ? in_len : out_cap;

        memcpy(out, in, take);
        *used = take;
        return take;
    }

#if defined(ARQ_HAVE_CRYPTO)
    if (x->state == ARQ_XS_HANDSHAKE)
    {
        size_t take = ARQ_CRYPTO_HS_MSG_LEN - x->hs_in_len;
        uint8_t no_payload[1];

        if (take > in_len)
            take = in_len;
        memcpy(x->hs_in + x->hs_in_len, in, take);
        x->hs_in_len += take;
        in += take;
        in_len -= take;

        if (x->hs_in_len < ARQ_CRYPTO_HS_MSG_LEN)
            return 0;

        /* A zero-capacity payload buffer is the "payloads stay empty" rule
         * enforced: a peer message carrying one fails to read. */
        if (noise_kk_read(&x->hs, x->hs_in, ARQ_CRYPTO_HS_MSG_LEN,
                          no_payload, 0) != 0)
        {
            HLOGW(LOG_COMP, "handshake failed: wrong key, tampered or replayed");
            xs_fail(x, ev);
            return 0;
        }

        if (!x->initiator)
        {
            int n = noise_kk_write(&x->hs, NULL, 0, x->hs_out, sizeof(x->hs_out));

            if (n != ARQ_CRYPTO_HS_MSG_LEN)
            {
                xs_fail(x, ev);
                return 0;
            }
            x->hs_out_len = (size_t) n;
            x->hs_out_off = 0;

            /* The initiator cannot send records before it has our reply, so
             * anything after its handshake message is a protocol violation. */
            if (in_len > 0)
            {
                HLOGW(LOG_COMP, "data after the handshake message, before the reply");
                xs_fail(x, ev);
                return 0;
            }
        }

        if (noise_kk_split(&x->hs, &x->tx, &x->rx) != 0)
        {
            xs_fail(x, ev);
            return 0;
        }
        noise_kk_wipe(&x->hs);
        x->state = ARQ_XS_SECURE;
        *ev = ARQ_XS_EV_SECURE;
    }

    while (x->state == ARQ_XS_SECURE && in_len > 0)
    {
        size_t v = 0;
        int hdr;

        if (x->rneed == 0)
        {
            /* Collect the varint header a byte at a time. */
            x->rbuf[x->rlen++] = *in++;
            in_len--;

            hdr = arq_crypto_varint_get(x->rbuf, x->rlen, &v);
            if (hdr == 0)
                continue;
            /* Refuse an impossible length before buffering a single body
             * byte for it: it can only be damage or an attack. */
            if (hdr < 0 || v == 0 || v > ARQ_CRYPTO_REC_MAX)
            {
                HLOGW(LOG_COMP, "invalid record length; ending the session");
                xs_fail(x, ev);
                return 0;
            }
            x->rneed = (size_t) hdr + v + ARQ_CRYPTO_TAGLEN;
            continue;
        }

        {
            size_t take = x->rneed - x->rlen;

            if (take > in_len)
                take = in_len;
            memcpy(x->rbuf + x->rlen, in, take);
            x->rlen += take;
            in += take;
            in_len -= take;
        }

        if (x->rlen == x->rneed)
        {
            uint8_t body[ARQ_CRYPTO_REC_MAX];
            int pt;
            size_t n;

            hdr = arq_crypto_varint_get(x->rbuf, x->rlen, &v);
            if (hdr <= 0 || v > out_cap)
            {
                xs_fail(x, ev);
                return 0;
            }

            pt = noise_cipher_decrypt(&x->rx, x->rbuf, (size_t) hdr,
                                      x->rbuf + hdr, v + ARQ_CRYPTO_TAGLEN,
                                      x->comp ? body : out);
            if (pt < 0)
            {
                /* Fail closed.  Records opened before passed their own tags
                 * and stay delivered; this one never is. */
                HLOGW(LOG_COMP, "record failed authentication; ending the session");
                xs_fail(x, ev);
                return 0;
            }
            wipe(x->rbuf, x->rlen);
            x->rlen = 0;
            x->rneed = 0;
            *used = (size_t) (in - start);
            if (!x->comp)
                return (size_t) pt;

            n = open_compressed(x, body, (size_t) pt, out, out_cap);
            wipe(body, (size_t) pt);
            if (n == (size_t) -1)
            {
                HLOGW(LOG_COMP, "a record did not decompress; ending the session");
                xs_fail(x, ev);
                return 0;
            }
            return n;
        }
    }
#else
    (void) out_cap; (void) start;
#endif

    return 0;
}
