/* HERMES Modem — ARQ FSM: state/event types and session structure
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ARQ_FSM_H_
#define ARQ_FSM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arq.h"  /* CALLSIGN_MAX_SIZE, arq_action_t/type, arq_info */
#include "arq_timing.h"  /* arq_timing_ctx_t */
#include "arq_protocol.h"
#include "carousel.h"      /* car_t: the carousel data plane */

/* How long after our last ACCEPT left the air the host stays held on PENDING,
 * even once the ACCEPT retries have run out (the fallback, arq_fsm.c).
 *
 * The caller may have decoded that ACCEPT without our decoding any of its
 * replies: it is connected and polling, and its next poll completes the
 * session from LISTENING.  A CANCELPENDING at the start of that wait lets a
 * scanning host (BPQ32) hop away, and the connect that follows lands on a
 * channel the host has left.  On air (VE4KLM <- K7EK, 30 m, 2026-11-23) the
 * caller's frame came 70 s and 51 s after our last ACCEPT, 31 s and 12 s
 * after the CANCELPENDING.  A caller that heard us polls at once and then
 * every 24-37 s at the floor: 90 s covers three of its polls.  It applies
 * only when the ACCEPT retries ran out sooner than that -- with the default
 * 4 slots, about 43 s after the last ACCEPT; a host's RETRIES 20 answers
 * past it already, and is unchanged. */
#define ARQ_ACCEPT_FALLBACK_HOLD_MS 90000

/* arq_update_link_metrics accepts only -100 < SNR < +100 dB. */
#define ARQ_SNR_X10_UNKNOWN 1000

/* ======================================================================
 * Level 1 — Connection FSM states
 * ====================================================================== */

typedef enum
{
    ARQ_CONN_DISCONNECTED  = 0, /* no session; idle                              */
    ARQ_CONN_LISTENING     = 1, /* waiting for incoming CALL frame               */
    ARQ_CONN_CALLING       = 2, /* outgoing CALL sent; awaiting ACCEPT           */
    ARQ_CONN_ACCEPTING     = 3, /* ACCEPT sent; awaiting the caller's first frame */
    ARQ_CONN_CONNECTED     = 4, /* the carousel runs the session                 */
    ARQ_CONN_DISCONNECTING = 5, /* DISCONNECT frame being exchanged              */
    ARQ_CONN__COUNT
} arq_conn_state_t;

/* The step a teardown has reached.  Each value belongs to one connection
 * state, and every state change resets it (sess_enter): nothing of one
 * teardown is left for the next session to trip on. */
typedef enum
{
    ARQ_TD_NONE = 0,
    ARQ_TD_LISTEN_OFF,   /* ACCEPTING: a LISTEN OFF inside the grace period,
                          * honoured when it expires or once connected     */
    ARQ_TD_HOLDING,      /* LISTENING, the ACCEPT fallback: the host is still
                          * held on PENDING, its CANCELPENDING owed when the
                          * hold ends without a connect
                          * (ARQ_ACCEPT_FALLBACK_HOLD_MS)                   */
    ARQ_TD_DRAINING,     /* CONNECTED: the application's DISCONNECT waits
                          * for delivery, until teardown_deadline_ms       */
    ARQ_TD_QUEUED,       /* DISCONNECTING: still waiting for the modem    */
    ARQ_TD_SENT,         /* DISCONNECTING: started, out once !tx_active   */
    ARQ_TD_REPLYING,     /* DISCONNECTED: the reply to the peer's
                          * DISCONNECT is due when the reply guard expires */
    ARQ_TD_NOTIFYING,    /* DISCONNECTED: the reply is out; the host hears
                          * DISCONNECTED when it has finished (TX_COMPLETE),
                          * so data_rx_buffer_arq drains to it first       */
    ARQ_TD_LOST,         /* DISCONNECTING: the lost-peer watchdog fired, or
                          * the host hung up a callee whose caller is quiet;
                          * its one DISCONNECT, on the control mode, is due */
    ARQ_TD_LOST_QUEUED,  /* the same two phases for the watchdog          */
    ARQ_TD_LOST_SENT,
    ARQ_TD_TELL_TWICE,   /* DISCONNECTING: a caller ending over encryption; its
                          * one DISCONNECT, in two copies, is due           */
    ARQ_TD_LINGER,       /* LISTENING, a callee whose DISCONNECT went
                          * unanswered (end_unanswered): the session's seed
                          * is kept ARQ_LINGER_MS from state_enter_ms, and
                          * a poll of the caller's is answered with the
                          * DISCONNECT again in its response slot, at most
                          * tx_retries_left more times                     */
} arq_teardown_t;

/* ======================================================================
 * Events
 * ====================================================================== */

typedef enum
{
    /* Application events (from TCP interface via channel bus) */
    ARQ_EV_APP_LISTEN = 0,          /* LISTEN ON received            */
    ARQ_EV_APP_STOP_LISTEN,         /* LISTEN OFF received           */
    ARQ_EV_APP_CONNECT,             /* CONNECT <dst> received        */
    ARQ_EV_APP_DISCONNECT,          /* DISCONNECT received           */
    ARQ_EV_APP_DATA_READY,          /* TX data available in buffer   */

    /* Radio RX events (from modem worker) */
    ARQ_EV_RX_CALL,                 /* CALL frame decoded            */
    ARQ_EV_RX_ACCEPT,               /* ACCEPT frame decoded          */
    ARQ_EV_RX_DISCONNECT,           /* DISCONNECT frame decoded      */

    /* Timer events */
    ARQ_EV_TIMER_RETRY,             /* CALL/ACCEPT retry, teardown waits */
    ARQ_EV_TIMER_ACK,               /* a reply guard, a DISCONNECT's wait */

    /* Modem events */
    ARQ_EV_TX_STARTED,              /* PTT ON (frame on air)         */
    ARQ_EV_TX_COMPLETE,             /* PTT OFF (TX finished)         */

    /* Carousel data plane */
    ARQ_EV_RX_CAROUSEL,             /* a frame with the session's CRC seed */
    ARQ_EV_TIMER_CAROUSEL,          /* the carousel's next deadline  */
    ARQ_EV_RX_PATTERN,              /* a pattern heard (pattern_break) */
    ARQ_EV_RX_RIVAL,                /* a CALL/ACCEPT between other stations
                                     * (rival_accept, car_called_crc,
                                     * rival_caller_crc, remote_call) */

    /* An ACCEPT for us from a protocol minor we do not connect to */
    ARQ_EV_RX_ACCEPT_OLD,

    ARQ_EV__COUNT
} arq_event_id_t;

/**
 * @brief ARQ event with all possible payload fields.
 *
 * Callers fill only the fields relevant to their event type.
 * Unset numeric fields are 0; unset bool fields are false.
 */
typedef struct
{
    arq_event_id_t id;
    uint64_t connect_id;              /* APP_CONNECT: TCP ordering only, never on air */

    /* RX events: session id and carrier. The payload is the frame for
     * RX_CAROUSEL, just an optional receipt for RX_DISCONNECT. */
    uint8_t  session_id;
    uint16_t rx_frame_seed;           /* RX_CAROUSEL: seed matched at decode */
    int      mode;
    uint8_t  payload[1280];           /* >= largest user payload: DATAC17
                                       * carries 1184 - 8 = 1176 bytes      */
    size_t   payload_len;

    /* RX_CAROUSEL: the control decoder (DATAC16) produced it; otherwise the
     * payload decoder, in `mode`.  RX_ACCEPT: the rung the callee starts our
     * rounds on (0..6), whether it hears us below the control mode, the SNR
     * it read our CALL at (0: unknown), its session nonce, and the CRC16 of
     * the callsign we called, which the FSM checks. */
    bool     from_control;
    int      bw_hz;               /* RX_CALL / RX_ACCEPT: the bandwidth it advertises */
    int      car_level;
    bool     car_ctl_deaf;
    float    car_call_snr;
    uint16_t car_nonce;
    uint16_t car_called_crc;

    /* RX_CALL / RX_ACCEPT: the peer can only transmit MFSK (its CALL/ACCEPT
     * carried the TX-MFSK-only capability bit). */
    bool     tx_mfsk;

    /* Local receive SNR at the time the frame was decoded (dB, 0 = unknown):
     * a CALL's sets the start rung the ACCEPT names. */
    float    rx_snr;
    /* Nonzero for a seeded round from a CALL listener. The session
     * it matched may have ended while this event was queued. */
    uint16_t rx_listener_seed;
    /* RX_CAROUSEL: how long ago the frame ended when it was decoded. */
    uint32_t rx_age_ms;
    /* RX_CAROUSEL: how far its SNR moved within it (dB), 0 when unknown
     * (modem_backend_t.rx_fade_db). */
    float    rx_fade_db;

    /* RX_RIVAL: an ACCEPT from car_called_crc to rival_caller_crc, or a CALL
     * to car_called_crc from rival_caller_crc (0: unknown), remote_call its
     * callsign ("" unknown).  arq_protocol_rival_heard. */
    bool     rival_accept;
    uint16_t rival_caller_crc;

    /* RX_PATTERN: the BREAK kind, else the session ACK. */
    bool     pattern_break;

    /* APP_DISCONNECT from the host's ABORT: drop what is still in flight and
     * go at once, rather than drain it first as DISCONNECT does (#218). */
    bool     abort;
    /* With abort, from Mercury itself (arq.c, crypto_abort): the caller's one
     * DISCONNECT goes in two copies (unretried_disconnect_copies). */
    bool     tell_twice;

    /* Call setup */
    char     remote_call[CALLSIGN_MAX_SIZE];
    /* For an incoming CALL: which of OUR callsigns (primary or a secondary)
     * the frame's DST CRC16 matched — i.e. the SSID the caller dialed.  Empty
     * when not applicable; the callee reports this as the connection's local
     * address so a station listening on multiple SSIDs shows the dialed one. */
    char     local_call[CALLSIGN_MAX_SIZE];

    /* RX_CALL / RX_ACCEPT: the frame's encryption bit (arq_crypto.h) and
     * its compression bit (car_comp.h, #506). */
    bool     crypto;
    bool     compress;
} arq_event_t;

/* The modem and simulator both pass an already decoded DISCONNECT. */
void arq_disconnect_event(arq_event_t *ev, const arq_frame_hdr_t *hdr,
                          const uint8_t *frame, size_t bytes);

/* The steps of a connect's encryption and compression negotiations
 * (crypto_negotiate, compression_negotiate). */
typedef enum {
    ARQ_NEG_CALL_OUT,     /* a CONNECT picks its session id (offer bits
                             clear): offer?  The offer is its bit.         */
    ARQ_NEG_CALL_IN,      /* we take a CALL: what it offered               */
    ARQ_NEG_ACCEPT_OUT,   /* our ACCEPT is built: take the offer?          */
    ARQ_NEG_ACCEPT_IN,    /* the ACCEPT of our CALL: what it took          */
    ARQ_NEG_CALL_TX,      /* a CALL is built: did its CONNECT offer?
                             (compression only, #506)                     */
    ARQ_NEG_SESSION_UP,   /* the carousel is up: does the session compress?
                             (compression only, #506)                     */
} arq_neg_step_t;

/* ======================================================================
 * Session structure — replaces arq_ctx_t
 *
 * All state is in this struct; no hidden global flags.
 * Monotonic timestamps are uint64_t milliseconds from hermes_log startup.
 * ====================================================================== */

typedef struct
{
    /* --- State machine fields --- */
    arq_conn_state_t  conn_state;      /* connection state                     */

    /* --- Identifiers --- */
    uint8_t  session_id;               /* random byte chosen by caller         */
    int      call_sends_done;          /* CALLs sent this attempt (escalation) */
    int      call_carrier;             /* the carrier the last CALL went out on */
    int      call_rx_mode;             /* the connect's ACCEPT carrier: the one we key it
                                        * on (accept_carrier), or calling, the one it came on */
    char     remote_call[CALLSIGN_MAX_SIZE];
    char     local_call[CALLSIGN_MAX_SIZE];  /* our dialed callsign/SSID for an
                                              * accepted incoming CALL (empty =>
                                              * fall back to the primary)        */

    /* --- Mode / speed --- */
    int      payload_mode;             /* MY data TX mode (ISS); per-direction,
                                        * independent of peer's TX mode        */
    int      control_mode;             /* always FREEDV_MODE_DATAC16           */
    int      initial_payload_mode;     /* startup payload mode (= broadcast RX
                                        * mode); restored on disconnect so the
                                        * payload decoder matches broadcast    */
    int      peer_tx_mode;             /* my payload RX decoder's mode: the
                                        * carousel binds it to the peer's
                                        * rung, idle restores the listen mode */

    /* --- Retry/timeout bookkeeping --- */
    int      tx_retries_left;          /* retries remaining for current frame.
                                        * In ACCEPTING this counts TIMER_RETRY
                                        * slots, not transmissions: a slot may be
                                        * spent silently when the RX window closes
                                        * without a CALL (see fsm_accepting).    */
    uint64_t state_enter_ms;          /* when current conn_state was entered   */

    /* When a decoder was last holding sync on an incoming burst, i.e. when the
     * peer was last observed transmitting.  Written by the modem RX thread via
     * arq_update_link_metrics() under g_sess_lock, read by the FSM; used to
     * avoid keying into the peer's frame. */
    uint64_t last_rx_sync_ms;
    /* A decoder caught a frame's preamble: the frame is on the air until
     * this, whatever its sync does meanwhile (arq_note_rx_preamble). */
    uint64_t rx_frame_busy_until_ms;
    uint64_t nav_busy_until_ms;     /* a NAV header heard: the peer's keydown runs until then */
    uint8_t  defer_count;              /* consecutive busy-channel deferrals
                                        * of our DISCONNECT, or our CALL    */
    bool     tx_active;                /* we are keyed (TX_STARTED seen, no
                                        * TX_COMPLETE yet)                   */
    uint64_t last_tx_end_ms;           /* when our last transmission ended  */
    uint64_t disc_req_ms;              /* when the application asked to hang up
                                        * (diagnostics only, #442)            */
    bool     host_released;            /* the application ended this session
                                        * (DISCONNECT/ABORT): nothing more is
                                        * delivered to it until a new one.
                                        * Only APP_DISCONNECT (DISCONNECT,
                                        * ABORT, control client gone) sets
                                        * it: it is the one teardown that stays
                                        * CONNECTED (draining the backlog)
                                        * after the host hangs up.
                                        * Peer DISCONNECT, timeouts and LISTEN
                                        * OFF leave CONNECTED at once, so
                                        * nothing is delivered after them. */
    int      local_snr_x10;           /* local SNR EMA * 10, or ARQ_SNR_X10_UNKNOWN */

    /* --- Data bookkeeping --- */
    int      tx_inflight_bytes;        /* bytes the carousel holds unconfirmed */
    int      pending_burst_frames;     /* frames accumulated for current PTT burst;
                                        * written by cb_send_tx_frame under g_sess_lock
                                        * (replaces the former function-static so that
                                        * the cmd-bridge SEND_CQ path and the FSM event
                                        * loop do not race on a shared static) */

    /* --- Connection lifecycle --- */
    bool     listen_enabled;           /* app listen intent (LISTEN ON/OFF):
                                        * selects the post-call idle status,
                                        * LISTENING vs DISCONNECTED, so an ARQ
                                        * call always returns to where it was   */

    /* --- Connect handshake --- */
    bool     accept_fallback;          /* LISTENING was entered because our ACCEPT
                                        * retries ran out: the caller may still
                                        * have heard it, so its first carousel
                                        * frame may complete this session.  Only
                                        * then. */
    bool     accept_tx_pending;        /* the pending TIMER_RETRY is an ACCEPT
                                        * answering a CALL we actually heard,
                                        * not the RX-window timer.  Only the
                                        * former may key the transmitter -- see
                                        * fsm_accepting's TIMER_RETRY.        */

    /* --- Teardown --- */
    arq_teardown_t teardown;           /* the step reached (arq_teardown_t)   */
    uint64_t teardown_deadline_ms;     /* HOLDING: fallback expiry after the
                                        * host is released. Otherwise a held
                                        * DISCONNECT tears down regardless
                                        * (CONNECTED), the callee ending stops
                                        * waiting for an answer (DISCONNECTING) */
    uint64_t abort_key_by_ms;          /* the callee's ABORT: the key-by time
                                        * abort_key_by set, which its
                                        * DISCONNECT's copies were timed to.
                                        * The holds move teardown_deadline_ms
                                        * on, not this.  0: no ABORT's      */
    char     pending_connect_call[CALLSIGN_MAX_SIZE];
                                       /* a CONNECT that came during the
                                        * teardown, placed once it completes;
                                        * empty = none                       */

    uint64_t last_rx_ms;              /* last frame decoded from the peer      */

    /* --- Carousel data plane (carousel.h) --- *
     * car_active while CONNECTED (and through a callee's ending); deadline_ms
     * then mirrors the carousel's next deadline (ARQ_EV_TIMER_CAROUSEL).  crc_seed rides every carousel frame's CRC16. */
    car_t   *car;                     /* allocated by arq_fsm_init             */
    bool     car_active;
    bool     car_session;           /* this session ran the carousel (until idle) */
    uint8_t  disc_receipt[CAR_RECEIPT_BYTES]; /* frozen when the host hangs up */
    uint16_t crc_seed;
    uint16_t car_nonce;             /* the callee's, in the ACCEPT: part of crc_seed */
    int      car_rx_level;            /* start rung for the peer's direction:
                                       * the SNR measured here                 */
    int      car_tx_level;            /* ...for ours, from the peer (-1: none) */
    uint8_t  car_ctl_deaf;            /* connect: I heard the peer below the control
                                       * mode (CAR_DEAF_*: MFSK_TX, it transmits only MFSK) */
    bool     car_peer_ctl_deaf;       /* connect: ...and it, me (the CALL came on MFSK) */
    float    car_call_snr;            /* connect: the SNR the callee read the CALL at
                                       * (local or from the ACCEPT; NAN unknown) */
    float    car_my_snr;              /* connect: the SNR I read the peer's connect
                                       * frame at (the CALL, the ACCEPT), NAN unknown */
    bool     ctl_floor_at_stop;       /* the carousel's peer_ctl_deaf when it stopped,
                                       * for the DISCONNECT exchange after it */
    int      floor_mode;              /* the session's MFSK floor (arq_floor_mode
                                       * of its bandwidth), from its seed on */
    uint64_t car_last_rx_ms;          /* last carousel frame from the peer     */

    /* --- Timer mechanism --- */
    uint64_t       deadline_ms;       /* absolute monotonic deadline           */
    arq_event_id_t deadline_event;   /* event to fire when deadline fires     */
} arq_session_t;

/* Our DISCONNECT has been queued, the watchdog's or any other. */
static inline bool arq_td_sent(const arq_session_t *sess)
{
    return sess->teardown == ARQ_TD_QUEUED || sess->teardown == ARQ_TD_LOST_QUEUED ||
           sess->teardown == ARQ_TD_SENT || sess->teardown == ARQ_TD_LOST_SENT;
}
/* The modem has finished it, not just taken the request. */
static inline bool arq_td_out(const arq_session_t *sess)
{
    return !sess->tx_active &&
           (sess->teardown == ARQ_TD_SENT || sess->teardown == ARQ_TD_LOST_SENT);
}
/* The lost-peer watchdog ended the session: one DISCONNECT, to a peer that
 * may still hear us (car_end_lost). */
static inline bool arq_td_lost(const arq_session_t *sess)
{
    return sess->teardown == ARQ_TD_LOST || sess->teardown == ARQ_TD_LOST_QUEUED ||
           sess->teardown == ARQ_TD_LOST_SENT;
}

/* ======================================================================
 * FSM action callbacks
 *
 * Registered once at startup via arq_fsm_set_callbacks().
 * All callbacks are called from the ARQ event-loop thread.
 * ====================================================================== */

typedef struct
{
    /** Enqueue a complete TX frame to the modem action queue. */
    /* burst_remaining: DATA frames still to follow in the same PTT burst
     * (0 = last/only frame — the bridge enqueues the modem action then).
     * Control frames always pass 0. */
    void (*send_tx_frame)(int packet_type, int mode,
                          size_t frame_size, const uint8_t *frame,
                          int burst_remaining);

    /** Notify TCP interface that a connection is established.
     *  @param remote_call  the peer's callsign
     *  @param local_call   callee: our dialed callsign/SSID (empty => primary)
     *  @param we_called    true when we placed the call (an ACCEPT was heard),
     *                      false when we answered one.  The receiver must take
     *                      the side from here, not from its own state: an
     *                      incoming CALL can reset that state after the host
     *                      queued a CONNECT. */
    void (*notify_connected)(const char *remote_call, const char *local_call,
                             bool we_called);

    /** Notify TCP interface of an incoming call that is pending acceptance.
     *  @param remote_call  the peer (caller) callsign
     *  @param local_call   our dialed callsign/SSID (empty => use primary) */
    void (*notify_pending)(const char *remote_call, const char *local_call);

    /** Send PENDING again for the call already pending: a repeat of the CALL
     *  we are answering renews a scanning host's hold (BPQ32: six scan
     *  intervals per PENDING).  Only the notice: unlike notify_pending, it
     *  must not reset the connection's addresses, since a host CONNECT may
     *  have written them while the repeat sat in the queue.
     *  @param remote_call  the peer (caller) callsign */
    void (*notify_pending_again)(const char *remote_call);

    /** Notify TCP interface that a pending incoming call did not complete. */
    void (*notify_cancelpending)(void);

    /** Notify TCP interface of disconnection.
     *  @param to_no_client  true = client disconnected too; clear arq_conn. */
    void (*notify_disconnected)(bool to_no_client);

    /** Deliver received data bytes to the TCP data stream. */
    void (*deliver_rx_data)(const uint8_t *data, size_t len);

    /** Return bytes available in the TX buffer. */
    int  (*tx_backlog)(void);

    /** Read up to len bytes from the TX buffer; returns bytes actually read. */
    int  (*tx_read)(uint8_t *buf, size_t len);

    /** Optional: of what the last tx_read returned, the application's bytes
     *  (an encrypted record is longer, a compressed one shorter). */
    int  (*tx_read_app)(void);

    /** Send BUFFER status (bytes remaining) to TCP interface. */
    void (*send_buffer_status)(int backlog_bytes);

    /** Is there energy on the channel right now?  Optional (NULL when the
     *  station has no busy detector, which is the default) -- used to avoid
     *  keying over a transmission we cannot decode, which decoder sync alone
     *  cannot see.  See peer_is_transmitting() in arq_fsm.c. */
    bool (*channel_busy)(void);

    /** Carousel: key the radio for a keydown of separate bursts (copied by
     *  the callee), and set the CRC seed the modem's decoders accept (0: plain
     *  frames only, outside a carousel session). */
    void (*send_keydown)(const arq_keydown_t *kd);
    /** Key a pattern (arq_pattern_kind_t) on the air.  Optional. */
    void (*send_pattern)(int pattern_kind);
    uint32_t (*burst_ms)(int mode);   /* one transmitted burst, without margins */
    void (*set_crc_seed)(uint16_t seed);
    /** The session's MFSK floor (arq_floor_mode), set with its seed: the
     *  geometry patterns are keyed and detected at.  Optional. */
    void (*set_floor_mode)(int mode);
    /** The connect's encryption bit (arq_crypto.h), at each step of it: the
     *  offer as a CONNECT picks its session id, the answer as an ACCEPT is
     *  built, and what the peer's said
     *  (peer_bit) as we take its CALL or hear its ACCEPT.  The bits are kept
     *  there, by session id, not in the session.  Optional: NULL never
     *  encrypts. */
    bool (*crypto_negotiate)(arq_neg_step_t step, const char *remote_call,
                             uint8_t session_id, bool peer_bit);
    /** The compression negotiation (#506), the same steps: the offer as a
     *  CONNECT picks its id (CALL_OUT, before the id's other offer bits are
     *  set), the id once it is final (CALL_ID), what a taken CALL offered
     *  (CALL_IN), the answer on our ACCEPT (ACCEPT_OUT), what the ACCEPT of
     *  our CALL took (ACCEPT_IN), and whether the car compresses
     *  (SESSION_UP).  Optional: NULL never offers. */
    bool (*compression_negotiate)(arq_neg_step_t step, const char *remote_call,
                                  uint8_t session_id, bool peer_bit);
    /** Stop what the modem is keying: a session that ends with no peer left
     *  to hear it does not play its keydown out.  Optional. */
    void (*cut_tx)(const char *why);

    /** Plain session with no receive drops. Absent disables receipts. */
    bool (*allow_disc_receipt)(void);
} arq_fsm_callbacks_t;

/**
 * @brief Register FSM action callbacks (call once before first dispatch).
 */
void arq_fsm_set_callbacks(const arq_fsm_callbacks_t *cbs);

/**
 * @brief Register timing context for recording (call once at init).
 * @param timing Pointer to the arq_timing_ctx_t to record into.
 */
void arq_fsm_set_timing(arq_timing_ctx_t *timing);

/* ======================================================================
 * FSM public API (implemented in arq_fsm.c)
 * ====================================================================== */

/**
 * @brief Initialise a session structure to DISCONNECTED state.
 * @param sess Session to initialise.
 */
void arq_fsm_init(arq_session_t *sess);

/* Free what arq_fsm_init allocated. */
void arq_fsm_release(arq_session_t *sess);

/**
 * @brief Dispatch an event through both FSM levels.
 *
 * Runs transition logic, calls action callbacks, and updates deadlines.
 * Must be called from the single ARQ event-loop thread (no locking inside).
 *
 * @param sess  Active session.
 * @param event Event to process.
 */
void arq_fsm_dispatch(arq_session_t *sess, const arq_event_t *event);

/* How a spell of listening for calls (LISTENING or ACCEPTING) ended, if the
 * event ended one.  Zero when it did not, so the result reads as a bool. */
typedef enum {
    ARQ_LISTEN_GOES_ON = 0,   /* still listening, or was not                 */
    ARQ_LISTEN_ENDS_IN_SESSION,  /* a session takes over: CALLING, CONNECTED */
    ARQ_LISTEN_ENDS_RELEASED, /* to DISCONNECTED: the host has the radio,
                               * and a scanning host retunes it now         */
} arq_listen_end_t;

/**
 * @brief arq_fsm_dispatch(), and whether that one event ended a spell of
 * listening for calls (LISTENING or ACCEPTING, to any other state), and how.
 *
 * The MFSK call listeners must drop what they hold when such a spell ends --
 * above all at a scanning host's LISTEN OFF, whose LISTEN ON follows within a
 * millisecond, often in the same batch of events, and usually on another
 * channel.  Checked per event, so a spell that ends and restarts at once is
 * still seen (arq.c counts them for the modem).
 *
 * ARQ_LISTEN_ENDS_RELEASED is the hop itself: no session goes on, so the
 * control and payload decoders can drop what they hold as well.  In a session
 * they cannot: the control decoder is carrying it.
 */
arq_listen_end_t arq_fsm_dispatch_ends_listening(arq_session_t *sess, const arq_event_t *event);

/**
 * @brief Return milliseconds until the next deadline, or INT_MAX if idle.
 *
 * Used by the event loop's blocking wait to set a poll timeout.
 *
 * @param sess Active session.
 * @param now  Current monotonic time in milliseconds.
 * @return Milliseconds to wait (0 = fire immediately, INT_MAX = no deadline).
 */
int arq_fsm_timeout_ms(const arq_session_t *sess, uint64_t now);

/** The carrier the next CALL goes out on: the control mode for the first
 *  ARQ_CALL_FAST_SLOTS, then MFSK and the control mode alternately -- or,
 *  wider than 500 Hz with arq:call_mfsk500 on (the default), the floor and
 *  then the 500 Hz MFSK twice.  With arq:short_connect one control-mode
 *  CALL, then the short connect frames first in each turn.  With
 *  arq:call_scanning, the control mode but for every
 *  ARQ_CALL_SCAN_FLOOR_EVERY-th, on the floor. */
int arq_call_carrier(const arq_session_t *sess);
/** Whether a pattern can arrive now (the modem's detector runs only then). */
bool arq_fsm_expect_pattern(const arq_session_t *sess, uint64_t now);
/* While waiting for the first round, this MFSK CALL listener can also
 * hear the caller's seeded fallback. -1 when no extra listener is needed. */
int arq_fsm_accept_floor(const arq_session_t *sess);
/* The session ending now (DISCONNECTING) ends into a linger (ARQ_TD_LINGER):
 * for arq.c, whose ABORT hold then carries on as the linger's. */
bool arq_fsm_lingers_next(const arq_session_t *sess);
/** Why the channel is busy now (a CAR_KEYED_* sign), 0 when clear: the
 *  listen-before-talk test the FSM keys by. */
int arq_fsm_channel_keyed(const arq_session_t *sess);
/** Whether the keydown on the air, if any, is our DISCONNECT or our reply to
 *  the peer's: the frame that tells the peer the session is over, which
 *  ABORT does not cut (arq.c). */
bool arq_fsm_keydown_tells_peer(const arq_session_t *sess);
/** The station has no session left at all (STATION-ID-PLAN.md, "No
 *  session"): LISTENING or DISCONNECTED, with no teardown step owed (no reply
 *  to the peer's DISCONNECT, no linger, no ACCEPT fallback hold), no seed (the
 *  ACCEPT fallback's), no DISCONNECT due for a stale ACCEPT and no
 *  CONNECT deferred.  Only then is a station ID keyed.  Not
 *  arq_session_active(), which is false through all of these.  Our own
 *  keying is not looked at: the caller counts it as a signal. */
bool arq_fsm_finished(const arq_session_t *sess);
/** Whether the FSM will still tell the host DISCONNECTED for this session:
 *  it is up, or it ended on the peer's DISCONNECT and the reply (then the
 *  notice) is still to go.  A host DISCONNECT or ABORT is answered at once
 *  only when it is not (arq.c), so the host hears one per session. */
bool arq_fsm_notice_owed(const arq_session_t *sess);

/**
 * @brief Human-readable name for a connection state (for log output).
 */
const char *arq_conn_state_name(arq_conn_state_t s);

/** The link to the peer exists: CONNECTED, or DISCONNECTING (the teardown is
 *  still an exchange with that peer).  Energy on the channel in these states
 *  is the peer, not occupancy (the busy detector's mute, modem.c). */
bool arq_conn_state_has_peer(arq_conn_state_t s);

/**
 * @brief Human-readable name for an event (for log output).
 */
const char *arq_event_name(arq_event_id_t ev);

/* The carousel's open blocks as BUFFER shows them (arq_buffer_inflight_shown),
 * as last set with tx_inflight_bytes, readable without the session lock
 * (BUFFER from the TCP reactor). */
int arq_fsm_tx_inflight_published(void);
/* The host had bytes the carousel held dropped (CLEANTXBUFFER): BUFFER's count
 * without them, now and not at the next event.  Holding the session lock. */
void arq_fsm_tx_dropped_by_host(arq_session_t *sess);
/* In a session the host has not ended, the peer's data is still on its way
 * (car_peer_data_open); readable without the session lock. */
bool arq_fsm_rx_open_published(void);
/* What BUFFER counts of `inflight` unconfirmed bytes in the carousel's open
 * blocks, `unstopped` of them in blocks no floor BREAK has said are in: those,
 * but at least 1 while any is unconfirmed (0 means all acknowledged). */
int arq_buffer_inflight_shown(int inflight, int unstopped);

#endif /* ARQ_FSM_H_ */
