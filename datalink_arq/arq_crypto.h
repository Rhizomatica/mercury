/* Optional encryption of ARQ sessions
 *
 * Copyright (C) 2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Off by default: amateur rules forbid encryption in many places.  Stations
 * under a licence that allows it opt in with [crypto] mode = optional or
 * required.  Callsigns and ARQ/PHY headers always travel in the clear, for
 * legal identification; only the application byte stream is encrypted.
 *
 * WIRE FORMAT -- designed so that crypto OFF costs nothing at all:
 *
 *  Negotiation rides in two bits of the CALL and the ACCEPT (arq_protocol.h):
 *  no extra bytes, no extra turnaround.
 *
 *    CALL   session id, low bit (ARQ_CALL_CRYPTO_OFFER)
 *                     = the initiator offers Noise_KK (mode != off, holds the
 *                       callee's key, and the client has not said ENCRYPT OFF)
 *    ACCEPT byte 8, bit 4 (ARQ_ACCEPT_CRYPTO_BIT)
 *                     = the responder accepts (offered, mode != off, holds the
 *                       caller's key, and its client has not said ENCRYPT OFF)
 *
 *  The offer is decided once per CONNECT, as the session id is picked, so it
 *  is part of the id that the ACCEPT echoes: an ACCEPT answers its own id's
 *  offer (one of an earlier CONNECT of the same id answered the same offer).
 *  With crypto off both bits are 0, and a
 *  station with crypto off ignores them, so an offer to it ends in a clear
 *  session (optional) or none (required).  Both bits came with the connect
 *  minor 3: older releases do not connect to it at all.
 *
 *  With both bits set, the first bytes of each direction's ARQ stream are the
 *  Noise_KK handshake messages (48 B each; the payloads are always empty), and
 *  after that the stream is a sequence of records:
 *
 *    [len: 1-2 B varint][ciphertext: len B][Poly1305 tag: 16 B]
 *
 *  The varint header is the AEAD's associated data.  The nonce is an implicit
 *  64-bit counter per direction and never goes on air.
 *
 * WHERE THE RECORD LAYER SITS -- and why it must stay there:
 *
 *  Records are sealed and opened on the in-order application byte stream,
 *  ABOVE ARQ segmentation, at the tx_read / deliver_rx_data callbacks in
 *  arq.c.  The implicit nonce counter is only sound because every byte there
 *  is handed over exactly once and in order: ARQ retransmits and re-frames
 *  BELOW this layer (the carousel's repair pieces), and the carousel hands
 *  each block to deliver_rx_data exactly once, in order.  Move record processing down into per-frame
 *  handling, where retransmits exist, and the two sides' counters drift apart
 *  -- or worse, a nonce repeats.
 *
 * RECORD SIZE follows the carousel's blocks.  A record cannot be released to
 * the client until its tag verifies, so one that ran into the next block would
 * hold this one's data back by a block's airtime (about 60 s on any rung).
 * The carousel reads a block's worth at a time (open_block), and each read
 * seals one record that fills the rest of it: 17-18 B a block, under 1 % on
 * every rung above the floor and about 4 % on the MFSK floor's smallest
 * blocks.  Records are sealed lazily, at the moment ARQ pulls bytes to send,
 * from everything the client has queued -- so a burst of small writes costs one
 * record, not one per write.
 *
 * COMPRESSION (car_comp.h, #506), when the session negotiated it too, is the
 * record's: what is sealed is a tag byte and the client's bytes, through the
 * session's model (1) or as they came where that carries more of them (0).
 * Compressed first, since ciphertext does not shrink; so a listener learns from
 * a record's length how well its text compresses, besides how much there is.
 * The carousel's own compression is off in an encrypted session.  The prologue
 * says the session compresses, so a CALL or ACCEPT altered on the air fails the
 * handshake.
 */

#ifndef ARQ_CRYPTO_H_
#define ARQ_CRYPTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Always included, whether or not this build has a crypto backend:
 * noise_kk.h only declares types, and arq_xs_t must have ONE layout in every
 * translation unit.  A member that existed only under ARQ_HAVE_CRYPTO would
 * make arq.c and arq_crypto.c disagree about the struct's size if any file
 * were built without the define -- silent memory corruption. */
#include "noise_kk.h"

#define ARQ_CRYPTO_PROLOGUE_TAG   "hermes-mercury-arq-v1"

#define ARQ_CRYPTO_KEYLEN         32
#define ARQ_CRYPTO_TAGLEN         16
#define ARQ_CRYPTO_HS_MSG_LEN     48    /* 32 B ephemeral + 16 B tag */

#define ARQ_CRYPTO_REC_MAX        4096
#define ARQ_CRYPTO_REC_HDR_MAX    2
#define ARQ_CRYPTO_REC_OVERHEAD   (ARQ_CRYPTO_REC_HDR_MAX + ARQ_CRYPTO_TAGLEN)
/* Most client bytes one record carries: compressed, more than REC_MAX. */
#define ARQ_CRYPTO_REC_RAW_MAX    18432

#define ARQ_CRYPTO_FP_HEXLEN      16    /* first 8 bytes of SHA-256, in hex */
#define ARQ_CRYPTO_KEY_HEXLEN     (2 * ARQ_CRYPTO_KEYLEN)

/* A callsign as a peer file names it, with its NUL: at most
 * ARQ_CRYPTO_CALL_BUF - 2 characters (the lookup's limit since #410). */
#define ARQ_CRYPTO_CALL_BUF       20

typedef enum {
    ARQ_CRYPTO_OFF      = 0,
    ARQ_CRYPTO_OPTIONAL = 1,
    ARQ_CRYPTO_REQUIRED = 2,
} arq_crypto_mode_t;

/* ---- process-wide configuration -------------------------------------- */

/* True when this build carries a crypto backend (libsodium). */
bool arq_crypto_available(void);

/* Load the station key and remember where peer keys live.  With mode != off
 * this fails -- and Mercury should refuse to start -- when the build has no
 * backend or the station key cannot be read: an operator who asked for
 * encryption must not silently get cleartext.  0 on success. */
int arq_crypto_configure(arq_crypto_mode_t mode, const char *key_file,
                         const char *peers_dir);

arq_crypto_mode_t arq_crypto_mode(void);
const char *arq_crypto_mode_name(arq_crypto_mode_t mode);
int arq_crypto_mode_from_name(const char *name, arq_crypto_mode_t *out);

/* Per-client override (TNC "ENCRYPT OFF"): for clients that already encrypt
 * end to end, such as NNCP, to save the handshake and the record overhead.
 * Refused -- returns -1 -- in required mode.  Cleared when the client
 * reconnects. */
int  arq_crypto_set_client_off(bool off);
bool arq_crypto_client_off(void);

/* Look up peers/<CALLSIGN>.pub.  The callsign comes from the air, unverified,
 * so only [A-Z0-9-] is ever turned into a path.  0 when found. */
int arq_crypto_peer_key(const char *callsign, uint8_t pub_out[ARQ_CRYPTO_KEYLEN]);

/* ---- key management from the control port (TNC "CRYPTO ...", #732) ----
 *
 * Only public keys ever pass through here: the station's private key is read
 * to derive its public half and is never returned.  All of these need the
 * crypto backend and answer -1 without it.  They work whatever [crypto] mode
 * says, so a host can prepare the trust list before encryption is switched
 * on; peers_dir and key_file are the ones arq_crypto_configure() was given. */

/* This station's public key: from the loaded key, or with [crypto] off from
 * key_file read now.  0, or -1 with no readable key. */
int arq_crypto_station_pubkey(uint8_t pub_out[ARQ_CRYPTO_KEYLEN]);
/* The same in lowercase hex, as the control port sends it. */
int arq_crypto_station_pubkey_hex(char hex_out[ARQ_CRYPTO_KEY_HEXLEN + 1]);

/* Trust PUB for CALLSIGN: writes peers_dir/<CALLSIGN>.pub (callsign
 * uppercased, [A-Za-z0-9-] only).  0 when written or already there with the
 * same key; -2 when a file is already there with anything else -- another
 * key, or one that is not a valid key file -- which is never replaced (remove
 * it first); -1 on a bad callsign or key, or a write error.  An all-zero key
 * is refused.  Applies from the next session: peer keys are read per call. */
int arq_crypto_peer_add(const char *callsign, const uint8_t pub[ARQ_CRYPTO_KEYLEN]);
/* The same with the key as exactly ARQ_CRYPTO_KEY_HEXLEN hex digits, either
 * case; -1 on anything else. */
int arq_crypto_peer_add_hex(const char *callsign, const char *hex);

/* Stop trusting CALLSIGN: removes its .pub.  0, or -1 when there is none. */
int arq_crypto_peer_del(const char *callsign);

/* Each trusted station, as its file names it, with its key's fingerprint
 * (arq_crypto_fingerprint).  The callback returns nonzero to stop.  Returns
 * the number listed, or -1 when peers_dir cannot be read. */
typedef int (*arq_crypto_peer_cb)(const char *callsign, const char *fingerprint,
                                  void *ctx);
int arq_crypto_peer_list(arq_crypto_peer_cb cb, void *ctx);

/* ---- negotiation ------------------------------------------------------ */

/* Initiator: should our CALL carry the offer bit? */
bool arq_crypto_should_offer(const char *callee);

/* Initiator, before calling: false when required mode cannot be satisfied
 * (no key for the callee, or the client asked for ENCRYPT OFF). */
bool arq_crypto_may_call(const char *callee, const char **why);

typedef enum {
    ARQ_CRYPTO_ANSWER_CLEAR = 0,     /* ACCEPT without the bit */
    ARQ_CRYPTO_ANSWER_SECURE,        /* ACCEPT with the bit */
    ARQ_CRYPTO_ANSWER_REFUSE,        /* do not answer at all (required mode) */
} arq_crypto_answer_t;

/* Responder: what to do with a CALL that did or did not offer crypto. */
arq_crypto_answer_t arq_crypto_answer_call(const char *caller, bool offered);

/* ---- one session ------------------------------------------------------ */

typedef enum {
    ARQ_XS_IDLE = 0,       /* no session */
    ARQ_XS_CLEAR,          /* session without encryption: bytes pass through */
    ARQ_XS_HANDSHAKE,      /* waiting for the peer's handshake message */
    ARQ_XS_SECURE,         /* transport keys in place */
    ARQ_XS_FAILED,         /* authentication failed: drop everything */
} arq_xs_state_t;

typedef enum {
    ARQ_XS_EV_NONE = 0,
    ARQ_XS_EV_SECURE,      /* handshake completed: report CONNECTED + ENCRYPTED */
    ARQ_XS_EV_FAILED,      /* disconnect now, deliver nothing more */
} arq_xs_event_t;

/* The parameters both sides bind into the handshake. */
typedef struct {
    bool        initiator;
    const char *initiator_call;
    const char *responder_call;
    uint8_t     bw_token;
    uint8_t     session_id;
    bool        offer_bit;
    bool        accept_bit;
    bool        compress;         /* both ends took the compression offer */
} arq_xs_params_t;

typedef struct {
    arq_xs_state_t state;
    bool           initiator;
    char           fingerprint[ARQ_CRYPTO_FP_HEXLEN + 1];

    noise_kk_t     hs;
    noise_cipher_t tx;
    noise_cipher_t rx;

    /* This side's handshake message, sent ahead of any client data. */
    uint8_t        hs_out[ARQ_CRYPTO_HS_MSG_LEN];
    size_t         hs_out_len;
    size_t         hs_out_off;

    /* The peer's handshake message, as it arrives. */
    uint8_t        hs_in[ARQ_CRYPTO_HS_MSG_LEN];
    size_t         hs_in_len;

    /* The current sealed record, not yet all handed to ARQ. */
    uint8_t        sealed[ARQ_CRYPTO_REC_OVERHEAD + ARQ_CRYPTO_REC_MAX];
    size_t         sealed_len;
    size_t         sealed_off;

    /* The inbound record being reassembled. */
    uint8_t        rbuf[ARQ_CRYPTO_REC_OVERHEAD + ARQ_CRYPTO_REC_MAX];
    size_t         rlen;
    size_t         rneed;      /* total bytes of the current record, 0 = unknown */

    /* Compression: the two models, and the client's bytes read and not yet in
     * a record. */
    bool           comp;
    void          *comp_tx, *comp_rx;
    uint8_t       *held;
    size_t         held_len, held_off;

    size_t         tx_app;     /* client bytes the last tx_read carried */
} arq_xs_t;

/* A session without encryption. */
void arq_xs_begin_clear(arq_xs_t *x);

/* A session with encryption.  Uses the station key; the initiator's
 * handshake message is ready to send on return.  0 on success. */
int arq_xs_begin_secure(arq_xs_t *x, const arq_xs_params_t *p,
                        const uint8_t peer_pub[ARQ_CRYPTO_KEYLEN]);

/* Same, with explicit keys -- for tests. */
int arq_xs_begin_secure_with_keys(arq_xs_t *x, const arq_xs_params_t *p,
                                  const uint8_t self_priv[ARQ_CRYPTO_KEYLEN],
                                  const uint8_t peer_pub[ARQ_CRYPTO_KEYLEN]);

/* Drop the session: wipes keys, and any partial inbound record goes with it
 * -- its plaintext prefix is never delivered. */
void arq_xs_end(arq_xs_t *x);

/* Callback the session uses to take plaintext from the client queue when it
 * seals a record.  Returns the bytes copied, 0 when the queue is empty. */
typedef size_t (*arq_xs_pull_fn)(uint8_t *dst, size_t max, void *ctx);

/* Bytes this session could hand ARQ right now, given how much plaintext is
 * waiting in the client queue.  Never counts client bytes before the session
 * is SECURE: nothing leaves in the clear during the handshake. */
size_t arq_xs_tx_pending(const arq_xs_t *x, size_t plaintext_waiting);

/* What BUFFER counts: arq_xs_tx_pending, and also the client's bytes before
 * the session is SECURE.  They are queued for it (docs/TNC.md: "BUFFER counts
 * them"); a host that checks for an empty queue read 0 with them there.  Not
 * for the FSM, which must not try to send them yet.  A failed session's are
 * dropped: 0. */
size_t arq_xs_buffer_pending(const arq_xs_t *x, size_t plaintext_waiting);

/* Fill up to `len` stream bytes for ARQ: a record sealed now fits in them
 * (see RECORD SIZE).  Returns the bytes written. */
size_t arq_xs_tx_read(arq_xs_t *x, uint8_t *buf, size_t len,
                      arq_xs_pull_fn pull, void *ctx);

/* Drop the client's bytes read from its queue and not yet in a record
 * (CLEANTXBUFFER).  Returns how many. */
size_t arq_xs_drop_held(arq_xs_t *x);

/* Consume stream bytes from ARQ, up to the end of one record: *used says how
 * many, and the caller comes back with the rest.  Plaintext goes to `out`,
 * which must hold ARQ_CRYPTO_REC_RAW_MAX bytes.  Returns the plaintext length
 * and sets *ev when the handshake completes or authentication fails (the rest
 * of the input is then nothing to come back with). */
size_t arq_xs_rx_feed(arq_xs_t *x, const uint8_t *in, size_t in_len, size_t *used,
                      uint8_t *out, size_t out_cap, arq_xs_event_t *ev);

/* ---- helpers, exposed for tests ---------------------------------------- */

size_t arq_crypto_varint_put(size_t v, uint8_t out[ARQ_CRYPTO_REC_HDR_MAX]);
/* Returns the header length, 0 if more bytes are needed, -1 if invalid. */
int    arq_crypto_varint_get(const uint8_t *in, size_t in_len, size_t *v_out);
size_t arq_crypto_prologue(const arq_xs_params_t *p, uint8_t *out, size_t cap);
void   arq_crypto_fingerprint(const uint8_t pub[ARQ_CRYPTO_KEYLEN],
                              char out[ARQ_CRYPTO_FP_HEXLEN + 1]);

#endif /* ARQ_CRYPTO_H_ */
