/* HERMES Modem — ARQ datalink entry point (FSM-based rewrite)
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "arq.h"
#include "arq_fsm.h"
#include "arq_tnc.h"
#include "arq_crypto.h"
#include "car_comp.h"
#include "arq_protocol.h"
#include "arq_trace.h"
#include "arq_timing.h"
#include "arq_modem.h"
#include "arq_channels.h"
#include "carousel.h"
#include "../modem/modem_mfsk.h"   /* MERCURY_MODE_MFSK, _N32 */
#include "../modem/modem_psk.h"    /* MERCURY_MODE_PSK3 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>

#include "../common/hermes_log.h"
#include "../common/os_interop.h"
#include "../common/virtual_clock.h"
#include "../common/defines_modem.h"
#include "../common/ring_buffer_posix.h"
#include "../common/message_store.h"
#include "../data_interfaces/tcp_interfaces.h"
#include "../modem/framer.h"
#include "../modem/freedv/freedv_api.h"
#include "../modem/station_id.h"

#define LOG_COMP "arq"

/* ======================================================================
 * Globals required by arq.h
 * ====================================================================== */

arq_info   arq_conn;

/* ======================================================================
 * Module-private state
 * ====================================================================== */

extern cbuf_handle_t data_tx_buffer_arq;
extern cbuf_handle_t data_tx_buffer_arq_control;
extern cbuf_handle_t data_rx_buffer_arq;

extern void init_model(void);

static arq_session_t    g_sess;
static arq_timing_ctx_t g_timing;

/* Serializes ALL access to g_sess.  g_sess is logically owned by the ARQ
 * event-loop thread (which runs the FSM and fires deadline timers), but
 * several scalar fields are also read by the modem RX/TX, TCP and GUI threads
 * through the getters below and written by the modem threads via
 * arq_update_link_metrics() (local_snr_x10) and arq_set_active_modem_mode()
 * (payload_mode).  Without this lock those concurrent accesses are a C data
 * race (UB): under -O2 the compiler is entitled to assume g_sess is not
 * modified concurrently and may hoist/cache the event loop's deadline_ms read,
 * so "now >= deadline_ms" never re-evaluates true and the deadline timer never
 * fires (the on-air ARQ handshake freeze).  Recursive so a dispatch callback
 * that re-enters a getter cannot self-deadlock; never acquired while holding
 * g_qmtx/g_evq_lock, so there is no lock-order inversion. */
/* glibc spells the static recursive-mutex initializer with the _NP suffix;
 * mingw-w64 winpthreads provides the non-suffixed PTHREAD_RECURSIVE_MUTEX_
 * INITIALIZER (and not the _NP one), so fall back to it for the Windows
 * cross-compile. */
#ifndef PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP PTHREAD_RECURSIVE_MUTEX_INITIALIZER
#endif
static pthread_mutex_t  g_sess_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* App TX ring buffer (data from TCP client) */
#define APP_TX_BUF_SIZE (64 * 1024)
static uint8_t         g_app_tx_storage[APP_TX_BUF_SIZE];
static cbuf_handle_t   g_app_tx_buf;
static pthread_mutex_t g_app_tx_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tx_changed = PTHREAD_COND_INITIALIZER;
/* A reader of the floor, handled ID or refusal holds g_app_tx_mtx or
 * g_submit_mtx; a writer holds both, in that order. */
static uint64_t g_connect_handled, g_connect_floor;
static bool g_dial_refused;

/* Under g_submit_mtx. A refused dial does not end the live call.
 * Remember its verdict even if the command bridge handles another
 * CONNECT before the payload bridge gets to these bytes. One entry
 * per unresolved write: the bus, its reader, a held TCP piece and a
 * direct writer. Acceptance releases all entries for that dial;
 * refusal leaves them until each writer checks or abandons its ID. */
#define MAX_DIAL_WRITES (ARQ_CH_CAP_TCP_PAYLOAD + 3)
static uint64_t g_dial_writes[MAX_DIAL_WRITES];
static size_t g_dial_count;

static bool tx_retired(uint64_t id)
{
    if (id < g_connect_floor) return true;
    if (id > g_connect_handled) return false;
    if (id == g_connect_handled) return g_dial_refused;
    for (size_t i = 0; i < g_dial_count; i++)
        if (g_dial_writes[i] == id) return true;
    return false;
}

static bool claim_write(uint64_t id)
{
    if (tx_retired(id))
    {
        errno = ECANCELED;
        return false;
    }
    if (id > g_connect_handled)
    {
        if (g_dial_count == MAX_DIAL_WRITES)
        {
            errno = ENOBUFS;
            return false;
        }
        g_dial_writes[g_dial_count++] = id;
    }
    return true;
}

static void release_write(uint64_t id, bool all)
{
    for (size_t i = g_dial_count; i > 0; i--)
    {
        if (g_dial_writes[i - 1] != id) continue;
        g_dial_writes[i - 1] = g_dial_writes[--g_dial_count];
        if (!all) break;
    }
}

static void reset_tx_locked(void)
{
    clear_buffer(g_app_tx_buf);
    pthread_cond_broadcast(&g_tx_changed);
}

/* The encryption state of the current session (arq_crypto.h).  Guarded by
 * g_app_tx_mtx, the lock the byte-stream callbacks already take: every path to
 * it is either alone or nested inside g_sess_lock, which is the order
 * cb_tx_read has always used.  Anything that reaches another subsystem (TNC
 * notices, the event queue) happens after the lock is released.
 *
 * With [crypto] mode = off none of this is ever touched: the callbacks take
 * their original paths, byte for byte.
 *
 * One of each, as there is one g_sess: the FSM runs one session at a time,
 * and g_neg below is tied to it by its session id.  Sessions side by side
 * would need these per session. */
static arq_xs_t g_xs;
/* The connect's two encryption bits as they went on air, for the session the
 * FSM is setting up (crypto_negotiate): our CALL's offer and the ACCEPT's
 * answer at the caller, the CALL's offer and our answer at the callee.  Kept
 * here, not in the session.  Guarded by g_app_tx_mtx, like g_xs. */
static struct { uint8_t session_id; bool valid, caller, offer, accept; } g_neg;
/* A CALL that offers encryption this station does not take ([crypto] off, or
 * no key for the caller) is said in the log as it is answered, before any
 * connect -- a caller requiring encryption hangs up at once, often before the
 * callee's session is up, and nothing else tells the callee's host why.  It can
 * then turn encryption on and call back. */
static void note_offer_answered_clear(const char *remote_call)
{
    HLOGI(LOG_COMP, "%s's CALL offers encryption; answering in the clear "
          "(encryption is off here, or there is no key for it)", remote_call);
}
/* The compression negotiation's (#506): the same shape as g_neg, without a key
 * exchange -- our CALL's offer and the ACCEPT's answer at the caller, the
 * CALL's offer and our answer at the callee.  Guarded by g_app_tx_mtx. */
static struct { uint8_t session_id; bool valid, caller, offer, accept; } g_cneg;

/* When PENDING last went to the host for the call we are answering; 0: none
 * outstanding (the host was told CONNECTED, CANCELPENDING or DISCONNECTED
 * since).  Written by the FSM's callbacks, cb_deliver_rx_data and
 * pending_hold, all on the event loop under g_sess_lock. */
static uint64_t g_pending_ms;

/* Guards the process-global arq_conn.  arq_conn is read and written from five
 * threads (event loop, cmd bridge, modem RX frame handlers, modem TX PTT path,
 * and the GUI status thread), so every field access is a data race without
 * this lock.  It is a LEAF lock: it is never held while acquiring g_sess_lock
 * or g_app_tx_mtx.  That is deliberate -- arq_get_runtime_snapshot() takes
 * g_app_tx_mtx (via cb_tx_backlog) before g_sess_lock, while cb_notify_
 * disconnected() writes arq_conn and then takes g_app_tx_mtx; guarding
 * arq_conn with either of those locks would invert an ordering and deadlock.
 * A separate leaf lock has no ordering relationship to maintain. */
static pthread_mutex_t g_conn_lock = PTHREAD_MUTEX_INITIALIZER;

/* The source of the host's last CONNECT, under g_conn_lock.  Kept apart from
 * arq_conn.src_addr, which an incoming CALL resets (cb_notify_pending), so the
 * session that CONNECT places still reports the host's source. */
static char g_connect_src[CALLSIGN_MAX_SIZE];

/* The host already has its DISCONNECTED for the session now ending: ABORT
 * answers at once, then the FSM still runs the teardown, and its end must not
 * say it again (the line carries no session id, so a host that has moved on
 * reads a late one as "my current session closed").  Under g_conn_lock; set
 * by ABORT with a session up, consumed by cb_notify_disconnected, cleared
 * when a new session starts (CONNECT, an incoming CALL). */
static bool g_host_told;

static bool notice_owed(void);
static bool keydown_tells_peer(void);

/* Station ID (#754): the state is with its code, after arrival_hold; the
 * session callbacks below tell it where a session starts and ends, and
 * whether a CONNECT is held behind it.  Under g_sess_lock: the event loop,
 * and the command bridge's CONNECT, DISCONNECT, ABORT and LISTEN OFF. */
static char g_sid_connect[CALLSIGN_MAX_SIZE];   /* the CONNECT held; "": none */

static uint64_t g_sid_hold_ms;     /* the host held for the ID: first PENDING; 0: none */
static uint64_t g_sid_hold_last;   /* its last PENDING */
static station_id_sched_t g_sid;
static bool     g_sid_session;     /* a session reached CONNECTED and its end
                                    * has not been seen */
static bool     g_sid_callee;      /* ...and this station answered it */
static bool     g_sid_keyed_end;   /* the ID on the air is a session's end */
static uint64_t g_sid_keyed_ms;
static char     g_sid_call[CALLSIGN_MAX_SIZE];   /* the callsign keyed */
/* Read on any thread. */
static _Atomic int  g_sid_mode = STATION_ID_MODE_DEFAULT;
static _Atomic bool g_sid_host_on;      /* the host's last CWID was ON */
static _Atomic bool g_sid_warned;       /* a MYCALL that does not fit, said */
static bool sid_hold_connect(const char *call);
static bool sid_cancel_connect(const char *why);
static void sid_session_started(bool callee);
static void sid_session_ended(void);
static void sid_answered(const char *remote_call);
static bool sid_hold_take(uint64_t first, uint64_t last, const char *from);
/* When an ABORT last left our DISCONNECT on the air (0: none).  Another ABORT
 * within ABORT_AGAIN_MS, longer than any keydown, cuts it.  The command
 * bridge worker's alone (handle_cmd).  Left stale, it can only make a later
 * ABORT cut, as before #665. */
#define ABORT_AGAIN_MS 30000
static uint64_t g_abort_left_ms;

/* Internal event queue */
#define ARQ_EV_QUEUE_CAP 64
static arq_event_t     g_evq[ARQ_EV_QUEUE_CAP];
static size_t          g_evq_head;
static size_t          g_evq_tail;
static size_t          g_evq_count;
static pthread_mutex_t g_evq_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_evq_cond  = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_evq_room  = PTHREAD_COND_INITIALIZER;

static arq_channel_bus_t g_bus;

static pthread_t g_loop_tid;
static pthread_t g_cmd_tid;
static pthread_t g_payload_tid;

/* Read by the modem RX/TX and TCP threads while the main thread writes them
 * at init/teardown.  `volatile` orders nothing between threads and is not
 * atomic in C -- formally a data race, and ThreadSanitizer flags exactly that
 * (arq_init writing g_initialized against arq_get_runtime_snapshot reading it
 * from the RX thread).  C11 atomics keep the plain read/write syntax, so only
 * the declaration changes. */
static _Atomic bool g_running;
static _Atomic bool g_initialized;

/* ======================================================================
 * Event queue helpers
 * ====================================================================== */

static bool evq_enqueue(const arq_event_t *ev, bool command)
{
    pthread_mutex_lock(&g_evq_lock);
    /* DATA_READY carries no bytes: the bridge has already written them
     * to the TX ring. One pending wake covers adjacent writes. Do not
     * fold across another event, or into the loop's detached batch. */
    if (ev->id == ARQ_EV_APP_DATA_READY && g_evq_count &&
        g_evq[(g_evq_tail + ARQ_EV_QUEUE_CAP - 1) % ARQ_EV_QUEUE_CAP].id == ARQ_EV_APP_DATA_READY)
    {
        pthread_mutex_unlock(&g_evq_lock);
        return true;
    }
    /* Only the command worker can wait for room: it holds no locks
     * needed by the consumer. Preserve LISTEN OFF and ABORT as well as
     * CONNECT. Even a DISCONNECT may be a callback from the loop itself. */
    while (command && g_running && g_evq_count == ARQ_EV_QUEUE_CAP)
        pthread_cond_wait(&g_evq_room, &g_evq_lock);
    bool room = g_evq_count < ARQ_EV_QUEUE_CAP;
    if (room)
    {
        g_evq[g_evq_tail] = *ev;
        g_evq_tail = (g_evq_tail + 1) % ARQ_EV_QUEUE_CAP;
        g_evq_count++;
        pthread_cond_signal(&g_evq_cond);
    }
    else
    {
        HLOGW(LOG_COMP, "Event queue full — dropped %s",
              arq_event_name(ev->id));
    }
    pthread_mutex_unlock(&g_evq_lock);
    return room;
}

static bool evq_push(const arq_event_t *ev)
{
    return evq_enqueue(ev, false);
}

/* Wake the event loop without queueing an event.  Called by the -x sock
 * lockstep transport (audioio.c) after each virtual_clock_set(): the loop's
 * pthread_cond_timedwait deadline is wall time, so in virtual mode it would
 * otherwise sleep up to its 500 ms cap past a due FSM deadline.  A bare
 * signal makes it re-read time_now_ms() and fire anything now due. */
void arq_notify_virtual_time(void)
{
    pthread_mutex_lock(&g_evq_lock);
    pthread_cond_signal(&g_evq_cond);
    pthread_mutex_unlock(&g_evq_lock);
}

/* Must be called with g_evq_lock held */
static bool evq_pop_locked(arq_event_t *ev)
{
    if (g_evq_count == 0) return false;
    *ev = g_evq[g_evq_head];
    g_evq_head = (g_evq_head + 1) % ARQ_EV_QUEUE_CAP;
    g_evq_count--;
    return true;
}

/* ======================================================================
 * PTT injection
 * ====================================================================== */

static void ptt_event_inject(int mode, bool ptt_on)
{
    arq_event_t ev = {0};
    ev.id   = ptt_on ? ARQ_EV_TX_STARTED : ARQ_EV_TX_COMPLETE;
    ev.mode = mode;
    evq_push(&ev);
}

/* ======================================================================
 * FSM callbacks
 * ====================================================================== */

static void cb_send_tx_frame(int packet_type, int mode,
                              size_t frame_size, const uint8_t *frame,
                              int burst_remaining)
{
    /* Frames of one PTT burst arrive as consecutive calls (FSM event loop
     * is single-threaded); the modem action is enqueued once, when the
     * last frame (burst_remaining == 0) lands in the ring.
     *
     * The counter lives in g_sess.pending_burst_frames rather than a
     * function-static so that it is covered by g_sess_lock — both this
     * call path (event loop, already under g_sess_lock) and the cmd-bridge
     * SEND_CQ path (which now holds g_sess_lock across this call) share the
     * same lock, preventing a burst-drop race. */
    if (!frame || frame_size == 0 || frame_size > INT_BUFFER_SIZE)
        return;

    /* The CQ and the station ID are 14 bytes on any mode: fill the frame, as
     * the FSM's send_frame does, or the modem refuses it for its size and a
     * station that transmits only MFSK sends it on DATAC16. */
    uint8_t padded[INT_BUFFER_SIZE];
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    if (tm && frame_size < (size_t)tm->payload_bytes)
    {
        memcpy(padded, frame, frame_size);
        memset(padded + frame_size, 0, (size_t)tm->payload_bytes - frame_size);
        frame = padded;
        frame_size = (size_t)tm->payload_bytes;
    }

    cbuf_handle_t dst = (packet_type == PACKET_TYPE_ARQ_DATA)
                        ? data_tx_buffer_arq
                        : data_tx_buffer_arq_control;

    if (write_buffer(dst, (uint8_t *)frame, frame_size) != 0)
    {
        HLOGW(LOG_COMP, "TX buffer write failed (ptype=%d size=%zu)",
              packet_type, frame_size);
    }
    else
    {
        g_sess.pending_burst_frames++;
    }

    if (burst_remaining > 0)
        return;  /* more frames of this burst follow */

    if (g_sess.pending_burst_frames == 0)
        return;  /* every write failed — nothing to transmit */

    arq_action_t action = {
        .type        = (packet_type == PACKET_TYPE_ARQ_DATA)
                       ? ARQ_ACTION_TX_PAYLOAD : ARQ_ACTION_TX_CONTROL,
        .mode        = mode,
        .frame_size  = frame_size,
        .frame_count = g_sess.pending_burst_frames,
    };
    g_sess.pending_burst_frames = 0;
    arq_modem_enqueue(&action);
}

/* Enqueue a pattern for the modem TX worker: no coded frame, the modem
 * synthesises the tone burst itself (send_pattern_ack in modem.c). */
static void cb_send_pattern(int pattern_kind)
{
    arq_action_t action = {
        .type         = ARQ_ACTION_TX_PATTERN,
        .mode         = -1,
        .frame_count  = 1,
        .pattern_kind = pattern_kind,
    };
    arq_modem_enqueue(&action);
}

/* Carousel keydown: the FSM's frames are only valid during the call, so the
 * modem gets a copy it frees when sent. */
static void cb_send_keydown(const arq_keydown_t *kd)
{
    arq_keydown_t *copy = (arq_keydown_t *)malloc(sizeof(*copy));
    if (!copy)
    {
        HLOGE(LOG_COMP, "keydown dropped: out of memory");
        arq_modem_ptt_off();          /* the carousel waits for its end */
        return;
    }
    *copy = *kd;
    arq_action_t action = {
        .type    = ARQ_ACTION_TX_KEYDOWN,
        .mode    = kd->f[0].mode,
        .keydown = copy,
    };
    if (arq_modem_enqueue(&action) != 0)
    {
        HLOGW(LOG_COMP, "keydown dropped: modem queue full");
        free(copy);
        arq_modem_ptt_off();
    }
}

/* The host replaced a failed session still ending with a CONNECT: BUFFER no
 * longer holds above 0 for it, and counts the queue, the new call's bytes
 * (buffer_shown_locked).  The layer stays ARQ_XS_FAILED for the old session's
 * frames.  Under g_app_tx_mtx. */
static bool g_failed_replaced;

/* End a session that must not continue: the handshake failed, a record failed
 * its tag, or required mode could not be met.  Nothing more is sent or
 * delivered; the client gets DISCONNECTED from the normal teardown, having
 * never been told CONNECTED if the handshake had not finished.  The queue goes
 * now and DISCONNECTED comes only after the teardown on the air, so BUFFER is
 * held above 0 in between: 0 says the peer has it all. */
static void crypto_abort(const char *why)
{
    /* As the host's ABORT ends it: nothing of this session may go on the air
     * any more (its bytes are dropped below; anything else would go clear),
     * so there is nothing to deliver.  A plain DISCONNECT drained the
     * carousel first: on air (AG7JC, 2026-12-22) a station in required mode
     * that met a clear peer went on keying the floor for 95 s, until its
     * host's call timeout, and its peer sat 148 s in a drain after a wrong
     * key.  ev.abort drops the carousel and sends one DISCONNECT, the
     * caller's in two copies off the floor (ev.tell_twice). */
    arq_event_t ev = { .id = ARQ_EV_APP_DISCONNECT, .abort = true, .tell_twice = true };

    HLOGW(LOG_COMP, "Ending the session: %s", why);
    pthread_mutex_lock(&g_app_tx_mtx);
    g_failed_replaced = false;
    arq_xs_end(&g_xs);
    g_xs.state = ARQ_XS_FAILED;
    reset_tx_locked();
    pthread_mutex_unlock(&g_app_tx_mtx);
    evq_push(&ev);
}

/* Right after the RF connect, on the event loop (under g_sess_lock, which is
 * recursive).  The two bits that went on air decide: both set means Noise_KK,
 * anything else is a clear session -- which required mode refuses. */
static void crypto_session_start(const char *remote_call, const char *local_call)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    g_failed_replaced = false;
    bool initiator  = g_neg.caller;
    bool negotiated = g_neg.valid && g_neg.session_id == g_sess.session_id &&
                      g_neg.offer && g_neg.accept;
    bool compress   = g_cneg.valid && g_cneg.session_id == g_sess.session_id && g_cneg.accept;
    pthread_mutex_unlock(&g_app_tx_mtx);
    const char *why = NULL;
    bool secure = false;

    if (negotiated)
    {
        uint8_t peer_pub[ARQ_CRYPTO_KEYLEN];
        char my_call[CALLSIGN_MAX_SIZE];
        arq_xs_params_t p;

        arq_conn_get_calls(my_call, NULL, NULL, sizeof(my_call));

        /* Both sides must bind the same strings.  The initiator is known by
         * the source callsign of its CALL; the responder by the callsign the
         * initiator DIALED -- which, on a station answering several SSIDs, is
         * the one whose CRC matched, not necessarily its primary. */
        p.initiator      = initiator;
        p.initiator_call = initiator ? my_call : remote_call;
        p.responder_call = initiator ? remote_call
                                     : ((local_call && local_call[0]) ? local_call : my_call);
        p.bw_token       = arq_protocol_bw_token_from_hz(arq_reported_bandwidth_hz());
        p.session_id     = g_sess.session_id;
        p.offer_bit      = true;
        p.accept_bit     = true;
        p.compress       = compress;

        if (arq_crypto_peer_key(remote_call, peer_pub) != 0)
            why = "the peer's key is no longer readable";
        else
        {
            int rc;

            pthread_mutex_lock(&g_app_tx_mtx);
            rc = arq_xs_begin_secure(&g_xs, &p, peer_pub);
            pthread_mutex_unlock(&g_app_tx_mtx);
            if (rc == 0)
                secure = true;
            else
                why = "the handshake could not start";
        }
        memset(peer_pub, 0, sizeof(peer_pub));
    }
    else
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        arq_xs_begin_clear(&g_xs);
        pthread_mutex_unlock(&g_app_tx_mtx);
        if (arq_crypto_mode() == ARQ_CRYPTO_REQUIRED)
            why = "encryption is required and the peer did not agree to it";
    }

    if (why != NULL)
    {
        crypto_abort(why);
        return;
    }

    if (secure)
    {
        /* CONNECTED goes to the client only when the handshake completes
         * (cb_deliver_rx_data), so it cannot send a byte in the clear. */
        HLOGI(LOG_COMP, "Connected to %s; encryption handshake started as %s",
              remote_call, initiator ? "initiator" : "responder");
        /* A late connect after the ACCEPT fallback's hold ended: that sent
         * CANCELPENDING, and the host would be free to hop for the whole
         * handshake (up to ~50 s on the floor).  Hold it again; pending_hold
         * repeats it and the end of the handshake clears it (#410 review). */
        if (!initiator && g_pending_ms == 0)
        {
            arq_tnc_send_pending();
            g_pending_ms = time_now_ms();
        }
        return;
    }

    g_pending_ms = 0;
    arq_tnc_send_connected();
    arq_tnc_send_encryption(false);
    HLOGI(LOG_COMP, "Connected to %s (not encrypted)", remote_call);
}

/* Commands put on the bus, and those the command bridge has handled: for
 * arq_wait_tcp_cmds_handled(), so a reply on the control port can wait until
 * what its command queued has taken effect (#818). */
static atomic_uint g_cmd_sent, g_cmd_handled;
static atomic_uint g_payload_sent, g_payload_written;
static pthread_mutex_t g_submit_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_connect_sent;     /* under g_submit_mtx */

/* Put a command on the bus and count it, as one step: a command on the bus
 * but not yet counted, from another thread, would be counted as handled in
 * the place of one queued after it, and end the wait before that one took
 * effect.  Never waits for room, so any thread may call it, under any lock. */
static int bus_send_cmd(const arq_cmd_msg_t *cmd)
{
    arq_cmd_msg_t stamped = *cmd;
    pthread_mutex_lock(&g_submit_mtx);
    stamped.payload_before = atomic_load(&g_payload_sent);
    stamped.connect_id = g_connect_sent + (cmd->type == ARQ_CMD_CONNECT);
    int rc = arq_channel_bus_try_send_cmd(&g_bus, &stamped);
    if (rc == 0)
    {
        g_connect_sent = stamped.connect_id;
        atomic_fetch_add(&g_cmd_sent, 1);
    }
    pthread_mutex_unlock(&g_submit_mtx);
    return rc;
}

/* Received bytes this session dropped: the ring was full with nothing
 * reading it.  Once non-zero, nothing more of the session is delivered (the
 * stream would have a hole in it), and the session is ended with the host's
 * ABORT (g_rx_abort_sent once the command bus took it).  Both reset when a
 * session starts or ends.  Event-loop thread only. */
static size_t g_rx_dropped;
static bool   g_rx_abort_sent;

static void rx_dropped_summary(const char *when)
{
    if (g_rx_dropped)
        HLOGW(LOG_COMP, "%s: %zu received bytes were dropped, no application reading them",
              when, g_rx_dropped);
    g_rx_dropped = 0;
    g_rx_abort_sent = false;
}

/* The session can't deliver what it receives any more: end it as the host's
 * ABORT does, so the peer hears a DISCONNECT and its application reports the
 * transfer failed, instead of its bytes being acknowledged and thrown away
 * until it hangs up.  Non-blocking: the command thread takes the session
 * lock this thread holds.  If the command bus is full, rx_abort_tick retries
 * on every pass of the event loop (at least every 500 ms), not only on the
 * next delivery: a peer that stops sending would make none. */
static void rx_end_session_for_no_reader(void)
{
    if (g_rx_abort_sent)
        return;
    arq_cmd_msg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = ARQ_CMD_ABORT;
    if (bus_send_cmd(&cmd) == 0)
    {
        g_rx_abort_sent = true;
        HLOGW(LOG_COMP, "Ending the session (ABORT): it can't deliver what it receives");
    }
    else
        HLOGD(LOG_COMP, "Command bus full: the session's ABORT will be retried");
}

/* Event loop, under g_sess_lock: an ABORT owed for a drop and not yet on the
 * bus.  g_rx_dropped resets when the session ends, so one owed is always for
 * the session still up. */
static void rx_abort_tick(void)
{
    if (g_rx_dropped && !g_rx_abort_sent)
        rx_end_session_for_no_reader();
}

static bool retire_tx_locked(bool idle);

static void cb_notify_connected(const char *remote_call, const char *local_call,
                                bool we_called)
{
    if (!we_called)
    {
        /* A CONNECT refused before dispatch has no session-end callback.
         * Keep rejecting its writes until this new call, then give the
         * caller a fresh queue. A later CONNECT may already own it. */
        pthread_mutex_lock(&g_app_tx_mtx);
        if (g_dial_refused)
            retire_tx_locked(true);
        pthread_mutex_unlock(&g_app_tx_mtx);
    }
    pthread_mutex_lock(&g_conn_lock);
    /* The side comes from the FSM.  It used to be inferred from src_addr (set
     * meant "we called"), but an incoming CALL handled just before a queued
     * CONNECT clears src_addr (cb_notify_pending), and the outgoing session
     * that CONNECT then placed was reported backwards. */
    arq_protocol_session_calls(we_called, remote_call, local_call,
                               g_connect_src, arq_conn.my_call_sign,
                               arq_conn.src_addr, arq_conn.dst_addr,
                               CALLSIGN_MAX_SIZE);
    arq_conn.TRX = RX;
    pthread_mutex_unlock(&g_conn_lock);
    sid_session_started(!we_called);
    /* Flush any stale RX bytes from the previous session before notifying
     * UUCP.  Moved here from cb_notify_disconnected so that the last bytes
     * of the previous session have time to drain to the TCP socket before
     * the buffer is cleared (clearing on disconnect races with UUCP reads). */
    clear_buffer(data_rx_buffer_arq);
    rx_dropped_summary("Previous session");
    /* A new session starts with a clean slate: drop any partial chat line left
     * over from the previous session's feed buffer. */
    msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_RX);
    msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_TX);

    if (arq_crypto_mode() == ARQ_CRYPTO_OFF)
    {
        g_pending_ms = 0;
        arq_tnc_send_connected();   /* dispatches to tnc_send_connected, which takes g_conn_lock via arq_conn_get_calls; must be outside our lock */
        /* With [crypto] off the host gets exactly what it got before
         * encryption existed: no UNENCRYPTED LINK after CONNECTED. */
        HLOGI(LOG_COMP, "Connected to %s", remote_call);
        return;
    }

    crypto_session_start(remote_call, local_call);
}

static void abort_hold_release(uint64_t now);
static void abort_hold_to_linger(uint64_t now);
static void linger_hold_drop(void);

static void cb_notify_pending(const char *remote_call, const char *local_call)
{
    /* An ABORT hold still on is an earlier session's: its CANCELPENDING goes
     * first, or it would cancel this PENDING (abort_hold_release). */
    abort_hold_release(time_now_ms());
    /* A linger's hold is this PENDING's now: no CANCELPENDING of its own. */
    linger_hold_drop();
    /* ...and so is the station ID's, whose ID owed this call drops. */
    sid_answered(remote_call);
    /* An incoming call makes us the callee, whatever an earlier session left
     * behind.  cb_notify_connected takes a set src_addr to mean "we called",
     * so addresses left over from an outgoing session that ended without
     * cb_notify_disconnected reported the next INCOMING session to the host
     * backwards: CONNECTED <our call> <the caller>, which BPQ does not route
     * to the BBS.  On air, KG9NI 1.9.22: CONNECT KG9NI-1 K7EK ended by LISTEN
     * OFF in DISCONNECTING (01:24), then K7EK called in (03:17), and the
     * session sat silent for 2 min until K7EK hung up.
     *
     * cb_notify_connected no longer reads these to tell the side, so the reset
     * only keeps the UI from showing the old session's calls.  It leaves
     * g_connect_src alone: a CONNECT may already be queued behind this CALL. */
    pthread_mutex_lock(&g_conn_lock);
    memset(arq_conn.src_addr, 0, sizeof(arq_conn.src_addr));
    memset(arq_conn.dst_addr, 0, sizeof(arq_conn.dst_addr));
    g_host_told = false;   /* a new session: its end is owed a notice */
    pthread_mutex_unlock(&g_conn_lock);
    arq_tnc_send_pending();
    g_pending_ms = time_now_ms();
    HLOGI(LOG_COMP, "Incoming connection from %s on %s (pending)",
          remote_call, (local_call && local_call[0]) ? local_call : "(primary)");
}

/* PENDING again, for the call already pending (arq_fsm.h).  Not
 * cb_notify_pending: its address reset must happen once, when the call
 * arrives.  A repeat is handled on the FSM thread after a host CONNECT may
 * have written src_addr/dst_addr on the command thread; clearing them then
 * left cb_notify_connected reporting the host's own call backwards (#477). */
static void cb_notify_pending_again(const char *remote_call)
{
    (void)remote_call;   /* the FSM logs the repeat with the callsign */
    arq_tnc_send_pending();
    g_pending_ms = time_now_ms();
}

/* Not the session's bandwidth: a CANCELPENDING tells the host only, and the
 * call it ends may still connect from the ACCEPT fallback, whose session must
 * run at the bandwidth the ACCEPT named (min(ours, the CALL's)).  Cleared, it
 * fell back to ours: a BW500 caller's late connect to a BW2300 callee ran the
 * two ends on different rungs and floors.  The FSM clears it when the call
 * ends without a session (arq_clear_session_bw), and a session's end does
 * (cb_notify_disconnected). */
static void cb_notify_cancelpending(void)
{
    g_pending_ms = 0;
    arq_tnc_send_cancelpending();
    HLOGI(LOG_COMP, "Incoming connection cancelled");
}

/* Retire this generation on both sides of the payload bus. A CONNECT
 * already submitted owns the next one; otherwise start an empty one for
 * idle writes, but not while an old session could still drain them.
 * Under g_app_tx_mtx. Returns whether a CONNECT is pending. */
static bool retire_tx_locked(bool idle)
{
    pthread_mutex_lock(&g_submit_mtx);
    g_connect_floor = g_connect_handled + 1;
    g_dial_refused = false;
    bool pending_dial = g_connect_sent != g_connect_handled;
    if (idle && !pending_dial)
        g_connect_handled = ++g_connect_sent;
    pthread_mutex_unlock(&g_submit_mtx);
    reset_tx_locked();
    return pending_dial;
}

/* Under g_sess_lock. There may be no session and no end callback. */
static void retire_host_writes(void)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    retire_tx_locked(!arq_fsm_notice_owed(&g_sess));
    pthread_mutex_unlock(&g_app_tx_mtx);
}

static void cb_notify_disconnected(bool to_no_client)
{
    (void)to_no_client;
    /* The session is over for the host: its station ID is owed from here,
     * keyed once the ARQ has finished (sid_tick). */
    sid_session_ended();
    if (g_sid_connect[0])
    {
        /* A CONNECT is behind the ID. As for one the FSM
         * defers (notify_session_ended), the old session's DISCONNECTED is
         * left out, read after the CONNECT as "your call failed", and so are
         * the clearing of the new call's addresses and the host's bytes for
         * it.  What was the old session's goes. */
        pthread_mutex_lock(&g_app_tx_mtx);
        arq_xs_end(&g_xs);
        g_neg.valid = false;
        pthread_mutex_unlock(&g_app_tx_mtx);
        msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_RX);
        g_pending_ms = 0;
        rx_dropped_summary("Session ended");
        pthread_mutex_lock(&g_conn_lock);
        bool told_held = g_host_told;
        g_host_told = false;
        pthread_mutex_unlock(&g_conn_lock);
        if (told_held)
        {
            if (arq_fsm_lingers_next(&g_sess))
                abort_hold_to_linger(time_now_ms());
            else
                abort_hold_release(time_now_ms());
        }
        HLOGI(LOG_COMP, "Disconnected (a CONNECT is behind the ID: no DISCONNECTED)");
        ARQ_TRACE_DUMP("disconnected");
        return;
    }
    pthread_mutex_lock(&g_conn_lock);
    bool was_connected = arq_conn.dst_addr[0] != '\0';
    memset(arq_conn.src_addr, 0, sizeof(arq_conn.src_addr));
    memset(arq_conn.dst_addr, 0, sizeof(arq_conn.dst_addr));
    arq_conn.session_bw = 0;
    arq_conn.TRX = RX;
    bool relisten = (arq_conn.listen && arq_conn.my_call_sign[0] != '\0');
    bool told = g_host_told;
    g_host_told = false;
    pthread_mutex_unlock(&g_conn_lock);   /* release BEFORE g_app_tx_mtx: leaf discipline */
    /* Flush stale TX bytes from the previous session.  RX bytes are flushed
     * at connection start (cb_notify_connected) instead of here, so that the
     * last delivered bytes have time to drain to the TCP socket before the
     * next session clears the buffer. */
    pthread_mutex_lock(&g_app_tx_mtx);
    bool pending_dial = retire_tx_locked(true);
    /* Keys go, and so does any partial inbound record: its plaintext prefix
     * is never delivered.  A failed one stays so until DISCONNECTED is out:
     * BUFFER's count goes by it (buffer_shown_locked). */
    bool failed = g_xs.state == ARQ_XS_FAILED;
    arq_xs_end(&g_xs);
    if (failed)
        g_xs.state = ARQ_XS_FAILED;
    g_neg.valid = false;
    g_cneg.valid = false;
    pthread_mutex_unlock(&g_app_tx_mtx);
    /* The car's compression models go with the session (car_set_comp(false)
     * frees them; a session that never compressed has none). */
    if (g_sess.car)
        car_set_comp(g_sess.car, false);
    /* Discard any partial chat line so the next session's first message is not
     * glued onto trailing bytes from this one. */
    msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_RX);
    msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_TX);
    /* A PENDING still outstanding: the session ended in its encryption
     * handshake, before the host was told CONNECTED (crypto_session_start).
     * The host hears the call is off, as when we stop answering one.  Only
     * with [crypto] on: off, a station sends what it sent before. */
    bool pending = g_pending_ms != 0 && arq_crypto_mode() != ARQ_CRYPTO_OFF;
    g_pending_ms = 0;
    rx_dropped_summary("Session ended");
    if (told)
    {
        HLOGI(LOG_COMP, "Disconnected (the host was told at its ABORT)");
        /* The ABORT hold's CANCELPENDING goes here, as the session ends, not
         * after the pass: fsm_disconnecting's RX_CALL ends the session and
         * answers the CALL in one dispatch, and that CALL's PENDING must
         * come after it (abort_hold).  A session ending into a linger keeps
         * the host held instead: the linger's hold takes it over, with no
         * CANCELPENDING and PENDING back to back (linger_hold). */
        if (arq_fsm_lingers_next(&g_sess))
            abort_hold_to_linger(time_now_ms());
        else
            abort_hold_release(time_now_ms());
    }
    else if (!pending_dial)
    {
        if (pending)
            arq_tnc_send_cancelpending();
        arq_tnc_send_disconnected();
        HLOGI(LOG_COMP, "Disconnected");
    }
    if (failed)
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        arq_xs_end(&g_xs);
        g_failed_replaced = false;
        pthread_mutex_unlock(&g_app_tx_mtx);
    }
    ARQ_TRACE_DUMP("disconnected");
    /* Return to LISTENING after any disconnection (failed call, cancelled call,
     * or ended session) as long as listen mode is active.  The was_connected
     * guard was thought to prevent spurious APP_LISTEN from APP_DISCONNECT-in-
     * DISCONNECTED, but fsm_disconnected has no APP_DISCONNECT handler, so
     * notify_disconnected is never called from that path. */
    (void)was_connected;
    if (relisten)
    {
        arq_event_t ev = { .id = ARQ_EV_APP_LISTEN };
        evq_push(&ev);
    }
}

/* Into data_rx_buffer_arq, under g_sess_lock.  While something reads the
 * ring (a TCP data client, or the host holding the TNC), a full ring is
 * waited on, as before: the reader drains it, and the TCP reactor never
 * waits on this lock (#590).  With nothing reading -- the host closed its
 * data port mid-session, or was dropped for not reading -- nothing ever
 * would, and waiting stopped the event loop for good: no frames decoded, no
 * timers, the link left to die on the peer's watchdog.
 *
 * So what fits is kept and the rest dropped, with a warning.  The dropped
 * bytes were acknowledged on the air, so from the first one the session's
 * stream has a hole: nothing more of it is delivered, even to a client
 * that reconnects (it would get the bytes before the hole, then the ones
 * after, with nothing marking the gap), and the session is ended with an
 * ABORT, so the peer learns the transfer failed. */
static void deliver_plaintext(const uint8_t *data, size_t len)
{
    if (!data || len == 0)
        return;
    size_t put = 0;
    while (put < len && g_rx_dropped == 0)
    {
        size_t room = circular_buf_free_size(data_rx_buffer_arq);
        size_t n = len - put < room ? len - put : room;
        if (n > 0)
        {
            write_buffer(data_rx_buffer_arq, (uint8_t *)data + put, n);  /* the only writer: it fits */
            put += n;
            continue;
        }
        if (!tnc_rx_reader_attached())
            break;
        hermes_usleep(10000);   /* full, and a reader there to drain it */
    }
    if (put < len)
    {
        if (g_rx_dropped == 0)
            HLOGW(LOG_COMP, "No application is reading the session's received data and its buffer is full: "
                  "dropping the rest of the session's data");
        g_rx_dropped += len - put;
        rx_end_session_for_no_reader();
    }

    char my_call[CALLSIGN_MAX_SIZE], src[CALLSIGN_MAX_SIZE], dst[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, src, dst, CALLSIGN_MAX_SIZE);
    const char *peer = (dst[0] && strcmp(dst, my_call) != 0) ? dst : src;
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, peer, data, len);
}

static void cb_deliver_rx_data(const uint8_t *data, size_t len)
{
    /* Only ever called from the event loop, so one static buffer is enough;
     * it holds a record's client bytes (arq_xs_rx_feed). */
    static uint8_t plain[ARQ_CRYPTO_REC_RAW_MAX];

    if (!data || len == 0 || len > INT_BUFFER_SIZE)
        return;

    if (arq_crypto_mode() == ARQ_CRYPTO_OFF)
    {
        deliver_plaintext(data, len);
        return;
    }

    while (len > 0)
    {
        char fp[ARQ_CRYPTO_FP_HEXLEN + 1] = { 0 };
        arq_xs_event_t ev = ARQ_XS_EV_NONE;
        size_t n, used;
        bool comp;

        pthread_mutex_lock(&g_app_tx_mtx);
        n = arq_xs_rx_feed(&g_xs, data, len, &used, plain, sizeof(plain), &ev);
        comp = g_xs.comp;
        if (ev == ARQ_XS_EV_SECURE)
            memcpy(fp, g_xs.fingerprint, sizeof(fp));
        pthread_mutex_unlock(&g_app_tx_mtx);
        data += used;
        len -= used;

        if (ev == ARQ_XS_EV_SECURE)
        {
            arq_event_t e = { .id = ARQ_EV_APP_DATA_READY };

            g_pending_ms = 0;
            arq_tnc_send_connected();
            arq_tnc_send_encryption(true);
            HLOGI(LOG_COMP, "Session encrypted%s; peer key fingerprint %s",
                  comp ? ", its payload compressed" : "", fp);
            /* The responder's reply is queued now, and the client may start
             * sending: either way ARQ has something to transmit. */
            evq_push(&e);
        }

        if (n > 0)
            deliver_plaintext(plain, n);

        if (ev == ARQ_XS_EV_FAILED)
        {
            crypto_abort("authentication failed");
            return;
        }
    }
}

/* The crypto layer's view of the client queue.  g_app_tx_mtx is held. */
static size_t xs_pull(uint8_t *dst, size_t max, void *ctx)
{
    size_t avail = size_buffer(g_app_tx_buf);

    (void) ctx;
    if (avail > max)
        avail = max;
    if (avail == 0)
        return 0;
    return read_buffer(g_app_tx_buf, dst, avail) == 0 ? avail : 0;
}

/* BUFFER's count, from n bytes: at least 1 from a failed session until its
 * DISCONNECTED.  The host's queue went at the failure, and what it writes
 * until then goes too; 0 would say the peer has it all.  Not in cb_tx_backlog,
 * which the FSM drains by.  Under g_app_tx_mtx. */
static int buffer_shown_locked(int n)
{
    if (g_xs.state != ARQ_XS_FAILED)
        return n;
    if (g_failed_replaced)
        return (int)size_buffer(g_app_tx_buf);
    return n <= 0 ? 1 : n;
}

static int tx_backlog_locked(void)
{
    size_t plain = size_buffer(g_app_tx_buf);
    return (arq_crypto_mode() == ARQ_CRYPTO_OFF)
           ? (int)plain
           : (int)arq_xs_tx_pending(&g_xs, plain);
}

static int cb_tx_backlog(void)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    int n = tx_backlog_locked();
    pthread_mutex_unlock(&g_app_tx_mtx);
    return n;
}

/* The queue as BUFFER counts it: tx_backlog_locked, but with the client's
 * bytes counted before an encrypted session is up too (arq_xs_buffer_pending).
 * Under g_app_tx_mtx. */
static int buffer_backlog_locked(void)
{
    size_t plain = size_buffer(g_app_tx_buf);
    return (arq_crypto_mode() == ARQ_CRYPTO_OFF)
           ? (int)plain
           : (int)arq_xs_buffer_pending(&g_xs, plain);
}

/* A CONNECT held for the station ID (sid_hold_connect): from it on, the
 * host's bytes are for the new call, and the session still ending takes no
 * more of them (STATION-ID-PLAN.md, "The host's bytes").  The FSM's view
 * only: BUFFER still counts them for the host. */
static _Atomic bool g_sid_holding;

static int cb_fsm_tx_backlog(void)
{
    return atomic_load(&g_sid_holding) ? 0 : cb_tx_backlog();
}

static int cb_tx_read(uint8_t *buf, size_t len)
{
    if (!buf || len == 0) return 0;
    if (atomic_load(&g_sid_holding)) return 0;
    pthread_mutex_lock(&g_app_tx_mtx);
    int n = 0;
    if (arq_crypto_mode() == ARQ_CRYPTO_OFF)
    {
        size_t avail = size_buffer(g_app_tx_buf);
        if (avail > len) avail = len;
        if (avail > 0)
            n = (read_buffer(g_app_tx_buf, buf, avail) == 0) ? (int)avail : 0;
    }
    else
    {
        /* `len` is the room left in the carousel block being opened, which a
         * record fills (arq_crypto.h, RECORD SIZE). */
        n = (int)arq_xs_tx_read(&g_xs, buf, len, xs_pull, NULL);
    }
    pthread_cond_broadcast(&g_tx_changed);
    pthread_mutex_unlock(&g_app_tx_mtx);
    return n;
}

/* Of the bytes cb_tx_read just gave, the client's: a record that compresses
 * carries more than its own length.  For BUFFER and the bytes in flight. */
static int cb_tx_read_app(void)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    int n = (int)g_xs.tx_app;
    pthread_mutex_unlock(&g_app_tx_mtx);
    return n;
}

/* The compression negotiation (#506).  As VARA's, the caller decides, for
 * both directions: it offers unless its host said COMPRESSION OFF, and the
 * callee takes the offer whatever its own host said.  [compression] mode =
 * off keeps a station out of it, offering nothing and taking nothing.  The
 * session compresses when the CALL offered and the ACCEPT took it: an
 * encrypted one in its records (arq_crypto.h, COMPRESSION), any other in the
 * carousel. */
static atomic_bool s_compression_on;                  /* [compression] mode */
static atomic_bool s_compression_host = true;         /* COMPRESSION: not OFF */

void arq_compression_configure(bool on) { atomic_store(&s_compression_on, on); }
bool arq_compression_enabled(void) { return atomic_load(&s_compression_on); }
void arq_compression_set_host(bool on) { atomic_store(&s_compression_host, on); }
bool arq_compression_host(void) { return atomic_load(&s_compression_host); }

static bool cb_compression_negotiate(arq_neg_step_t step, const char *remote_call,
                                     uint8_t session_id, bool peer_bit)
{
    (void)remote_call;
    bool bit = false;
    if (!atomic_load(&s_compression_on))
        return false;
    pthread_mutex_lock(&g_app_tx_mtx);
    switch (step)
    {
    case ARQ_NEG_CALL_OUT:
        bit = atomic_load(&s_compression_host);
        g_cneg.valid = true; g_cneg.caller = true; g_cneg.session_id = session_id;
        g_cneg.offer = bit; g_cneg.accept = false;
        break;
    case ARQ_NEG_CALL_TX:
        bit = g_cneg.valid && g_cneg.caller && g_cneg.session_id == session_id && g_cneg.offer;
        break;
    case ARQ_NEG_CALL_IN:
        g_cneg.valid = true; g_cneg.session_id = session_id; g_cneg.caller = false;
        g_cneg.offer = peer_bit;
        g_cneg.accept = peer_bit;      /* the caller decides: take what it offers */
        break;
    case ARQ_NEG_ACCEPT_OUT:
        bit = g_cneg.valid && g_cneg.session_id == session_id && g_cneg.accept;
        break;
    case ARQ_NEG_ACCEPT_IN:
        if (g_cneg.valid && g_cneg.session_id == session_id)
            g_cneg.accept = g_cneg.offer && peer_bit;
        break;
    case ARQ_NEG_SESSION_UP:
    {
        bool encrypted = g_neg.valid && g_neg.session_id == session_id && g_neg.offer && g_neg.accept;
        bit = g_cneg.valid && g_cneg.session_id == session_id && g_cneg.accept && !encrypted;
        break;
    }
    }
    pthread_mutex_unlock(&g_app_tx_mtx);
    return bit;
}

static bool cb_crypto_negotiate(arq_neg_step_t step, const char *remote_call,
                                uint8_t session_id, bool peer_bit)
{
    bool bit = false;
    bool clear_offer = false;

    if (arq_crypto_mode() == ARQ_CRYPTO_OFF)
    {
        if (step == ARQ_NEG_CALL_IN && peer_bit)
            note_offer_answered_clear(remote_call);
        return false;
    }
    pthread_mutex_lock(&g_app_tx_mtx);
    switch (step)
    {
    case ARQ_NEG_CALL_OUT:
        /* the offer goes on air as the session id's low bit */
        bit = arq_crypto_should_offer(remote_call);
        g_neg.valid = true; g_neg.caller = true;
        g_neg.session_id = bit ? session_id | ARQ_CALL_CRYPTO_OFFER : session_id;
        g_neg.offer = bit; g_neg.accept = false;
        break;
    case ARQ_NEG_CALL_IN:
        g_neg.valid = true; g_neg.session_id = session_id; g_neg.caller = false;
        g_neg.offer = peer_bit;
        g_neg.accept = arq_crypto_answer_call(remote_call, peer_bit) == ARQ_CRYPTO_ANSWER_SECURE;
        clear_offer = peer_bit && !g_neg.accept;
        break;
    case ARQ_NEG_ACCEPT_OUT:
        bit = g_neg.valid && g_neg.session_id == session_id && g_neg.accept;
        break;
    case ARQ_NEG_ACCEPT_IN:
        if (g_neg.valid && g_neg.session_id == session_id)
            g_neg.accept = g_neg.offer && peer_bit;
        break;
    case ARQ_NEG_CALL_TX:       /* compression's steps: nothing for the key exchange */
    case ARQ_NEG_SESSION_UP:
        break;
    }
    pthread_mutex_unlock(&g_app_tx_mtx);
    if (clear_offer)
        note_offer_answered_clear(remote_call);
    return bit;
}

static void cb_send_buffer_status(int backlog_bytes)
{
    /* During the handshake the client has not been told CONNECTED, and the
     * backlog is only our own handshake message: nothing of the client's. */
    if (arq_crypto_mode() != ARQ_CRYPTO_OFF)
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        bool handshaking = (g_xs.state == ARQ_XS_HANDSHAKE);
        backlog_bytes = buffer_shown_locked(backlog_bytes);
        pthread_mutex_unlock(&g_app_tx_mtx);
        if (handshaking)
            return;
    }

    arq_tnc_send_buffer((uint32_t)(backlog_bytes < 0 ? 0 : backlog_bytes));
}

static int normalize_bandwidth_hz(int bw_hz)
{
    if (bw_hz == ARQ_BANDWIDTH_NARROW_HZ ||
        bw_hz == ARQ_BANDWIDTH_FULL_HZ ||
        bw_hz == ARQ_BANDWIDTH_TACTICAL_HZ)
        return bw_hz;

    return ARQ_BANDWIDTH_FULL_HZ;
}

static int active_session_bandwidth_hz(void)
{
    pthread_mutex_lock(&g_conn_lock);
    int session_bw = arq_conn.session_bw;
    int bw         = arq_conn.bw;
    pthread_mutex_unlock(&g_conn_lock);
    if (session_bw != 0)
        return normalize_bandwidth_hz(session_bw);
    return normalize_bandwidth_hz(bw);
}

int arq_reported_bandwidth_hz(void)
{
    return active_session_bandwidth_hz();
}

void arq_set_trx(int trx)
{
    pthread_mutex_lock(&g_conn_lock);
    arq_conn.TRX = trx;
    pthread_mutex_unlock(&g_conn_lock);
}

int arq_get_trx(void)
{
    pthread_mutex_lock(&g_conn_lock);
    int t = arq_conn.TRX;
    pthread_mutex_unlock(&g_conn_lock);
    return t;
}

void arq_conn_get_calls(char *my_call, char *src_addr, char *dst_addr, size_t bufsz)
{
    if (bufsz == 0) return;
    pthread_mutex_lock(&g_conn_lock);
    if (my_call)  { snprintf(my_call,  bufsz, "%s", arq_conn.my_call_sign); }
    if (src_addr) { snprintf(src_addr, bufsz, "%s", arq_conn.src_addr); }
    if (dst_addr) { snprintf(dst_addr, bufsz, "%s", arq_conn.dst_addr); }
    pthread_mutex_unlock(&g_conn_lock);
}

void arq_set_callsign(const char *callsign)
{
    pthread_mutex_lock(&g_conn_lock);
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s",
             callsign ? callsign : "");
    /* Setting a new primary callsign clears all secondary callsigns. */
    memset(arq_conn.secondary_calls, 0, sizeof(arq_conn.secondary_calls));
    arq_conn.secondary_call_count = 0;
    pthread_mutex_unlock(&g_conn_lock);
    /* Log the argument, not the shared field: the field may have changed by
     * the time the lock is released. */
    HLOGI(LOG_COMP, "My callsign: %s", callsign ? callsign : "");
}

int arq_get_bw(void)
{
    pthread_mutex_lock(&g_conn_lock);
    int bw = arq_conn.bw;
    pthread_mutex_unlock(&g_conn_lock);
    return bw;
}

/* ======================================================================
 * CMD bridge worker
 * ====================================================================== */

/* Payload messages put on the bus, and those the payload bridge has written
 * to g_app_tx_buf.  The two bridges run apart, so a DISCONNECT right behind
 * the application's last bytes could reach the FSM before them: nothing
 * queued, the session ended at once and the bytes were dropped (on air,
 * 2026-10-18: a reply, then DISCONNECT, the same millisecond). */
/* Wait only for earlier writes. Later ones may in turn be waiting for
 * a CONNECT behind this command. A full buffer bounds the wait. */
static void wait_payload_written(unsigned target)
{
    for (int i = 0; i < 1000 && (int)(atomic_load(&g_payload_written) - target) < 0; i++)
        hermes_usleep(1000);
}

/* The command worker never waits for the event loop with a lock held.
 * Retire a refused dial, including bytes already submitted for it. */
static void finish_connect(uint64_t id, bool refused)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    pthread_mutex_lock(&g_submit_mtx);
    g_connect_handled = id;
    g_dial_refused = refused;
    if (!refused)
        release_write(id, true);
    pthread_mutex_unlock(&g_submit_mtx);
    pthread_cond_broadcast(&g_tx_changed);
    pthread_mutex_unlock(&g_app_tx_mtx);
}

/* Under g_sess_lock. Check again in the event loop: a peer's end
 * ahead of LISTEN OFF may still be in the detached batch. */
static void sid_release_for_listen_off(void)
{
    if (g_sess.conn_state == ARQ_CONN_DISCONNECTED && arq_fsm_notice_owed(&g_sess))
    {
        /* The reply still holds the old session's end callback.
         * It must not arm a fresh ID after this release. */
        g_sid_session = false;
        sid_cancel_connect("LISTEN OFF");
    }
    if (g_sid.owed == STATION_ID_OWED_END)
    {
        station_id_unowe(&g_sid, STATION_ID_OWED_END);
        HLOGI(LOG_COMP, "Station ID dropped: LISTEN OFF, the host has the radio");
    }
}

static void handle_cmd(const arq_cmd_msg_t *msg)
{
    arq_event_t ev = {0};

    switch (msg->type)
    {
    case ARQ_CMD_SET_CALLSIGN:
        arq_set_callsign(msg->arg0);
        /* REGISTERED for this path is sent by the MYCALL handler itself, so it
         * cannot overtake the OK that answers the command -- see
         * data_interfaces/tcp_interfaces.c.  Reconnect still notifies below. */
        return;

    case ARQ_CMD_ADD_SECONDARY_CALLSIGN:
    {
        int new_count = -1;
        pthread_mutex_lock(&g_conn_lock);
        if (arq_conn.secondary_call_count < CALLSIGN_MAX_SECONDARY)
        {
            snprintf(arq_conn.secondary_calls[arq_conn.secondary_call_count],
                     CALLSIGN_MAX_SIZE, "%s", msg->arg0);
            arq_conn.secondary_call_count++;
            new_count = arq_conn.secondary_call_count;
        }
        pthread_mutex_unlock(&g_conn_lock);
        if (new_count >= 0)
            HLOGI(LOG_COMP, "Secondary callsign added: %s (total=%d)", msg->arg0, new_count);
        else
            HLOGW(LOG_COMP, "Secondary callsign list full (max=%d), ignoring %s",
                  CALLSIGN_MAX_SECONDARY, msg->arg0);
        return;
    }

    case ARQ_CMD_CLEAR_SECONDARY_CALLSIGNS:
        pthread_mutex_lock(&g_conn_lock);
        memset(arq_conn.secondary_calls, 0, sizeof(arq_conn.secondary_calls));
        arq_conn.secondary_call_count = 0;
        pthread_mutex_unlock(&g_conn_lock);
        HLOGI(LOG_COMP, "Secondary callsigns cleared");
        return;

    case ARQ_CMD_SET_BANDWIDTH:
        pthread_mutex_lock(&g_conn_lock);
        arq_conn.bw = normalize_bandwidth_hz(msg->value);
        pthread_mutex_unlock(&g_conn_lock);
        return;

    case ARQ_CMD_SET_RETRY:
        pthread_mutex_lock(&g_conn_lock);
        arq_conn.retry_slots = msg->value;
        pthread_mutex_unlock(&g_conn_lock);
        arq_set_retry_slots(msg->value);   /* outside lock: takes g_sess_lock internally */
        return;

    case ARQ_CMD_CLEAN_TX_BUFFER:
    {
        /* VARA's CLEANTXBUFFER: drop the host's bytes not yet sent, keep the
         * session.  BPQ32 sends it right before DISCONNECT at its session
         * time limit, so the DISCONNECT's drain has nothing left to wait
         * for.  Frames already on the air (awaiting an ACK) stay: the FSM
         * owns those, and clearing them is ABORT's job.  The host's bytes
         * sent before this command count as unsent too.  Clear before
         * waiting as well: with g_app_tx_buf full the payload bridge is
         * parked in write_buffer, and only a clear lets it finish. */
        size_t dropped = 0;
        for (int pass = 0; pass < 2; pass++)
        {
            pthread_mutex_lock(&g_app_tx_mtx);
            dropped += size_buffer(g_app_tx_buf);
            reset_tx_locked();
            dropped += arq_xs_drop_held(&g_xs);
            pthread_mutex_unlock(&g_app_tx_mtx);
            /* With compression on the car has read up to ~18 KB of them out of
             * that buffer into its own, ahead of the blocks (#803 review): they are
             * the host's unsent bytes too, and the DISCONNECT's drain would wait
             * for them.  Taken apart from g_app_tx_mtx, never nested in it: the
             * event loop takes g_sess_lock and then g_app_tx_mtx (cb_tx_read). */
            pthread_mutex_lock(&g_sess_lock);
            if (g_sess.car)
            {
                dropped += car_drop_unopened(g_sess.car);
                arq_fsm_tx_dropped_by_host(&g_sess);
            }
            pthread_mutex_unlock(&g_sess_lock);
            if (pass == 0)
                wait_payload_written(msg->payload_before);
        }
        HLOGI(LOG_COMP, "CLEANTXBUFFER: dropped %zu unsent bytes", dropped);
        /* The message store took those bytes when they were queued: a
         * partly sent chat line must not be glued onto the next message. */
        if (dropped > 0)
            msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_TX);
        arq_tnc_send_cleantxbuffer(dropped > 0);
        return;
    }

    case ARQ_CMD_SET_CALLINT:
        if (msg->value <= 0)
        {
            atomic_store(&arq_callint_override_s, ARQ_CALLINT_DEFAULT_S);
            const arq_mode_timing_t *ctrl =
                arq_protocol_mode_timing(ARQ_CONTROL_MODE);
            HLOGI(LOG_COMP, "CALLINT reset to default (%.1fs)",
                  ctrl ? ctrl->retry_interval_s : 8.0f);
        }
        else
        {
            float v = (float)msg->value;
            if (v < ARQ_CALLINT_MIN_S) v = ARQ_CALLINT_MIN_S;
            atomic_store(&arq_callint_override_s, v);
            HLOGI(LOG_COMP, "CALLINT set to %.1fs", v);
        }
        return;

    case ARQ_CMD_LISTEN_ON:
        pthread_mutex_lock(&g_conn_lock);
        arq_conn.listen = true;
        pthread_mutex_unlock(&g_conn_lock);
        ev.id = ARQ_EV_APP_LISTEN;
        break;

    case ARQ_CMD_LISTEN_OFF:
        pthread_mutex_lock(&g_conn_lock);
        arq_conn.listen = false;
        pthread_mutex_unlock(&g_conn_lock);
        /* The host takes the radio: an ID owed after a session would go on
         * a channel it may have left (STATION-ID-PLAN.md). */
        pthread_mutex_lock(&g_sess_lock);
        sid_release_for_listen_off();
        pthread_mutex_unlock(&g_sess_lock);
        ev.id = ARQ_EV_APP_STOP_LISTEN;
        break;

    case ARQ_CMD_CONNECT:
    {
        const char *why = NULL;
        if (!arq_crypto_may_call(msg->arg1, &why))
        {
            HLOGW(LOG_COMP, "Not calling %s: %s", msg->arg1, why);
            finish_connect(msg->connect_id, true);
            arq_tnc_send_disconnected();
            return;
        }
        ev.id = ARQ_EV_APP_CONNECT;
        ev.connect_id = msg->connect_id;
        snprintf(ev.local_call, CALLSIGN_MAX_SIZE, "%s", msg->arg0);
        snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", msg->arg1);
        if (!evq_enqueue(&ev, true))
            finish_connect(msg->connect_id, true);
        return;
    }

    case ARQ_CMD_SEND_CQ:
    {
        uint8_t frame[INT_BUFFER_SIZE];
        char cq_my_call[CALLSIGN_MAX_SIZE];
        pthread_mutex_lock(&g_conn_lock);
        snprintf(cq_my_call, sizeof(cq_my_call), "%s", arq_conn.my_call_sign);
        pthread_mutex_unlock(&g_conn_lock);
        const char *source_call = msg->arg0[0] ? msg->arg0 : cq_my_call;
        int bw_hz = normalize_bandwidth_hz(msg->value);
        int n = arq_protocol_build_cq(frame, sizeof(frame), source_call, bw_hz);
        if (n <= 0)
        {
            HLOGW(LOG_COMP, "Failed to build CQ frame (source=%s bw=%d)",
                  source_call, bw_hz);
            return;
        }

        pthread_mutex_lock(&g_sess_lock);
        /* On the floor from a station that transmits only MFSK: a
         * listener routes it by its packet type off any decoder. */
        int cq_mode = ARQ_TX_MFSK_ONLY ? arq_floor_mode(bw_hz) : g_sess.control_mode;
        /* Hold g_sess_lock across the call so that g_sess.pending_burst_frames
         * is protected — the event loop also holds this lock during dispatch. */
        cb_send_tx_frame(PACKET_TYPE_ARQ_CQ, cq_mode, (size_t)n, frame, 0);
        pthread_mutex_unlock(&g_sess_lock);
        HLOGI(LOG_COMP, "Queued CQ frame from %s (%d Hz)", source_call, bw_hz);
        return;
    }

    case ARQ_CMD_DISCONNECT:
        /* DISCONNECTED is the host's "the session is closed", sent when it
         * is: VARA's command reference has DISCONNECT end the link "once the
         * TX buffer is empty" and DISCONNECTED mean "Session closed by either
         * end".  The FSM ends the session -- the drain, then the DISCONNECT
         * exchange -- and its end says DISCONNECTED (cb_notify_disconnected).
         * We deliberately do NOT clear g_app_tx_buf here: the FSM drains any
         * bytes still queued first.  ABORT stays immediate.
         *
         * Saying it at once let a scanning host move the radio mid-teardown:
         * BPQ32 restarts its scan 15 s after DISCONNECTED (SCANSTART 15), and
         * its LISTEN OFF ended the session before the peer had our DISCONNECT
         * (on air, K7EK and KG9NI, 1.9.22: a retry due 20 s after the first
         * cut off, and drains cut with no DISCONNECT sent at all; the peer
         * timed out after 240 s).  BPQ32 keeps the radio while it waits for
         * DISCONNECTED, and ABORTs after 30 s.
         *
         * With no session up there is nothing to end and no later notice to
         * wait for: answer at once.  Not arq_session_active(): a session that
         * ended on the peer's DISCONNECT is no longer active, but its notice
         * waits for our reply to go out, and answering here too said it
         * twice. */
        /* A CONNECT held for the station ID is the host's call: it is off,
         * and the session still ending, if any, says DISCONNECTED again. */
        pthread_mutex_lock(&g_sess_lock);
        sid_cancel_connect("DISCONNECT");
        pthread_mutex_unlock(&g_sess_lock);
        if (!notice_owed())
            arq_tnc_send_disconnected();
        wait_payload_written(msg->payload_before);
        ev.id = ARQ_EV_APP_DISCONNECT;
        break;

    case ARQ_CMD_ABORT:
        /* Dirty disconnect: drop everything still held -- the host's unsent
         * bytes here, the frames awaiting an ACK and the re-staged ones in the
         * FSM (ev.abort) -- and go at once, without the drain DISCONNECT waits
         * for.  The peer is still told: the FSM sends one DISCONNECT, never
         * over a frame on the air, and the callee's out of turn if no slot
         * comes before a scanning host takes the radio (abort_teardown), so
         * the peer need not time out (#218: the comment and docs/TNC.md said
         * no frame went out; one always did).
         *
         * DISCONNECTED goes at once: a host that ABORTs is done waiting
         * (BPQ32 releases the radio on it).  That is this session's notice,
         * so its end in the FSM doesn't send another (g_host_told): on air,
         * VE4KLM 5 Nov, a second one came 58 s later, after the unanswered
         * DISCONNECT frames, when JNOS had already moved on. */
        clear_connection_data();
        pthread_mutex_lock(&g_sess_lock);
        /* A clear alone cannot catch bytes on the other bus or a
         * writer just woken by the clear. Fence those out too. */
        if (!sid_cancel_connect("ABORT"))
            retire_host_writes();
        pthread_mutex_unlock(&g_sess_lock);
        if (notice_owed())
        {
            pthread_mutex_lock(&g_conn_lock);
            g_host_told = true;
            pthread_mutex_unlock(&g_conn_lock);
        }
        arq_tnc_send_disconnected();
        /* ...and what we are transmitting stops with it.  A carousel round
         * at the floor is a 27 s keydown, and it used to play out to the end:
         * on air, VE4KLM 15 Nov (JNOS "mbox reset"), PTT stayed on 20 s past
         * the ABORT and its DISCONNECTED, carrying data the session had just
         * dropped.  The modem unkeys within its tail time, the FSM sees the
         * keydown end as it would any other, and the one DISCONNECT goes out
         * after it.  A CALL being sent is cut too: the call is over.
         *
         * Not our DISCONNECT, nor our reply to the peer's: that keydown IS
         * the one that tells the peer, and nothing follows a cut one (the
         * FSM: "our DISCONNECT is out -- no more retries").  BPQ32 ABORTs
         * 30 s after a DISCONNECT that has not been answered, and at the
         * floor ours can still be on the air then (arq_fsm_keydown_tells_peer).
         * The scanner is held on PENDING until it is over (abort_hold). */
        /* ...unless the host ABORTs again while it plays out: then it stops
         * at once.  ABORT is also the stop button (a wrong frequency, a
         * complaint of interference, a keydown that looks stuck), and a
         * DISCONNECT at the floor is 26.5 s.  BPQ32 sends one ABORT. */
        {
            uint64_t now_ms = time_now_ms();
            bool again = g_abort_left_ms && now_ms - g_abort_left_ms < ABORT_AGAIN_MS;
            if (keydown_tells_peer() && !again)
            {
                g_abort_left_ms = now_ms;
                HLOGI(LOG_COMP, "ABORT: our DISCONNECT is on the air -- left to finish, it tells the peer "
                      "(ABORT again to stop it)");
            }
            else
            {
                if (again)
                    HLOGI(LOG_COMP, "ABORT again: our DISCONNECT stops now");
                g_abort_left_ms = 0;
                arq_modem_cut_tx("ABORT");
            }
        }
        ev.id = ARQ_EV_APP_DISCONNECT;
        ev.abort = true;
        break;

    case ARQ_CMD_CLIENT_DISCONNECT:
        pthread_mutex_lock(&g_sess_lock);
        sid_cancel_connect("The control client left");
        pthread_mutex_unlock(&g_sess_lock);
        wait_payload_written(msg->payload_before);
        ev.id = ARQ_EV_APP_DISCONNECT;
        break;

    case ARQ_CMD_CLIENT_CONNECT:
    {
        char call_copy[CALLSIGN_MAX_SIZE];
        bool has_callsign;
        HLOGD(LOG_COMP, "Client (re)connected");
        /* ENCRYPT OFF belongs to the client that sent it: the TCP thread
         * resets it as the client connects and leaves (tcp_interfaces.c). */
        pthread_mutex_lock(&g_conn_lock);
        has_callsign = (arq_conn.my_call_sign[0] != '\0');
        if (has_callsign)
            snprintf(call_copy, sizeof(call_copy), "%s", arq_conn.my_call_sign);
        pthread_mutex_unlock(&g_conn_lock);
        if (has_callsign)
        {
            arq_tnc_send_registered(call_copy);
            if (arq_crypto_mode() != ARQ_CRYPTO_OFF)   /* off: nothing new to the host */
                arq_tnc_send_crypto_status();
        }
        return;
    }

    case ARQ_CMD_SET_PUBLIC:
    case ARQ_CMD_NONE:
    default:
        return;
    }

    evq_enqueue(&ev, true);
}

static void *arq_cmd_bridge_worker(void *arg)
{
    arq_cmd_msg_t msg;
    (void)arg;
    while (arq_channel_bus_recv_cmd(&g_bus, &msg) == 0)
    {
        handle_cmd(&msg);
        if (msg.type == ARQ_CMD_CONNECT)
        {
            /* Keep later commands (notably cancellation of a held ID)
             * behind the dial. The TCP reader itself never waits here. */
            pthread_mutex_lock(&g_app_tx_mtx);
            while (g_running && g_connect_handled < msg.connect_id)
                pthread_cond_wait(&g_tx_changed, &g_app_tx_mtx);
            pthread_mutex_unlock(&g_app_tx_mtx);
        }
        atomic_fetch_add(&g_cmd_handled, 1);
    }
    return NULL;
}

/* ======================================================================
 * Payload bridge worker
 * ====================================================================== */

/* All writers use this lock. Never block in write_buffer with the lock
 * held: a redial must be able to release a writer on a full ring and
 * invalidate that write before it refills the ring. */
static int queue_app_bytes(const uint8_t *data, size_t len, uint64_t connect_id)
{
    if (len > APP_TX_BUF_SIZE) return -1;
    pthread_mutex_lock(&g_app_tx_mtx);
    while (g_initialized && connect_id >= g_connect_floor && connect_id > g_connect_handled)
        pthread_cond_wait(&g_tx_changed, &g_app_tx_mtx);
    pthread_mutex_lock(&g_submit_mtx);
    bool retired = tx_retired(connect_id);
    release_write(connect_id, false);
    pthread_mutex_unlock(&g_submit_mtx);
    /* Once accepted, only a session end or redial can retire the write. */
    while (g_initialized && !retired && connect_id >= g_connect_floor &&
           circular_buf_free_size(g_app_tx_buf) < len)
        pthread_cond_wait(&g_tx_changed, &g_app_tx_mtx);
    int rc = -1;
    if (g_initialized && !retired && connect_id >= g_connect_floor)
        rc = write_buffer(g_app_tx_buf, (uint8_t *)data, len);
    pthread_mutex_unlock(&g_app_tx_mtx);
    return rc;
}

/* Record accepted bytes, not a held write or a dial still waiting for
 * the event loop. A redial retires the old generation before publishing
 * the new address. Validate after the snapshot, then do I/O unlocked. */
static void record_payload(const arq_bytes_msg_t *payload, uint64_t *last_floor)
{
    char my_call[CALLSIGN_MAX_SIZE], src[CALLSIGN_MAX_SIZE], dst[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, src, dst, CALLSIGN_MAX_SIZE);
    pthread_mutex_lock(&g_submit_mtx);
    bool retired = tx_retired(payload->connect_id);
    uint64_t floor = g_connect_floor;
    pthread_mutex_unlock(&g_submit_mtx);
    if (retired)
        return;

    if (*last_floor != floor)
    {
        msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_TX);
        *last_floor = floor;
    }
    const char *peer = (dst[0] && strcmp(dst, my_call) != 0) ? dst : src;
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_TX, peer, payload->data, payload->len);
}

static void *arq_payload_bridge_worker(void *arg)
{
    uint64_t last_floor = 0;
    arq_bytes_msg_t payload;
    (void)arg;
    while (arq_channel_bus_recv_payload(&g_bus, &payload) == 0)
    {
        if (payload.len == 0 || payload.len > INT_BUFFER_SIZE ||
            queue_app_bytes(payload.data, payload.len, payload.connect_id) != 0)
        {
            atomic_fetch_add(&g_payload_written, 1);
            continue;
        }
        record_payload(&payload, &last_floor);
        atomic_fetch_add(&g_payload_written, 1);

        arq_event_t ev = { .id = ARQ_EV_APP_DATA_READY };
        evq_push(&ev);
    }
    return NULL;
}

/* ======================================================================
 * Main ARQ event loop
 * ====================================================================== */

/* Spells of listening for calls that have ended (arq_fsm_dispatch_ends_listening),
 * for the modem's MFSK call listeners (listen_spells_ended in the snapshot),
 * and those that ended with no session after them (listen_releases), for its
 * control and payload decoders.  Guarded by g_sess_lock. */
static uint32_t g_listen_spells_ended;
static uint32_t g_listen_releases;

static void count_listen_end(arq_listen_end_t end)
{
    if (end != ARQ_LISTEN_GOES_ON)
        g_listen_spells_ended++;
    if (end == ARQ_LISTEN_ENDS_RELEASED)
        g_listen_releases++;
}

/* Under g_sess_lock, in event order. A peer DISCONNECT can already be
 * in the loop's detached batch when the command worker sees CONNECTED.
 * Decide whether to discard the old bytes here, not on that snapshot. */
static void dispatch_connect(const arq_event_t *ev)
{
    bool draining = g_sess.conn_state == ARQ_CONN_CONNECTED && g_sess.teardown == ARQ_TD_DRAINING;
    bool live = g_sess.conn_state == ARQ_CONN_CALLING ||
                (g_sess.conn_state == ARQ_CONN_CONNECTED && !draining);
    if (live && !g_sid_connect[0])
    {
        /* As in the FSM, ignore a CONNECT on a live session. It must
         * neither replace the live address nor send another peer's data. */
        finish_connect(ev->connect_id, strcmp(ev->remote_call, g_sess.remote_call) != 0);
        return;
    }
    if (draining || g_sess.conn_state == ARQ_CONN_DISCONNECTING || g_sid_connect[0] ||
        (g_sess.conn_state == ARQ_CONN_DISCONNECTED && arq_fsm_notice_owed(&g_sess)))
    {
        /* The normal end callback is suppressed for a deferred redial.
         * Clear the old ring and reject old writes still on the bus. */
        pthread_mutex_lock(&g_app_tx_mtx);
        pthread_mutex_lock(&g_submit_mtx);
        g_connect_floor = ev->connect_id;
        pthread_mutex_unlock(&g_submit_mtx);
        reset_tx_locked();
        if (g_xs.state == ARQ_XS_FAILED)
            g_failed_replaced = true;
        pthread_mutex_unlock(&g_app_tx_mtx);
        HLOGI(LOG_COMP, "CONNECT during teardown: flushed previous session's TX queue");
    }
    pthread_mutex_lock(&g_conn_lock);
    snprintf(arq_conn.src_addr, CALLSIGN_MAX_SIZE, "%s", ev->local_call);
    snprintf(arq_conn.dst_addr, CALLSIGN_MAX_SIZE, "%s", ev->remote_call);
    snprintf(g_connect_src, CALLSIGN_MAX_SIZE, "%s", ev->local_call);
    g_host_told = false;
    arq_conn.session_bw = 0;
    pthread_mutex_unlock(&g_conn_lock);

    if (!sid_hold_connect(ev->remote_call))
        count_listen_end(arq_fsm_dispatch_ends_listening(&g_sess, ev));
    finish_connect(ev->connect_id, false);
}

/* While calling, the host hears a line at least every ARQ_CALL_PROGRESS_MS.
 *
 * BPQ32 closes a session idle for its IDLETIME, and a forwarding connect
 * script may set that as low as it likes ("IDLETIME 60": BBSUtilities.c
 * passes it to ChangeSessionIdletime with no floor, and the BBS does not log
 * the line).  While its port is attached and not connected, BPQ32's VARA
 * driver passes the TNC lines it does not know to the session as data
 * ("VARA} ..."), and that resets the idle timer; PTT, SN, BUSY and BUFFER it
 * takes itself (VARA.c).  Mercury's BITRATE went out only for frames on a
 * payload mode (modem.c, publish_link_bitrate), so during the fast CALLs
 * the host heard nothing: on air (KG9NI, linbpq 6.0.25.41, 2026-11-10/11) 8
 * calls were dropped 61-62 s after the last line BPQ32 had, the first MFSK
 * CALL's BITRATE 55 s in or later.  At BW500 even the floor CALLs leave 64.5
 * s between keydowns (a 27 s frame and its 37.5 s interval), and a CALL held
 * for a frame arriving (call_must_wait) adds up to 32.5 s.
 *
 * So a BITRATE line on entering CALLING and every ARQ_CALL_PROGRESS_MS after,
 * for the carrier of the CALL out last: the modem's rate for it, where it
 * has reported one (tnc_send_bitrate_progress), else the mode's net rate,
 * its payload over its airtime -- the modem never reports the control mode.
 * Once connected, BITRATE is the modem's alone again. */
#define ARQ_CALL_PROGRESS_MS 20000
static uint64_t g_call_progress_ms;   /* the last line's time; 0: none (g_sess_lock) */

/* The session is up on the air and its encryption handshake still runs: the
 * host has not been told CONNECTED (crypto_session_start).  On the floor that
 * is one more exchange, 48 s in the harness at -10 dB.  *caller: our side. */
static bool crypto_handshaking(bool *caller)
{
    if (g_sess.conn_state != ARQ_CONN_CONNECTED || g_sess.teardown != ARQ_TD_NONE ||
        arq_crypto_mode() == ARQ_CRYPTO_OFF)
        return false;
    pthread_mutex_lock(&g_app_tx_mtx);
    bool hs = g_xs.state == ARQ_XS_HANDSHAKE;
    *caller = g_neg.caller;
    pthread_mutex_unlock(&g_app_tx_mtx);
    return hs;
}

static void call_progress(uint64_t now)
{
    /* Also through the handshake of a call we placed: to its host the call
     * is still being placed. */
    bool caller = false;
    if (g_sess.conn_state != ARQ_CONN_CALLING && !(crypto_handshaking(&caller) && caller))
    {
        g_call_progress_ms = 0;
        return;
    }
    if (g_call_progress_ms && now - g_call_progress_ms < ARQ_CALL_PROGRESS_MS)
        return;
    g_call_progress_ms = now;
    int mode = g_sess.call_carrier > 0 ? g_sess.call_carrier : ARQ_CONTROL_MODE;
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    uint32_t bps = tm && tm->frame_duration_s > 0.0f
                 ? (uint32_t)(tm->payload_bytes * 8 / tm->frame_duration_s + 0.5f) : 0;
    /* The modem's speed levels (modem.c, bitrate_level_from_payload_mode),
     * and 16 for the control mode, which it never reports. */
    int geom = mercury_mode_mfsk_geom(mode);   /* a short connect frame's: its floor's */
    uint32_t level = geom == MERCURY_MODE_MFSK ? 100 : geom == MERCURY_MODE_MFSK_N32 ? 103 :
                     mode == MERCURY_MODE_MFSK_W2 ? 104 : mode == MERCURY_MODE_MFSK_W4 ? 108 :
                     mode == MERCURY_MODE_PSK3 ? 110 : 16;
    arq_tnc_send_bitrate(level, bps);
}

/* While we answer a call, PENDING again every ARQ_PENDING_HOLD_MS.
 *
 * A scanning host holds its channel for a fixed time per PENDING: BPQ32 six
 * scan intervals (VARA.c, "Time out after 6 Scanintervals"), about 60-85 s
 * on air.  We answer for as long as our ACCEPT retries last, the host's
 * RETRIES slots from the last CALL heard (RETRIES 20: 20 retry intervals,
 * about 160 s), and only a repeat of the CALL that we decode sent PENDING
 * again (#477).  On a weak path that is not enough: on air (K7EK <- KG9NI-7,
 * 30 m, 2026-11-12 20:49) K7EK decoded 2 of the caller's 13 CALLs, answered
 * the second, and BPQ32 hopped 66 s later while the caller called on for
 * another 2 minutes; also 06:23 (63 s).  Held this way, the host keeps the
 * channel exactly as long as we answer: when the ACCEPT retries run out and
 * ARQ_ACCEPT_FALLBACK_HOLD_MS has passed since our last ACCEPT, or the
 * caller's DISCONNECT ends it, the FSM's CANCELPENDING releases it.
 * Not after a LISTEN OFF we are deferring (ARQ_TD_LISTEN_OFF): the host has
 * asked for the radio back. */
#define ARQ_PENDING_HOLD_MS 20000

static void pending_hold(uint64_t now)
{
    /* ...and on into the fallback while it still holds the host (arq_fsm.h,
     * ARQ_ACCEPT_FALLBACK_HOLD_MS): the caller may have taken our last ACCEPT. */
    /* ...and through the handshake of a call we answered: the host was told
     * PENDING, and CONNECTED waits for the handshake. */
    bool caller = true;
    bool answering = g_sess.conn_state == ARQ_CONN_ACCEPTING ||
                     (g_sess.conn_state == ARQ_CONN_LISTENING && g_sess.teardown == ARQ_TD_HOLDING) ||
                     (g_pending_ms && crypto_handshaking(&caller) && !caller);
    if (!answering || g_sess.teardown == ARQ_TD_LISTEN_OFF)
        return;
    if (g_pending_ms && now - g_pending_ms < ARQ_PENDING_HOLD_MS)
        return;
    arq_tnc_send_pending();
    g_pending_ms = now;
}

/* After an ABORT, PENDING holds a scanning host on the channel until our one
 * DISCONNECT is out.
 *
 * ABORT answers the host at once (DISCONNECTED, g_host_told), and BPQ32
 * releases the port on it: LISTEN ON and SCANSTART 15 (VARA.c,
 * VARAReleaseTNC), so its scan's first hop comes about 15 s later, and the
 * hop's LISTEN OFF releases the radio.  Our DISCONNECT is never keyed over
 * the peer (abort_teardown), and at BW500 a peer's floor frame is 26 s: on
 * air (K7EK, callee, ABORT 2026-11-13 15:17:40.8, KG9NI on the air with an
 * MFSK500 frame to about 15:18:08) the hop came at 15:17:57, the DISCONNECT
 * was never sent, and KG9NI sat out its 240 s watchdog.
 *
 * A hop is refused while the port reports a connect pending (VARA.c: scan
 * permission is refused while ConnectPending, set to 6 scan intervals by
 * PENDING, cleared by CANCELPENDING or DISCONNECTED).  So, with the host
 * told and our DISCONNECT not yet out: PENDING, after the DISCONNECTED (it
 * would clear it), again every ARQ_PENDING_HOLD_MS, and CANCELPENDING once
 * the DISCONNECT has gone (its keydown over) or the teardown has ended.  The
 * FSM's ABORT bounds (ARQ_CAR_ABORT_WAIT_MS) end it: the callee's
 * out-of-turn DISCONNECT that never finds a clear channel gives up a
 * longest keydown of the caller's (30 s) and its guard after its key-by time
 * (abort_key_by, then ARQ_ABORT_HOLD_MAX holds, not counted while its own
 * keydown is on the air): about 43 s after the ABORT.  The CANCELPENDING
 * then comes with no DISCONNECT sent.  ARQ_ABORT_SCAN_HOLD_MS is only the
 * backstop.  The repeat is the answering hold's (pending_hold), the same
 * ARQ_PENDING_HOLD_MS.  Mercury already holds a scanner this way while a CQ is
 * on the air (arq_notify_cq_tx_started).  A plain DISCONNECT needs none:
 * its DISCONNECTED comes when the session has closed (#493). */
#define ARQ_ABORT_SCAN_HOLD_MS 60000
static uint64_t g_abort_hold_ms;   /* the hold's first PENDING; 0: none (g_sess_lock) */
static uint64_t g_abort_hold_last; /* its last PENDING */
static bool     g_abort_hold_done; /* this teardown has had its hold */

/* While a callee's session end lingers (arq_fsm.c, ARQ_TD_LINGER: our
 * DISCONNECT went unanswered, and LISTENING keeps the seed ARQ_LINGER_MS for
 * the caller's polls), PENDING holds a scanning host on the channel, as
 * abort_hold does until the DISCONNECT is out, and CANCELPENDING lets it go
 * when the linger ends.  Without it the linger listened on a channel the host
 * had left: on air (K7EK, callee, ABORT 2026-11-27 02:44:57Z) BPQ32 hopped
 * 2.5 s after the session ended, its LISTEN OFF ended the linger, and KG9NI,
 * which had missed the DISCONNECT, polled for 4 min; K7EK heard two of its
 * polls, on visits to the channel.  The cost is the host's scan for at most
 * ARQ_LINGER_MS, after a session whose end the caller did not hear.  After
 * an ABORT the hold carries on from the ABORT's (abort_hold_to_linger).  A
 * DISCONNECT of ours still on the air keeps the linger, and so the hold, on
 * (arq_fsm.c, TIMER_RETRY).  On the event loop under g_sess_lock, as
 * abort_hold. */
static uint64_t g_linger_hold_ms;   /* the hold's first PENDING; 0: none */
static uint64_t g_linger_hold_last; /* its last PENDING */
static uint64_t g_arrival_ms;       /* arrival_hold's, below */
static _Atomic uint64_t g_call_seen_ms;
#define ARQ_ARRIVAL_STALE_MS 750

/* Owed through the linger, and from where an ABORT's hold handed over to it
 * (abort_hold_to_linger) to the linger's start: the callee's DISCONNECT is
 * out, unanswered so far. */
static bool linger_hold_owed(void)
{
    return (g_sess.conn_state == ARQ_CONN_LISTENING && g_sess.teardown == ARQ_TD_LINGER) ||
           (g_linger_hold_ms && arq_fsm_lingers_next(&g_sess));
}

/* The hold is over because a call's PENDING takes its place. */
static void linger_hold_drop(void) { g_linger_hold_ms = 0; }

static void linger_hold(uint64_t now)
{
    if (!linger_hold_owed())
    {
        if (!g_linger_hold_ms)
            return;
        /* A frame arriving -- a CALL, maybe -- holds the host on its own
         * (arrival_hold, after this in the pass): a CANCELPENDING now would
         * release a scanner in the middle of it. */
        uint64_t seen = atomic_load(&g_call_seen_ms);
        if (g_arrival_ms || (seen && now - seen < ARQ_ARRIVAL_STALE_MS))
            HLOGI(LOG_COMP, "The linger is over: the scanner stays held for the frame arriving (%llu s held)",
                  (unsigned long long)((now - g_linger_hold_ms) / 1000));
        else if (sid_hold_take(g_linger_hold_ms, g_linger_hold_last, "The linger is over"))
            ;
        else
        {
            arq_tnc_send_cancelpending();
            HLOGI(LOG_COMP, "The linger is over: the scanner released (%llu s held)",
                  (unsigned long long)((now - g_linger_hold_ms) / 1000));
        }
        g_linger_hold_ms = 0;
        return;
    }
    if (!g_linger_hold_ms)
    {
        /* In the pass that ended the session, after its notice: a
         * DISCONNECTED clears a pending connect at the host, so this PENDING
         * comes last. */
        g_linger_hold_ms = now;
        HLOGI(LOG_COMP, "Holding a scanning host while %s may still poll (PENDING)", g_sess.remote_call);
    }
    else if (now - g_linger_hold_last < ARQ_PENDING_HOLD_MS)
        return;
    arq_tnc_send_pending();
    g_linger_hold_last = now;
}

/* CANCELPENDING for a hold in progress.  From abort_hold once the hold is no
 * longer owed (after the event loop's pass), and earlier where a new call
 * may follow in the same pass: cb_notify_disconnected, as the ABORTed
 * session ends, and cb_notify_pending, before a new call's PENDING.  A
 * CANCELPENDING after that PENDING would cancel it and release a scanner in
 * the middle of the answer.  The FSM answers a CALL in the pass that ended
 * the teardown: fsm_disconnecting's RX_CALL ends the session and dispatches
 * the CALL in one go, and enter_idle_after_call enters LISTENING at once, so
 * a CALL later in the same batch is taken too.  All on the event loop, under
 * g_sess_lock. */
static void abort_hold_release(uint64_t now)
{
    if (!g_abort_hold_ms)
        return;
    if (sid_hold_take(g_abort_hold_ms, g_abort_hold_last, "ABORT: our DISCONNECT is out"))
    {
        g_abort_hold_ms = 0;
        return;
    }
    arq_tnc_send_cancelpending();
    HLOGI(LOG_COMP, "ABORT: the scanner released (%llu s held)",
          (unsigned long long)((now - g_abort_hold_ms) / 1000));
    g_abort_hold_ms = 0;
}

/* The ABORTed session ends into a linger: its hold is the linger's now,
 * the PENDING it last said still running. */
static void abort_hold_to_linger(uint64_t now)
{
    if (!g_abort_hold_ms)
        return;
    HLOGI(LOG_COMP, "ABORT: the scanner stays held for the linger (%llu s so far)",
          (unsigned long long)((now - g_abort_hold_ms) / 1000));
    g_linger_hold_ms   = g_abort_hold_ms;
    g_linger_hold_last = g_abort_hold_last;
    g_abort_hold_ms    = 0;
}

static void abort_hold(uint64_t now)
{
    pthread_mutex_lock(&g_conn_lock);
    bool told = g_host_told;
    pthread_mutex_unlock(&g_conn_lock);
    bool owed = told && g_sess.conn_state == ARQ_CONN_DISCONNECTING && !arq_td_out(&g_sess);
    if (owed && g_abort_hold_ms && now - g_abort_hold_ms >= ARQ_ABORT_SCAN_HOLD_MS)
    {
        /* Not reached while the FSM's ABORT bounds hold (~30 s). */
        HLOGW(LOG_COMP, "ABORT: the hold reached its %d s backstop with the teardown still on",
              ARQ_ABORT_SCAN_HOLD_MS / 1000);
        owed = false;
    }
    if (!owed)
    {
        /* The callee's DISCONNECT is out: a session that ends into a linger
         * keeps the host held from here (linger_hold). */
        if (arq_fsm_lingers_next(&g_sess))
            abort_hold_to_linger(now);
        else
            abort_hold_release(now);
        if (!told || g_sess.conn_state != ARQ_CONN_DISCONNECTING)
            g_abort_hold_done = false;   /* a new teardown may hold again */
        return;
    }
    if (g_abort_hold_ms && now - g_abort_hold_last < ARQ_PENDING_HOLD_MS)
        return;
    if (!g_abort_hold_ms)
    {
        if (g_abort_hold_done)
            return;
        g_abort_hold_done = true;
        g_abort_hold_ms = now;
        HLOGI(LOG_COMP, "ABORT: holding a scanning host on the channel until our DISCONNECT is out (PENDING)");
    }
    arq_tnc_send_pending();
    g_abort_hold_last = now;
}

/* A CALL on its way: PENDING as soon as a decoder has locked onto a frame,
 * not when the CALL has decoded.
 *
 * A scanning host leaves the channel on its own schedule -- RMS Trimode stays
 * on a frequency for 4 s and is deaf for 0.5 s while it changes -- and it
 * stops only on PENDING, which it takes for "a connect request has been
 * detected".  Ours came when the CALL had decoded: a 3.74 s frame (13.5 s on
 * the MFSK floor) that falls whole inside one 4 s stay on about one visit in
 * twenty-five (#527).  A decoder's lock comes about a second into the frame
 * (the modem keeps it: modem_rx_frame_in_flight), so a stay that catches the
 * frame's start holds the channel for the rest of it.
 *
 * So, while LISTENING and not keyed: PENDING when a lock begins, again every
 * ARQ_PENDING_HOLD_MS while it lasts (a floor frame at BW500 is 27 s), and
 * CANCELPENDING once it is gone and the FSM has not taken a CALL out of it.
 * That last wait is ARQ_ARRIVAL_GRACE_MS: a CALL for us decodes as the lock
 * ends and the FSM answers it a pass later, with the PENDING of the call
 * (cb_notify_pending), and a CANCELPENDING in between would let the host go.
 * A frame that is not a CALL for us -- another session's, a station calling
 * someone else -- holds the host for its length and the grace, no more; one
 * we answer without a session, until our answer is out and the grace after it.
 * A lock that outlasts any frame (ARQ_ARRIVAL_MAX_MS) is noise: released, and
 * not held again until it has gone.
 *
 * No state beyond these statics: nothing is added to the session, and the
 * hold is a function of the lock, the connection state and the clock. */
#define ARQ_ARRIVAL_GRACE_MS 2000
#define ARQ_ARRIVAL_MAX_MS   45000
/* The modem says so on every pass of its loop in which a decoder was locked,
 * and a pass in which the decoder published nothing says nothing: a lock that
 * was seen within ARQ_ARRIVAL_STALE_MS is still there.  The loop passes every
 * 20 ms (RX_DECODE_CHUNK_SAMPLES); an RX loop stalled for longer than this and
 * the grace together (2.75 s) reads as a lock gone, and the host is released
 * while the CALL may still be on the air -- as such a stall loses that CALL's
 * audio anyway. */
/* ARQ_ARRIVAL_STALE_MS, g_call_seen_ms (the last time a CALL decoder was
 * locked; 0: never) and g_arrival_ms (the hold's first PENDING; 0: none,
 * g_sess_lock) are defined above, for linger_hold. */
static uint64_t        g_arrival_last_ms;  /* its last PENDING */
static uint64_t        g_arrival_gone_ms;  /* when the lock was first seen gone; 0: it is there */
static bool            g_arrival_noise;    /* the lock outlasted any frame: not held again until gone */
/* Who sent the CALL for another station decoded during this hold, for the log
 * line that ends it; empty: none. */
static char            g_arrival_caller[CALLSIGN_MAX_SIZE];

/* On the event loop under g_sess_lock, as arrival_hold.  Only during a hold:
 * a CALL heard outside one (the 500 Hz MFSK's) must not name a later one. */
static void arrival_note_rival(const arq_event_t *ev)
{
    if (g_arrival_ms && ev->id == ARQ_EV_RX_RIVAL && !ev->rival_accept && ev->remote_call[0])
        snprintf(g_arrival_caller, sizeof(g_arrival_caller), "%s", ev->remote_call);
}

void arq_note_call_in_flight(void)
{
    uint64_t now = time_now_ms();
    uint64_t was = atomic_exchange(&g_call_seen_ms, now);
    if (!was || now - was >= ARQ_ARRIVAL_STALE_MS)
    {
        /* Wake the event loop: its timeout is 500 ms and the host's stay is 4 s. */
        pthread_mutex_lock(&g_evq_lock);
        pthread_cond_signal(&g_evq_cond);
        pthread_mutex_unlock(&g_evq_lock);
    }
}

static void arrival_hold(uint64_t now)
{
    uint64_t seen = atomic_load(&g_call_seen_ms);
    bool on = seen && now - seen < ARQ_ARRIVAL_STALE_MS;
    /* Not while the ACCEPT fallback holds the host (ARQ_TD_HOLDING):
     * its PENDING repeats already, and a lock on a poll of the caller's that
     * does not decode would end in a CANCELPENDING here, letting a scanner
     * hop before the late connect the hold is for. */
    bool idle = g_sess.conn_state == ARQ_CONN_LISTENING && !g_sess.tx_active &&
                g_sess.teardown != ARQ_TD_HOLDING;

    if (!on)
        g_arrival_noise = false;
    if (!idle)
    {
        /* Keyed while LISTENING: the frame that held the host is being
         * answered (a caller's repeated DISCONNECT, a stale ACCEPT).  The hold
         * goes on to the answer's end, and the grace after it: dropped here,
         * its CANCELPENDING never came.  The bound is for a TX_COMPLETE that
         * never does. */
        if (g_arrival_ms && g_sess.conn_state == ARQ_CONN_LISTENING && g_sess.teardown != ARQ_TD_HOLDING)
        {
            g_arrival_gone_ms = 0;
            if (now - g_arrival_ms < 2 * ARQ_ARRIVAL_MAX_MS)
            {
                if (now - g_arrival_last_ms >= ARQ_PENDING_HOLD_MS)
                {
                    arq_tnc_send_pending();
                    g_arrival_last_ms = now;
                }
                return;
            }
            arq_tnc_send_cancelpending();
            HLOGW(LOG_COMP, "Keyed for longer than any answer: the scanner released");
        }
        /* A session has taken over (its own notices follow), or the host has
         * asked for the radio back: nothing of this hold left to say. */
        g_arrival_ms = g_arrival_gone_ms = 0;
        return;
    }
    if (on)
    {
        g_arrival_gone_ms = 0;
        if (g_arrival_noise)
            return;
        if (!g_arrival_ms)
        {
            arq_tnc_send_pending();
            g_arrival_ms = g_arrival_last_ms = now;
            g_arrival_caller[0] = 0;
            HLOGI(LOG_COMP, "A CALL is arriving: holding a scanning host (PENDING)");
        }
        else if (now - g_arrival_ms >= ARQ_ARRIVAL_MAX_MS)
        {
            arq_tnc_send_cancelpending();
            HLOGI(LOG_COMP, "A lock that outlasts any frame: noise, the scanner released");
            g_arrival_ms = 0;
            g_arrival_noise = true;
        }
        else if (now - g_arrival_last_ms >= ARQ_PENDING_HOLD_MS)
        {
            arq_tnc_send_pending();
            g_arrival_last_ms = now;
        }
        return;
    }
    if (!g_arrival_ms)
        return;
    if (!g_arrival_gone_ms)
        g_arrival_gone_ms = now;
    if (now - g_arrival_gone_ms >= ARQ_ARRIVAL_GRACE_MS)
    {
        if (!g_linger_hold_ms && !g_sid_hold_ms)   /* the linger's or the ID's hold goes on */
            arq_tnc_send_cancelpending();
        /* "To answer": a CALL for us that we refuse (arq:answer_bw500 off,
         * another protocol version) ends here too. */
        if (g_arrival_caller[0])
            HLOGI(LOG_COMP, "The CALL was from %s to another station: the scanner released (%llu s held)",
                  g_arrival_caller, (unsigned long long)((now - g_arrival_ms) / 1000));
        else
            HLOGI(LOG_COMP, "No CALL to answer was decoded: the scanner released (%llu s held)",
                  (unsigned long long)((now - g_arrival_ms) / 1000));
        g_arrival_ms = g_arrival_gone_ms = 0;
    }
}

/* ======================================================================
 * Station ID (#754, datalink_arq/STATION-ID-PLAN.md, step 2)
 *
 * The ID is its own keydown, sent only when this station has no session
 * (arq_fsm_finished): nothing in the ARQ, its frames, slots or timers
 * changes for it (Rafael, #791).  One goes before a call of ours, the host's
 * CONNECT held here until it is out, and one after a session that reached
 * CONNECTED, once its ARQ has finished.  station_id.h has the waits;
 * specs/teardown/IdIdle.tla is the rule this follows, EndId.tla the waits.
 *
 *  - A CONNECT is held when the station has no session, or is ending one (a
 *    drain, the DISCONNECT exchange, a reply owed, a linger): the teardown
 *    runs to its end as if no CONNECT had come, and the FSM gets the CONNECT
 *    once the ID is out or dropped.  So one ID ends the last session and
 *    starts the new call, and none is carried past a call of ours.  The old
 *    session's DISCONNECTED is left out meanwhile (cb_notify_disconnected).
 *  - A CONNECT while we answer another station's CALL ends that answer at
 *    once, through the host's hang-up path (APP_DISCONNECT): it waits for no
 *    caller.  Then the ID, then the call.
 *  - A CALL answered drops an ID owed from the last session (sid_answered):
 *    the one owed at the end of the new session covers it.
 *  - From a session's end the host is held on PENDING until the ID is out or
 *    dropped (sid_hold), as a linger holds it; a linger's or an ABORT's hold
 *    hands over to it with no CANCELPENDING in between.
 *  - Never keyed over a signal; dropped, with a log line, after 10 s owed
 *    before a call and 60 s after a session.
 *
 * With the ID off nothing here acts: CONNECTs go to the FSM as before.
 * ====================================================================== */

/* The 5 s of quiet before the ID is the CALL decode wait: an MFSK CALL
 * decodes up to 4.5 s after its end, and an ID keyed sooner would be on the
 * air as that session begins (Rafael, #791). */
_Static_assert(STATION_ID_QUIET_MS == ARQ_CALL_DECODE_WAIT_MS,
               "the station ID's quiet must be ARQ_CALL_DECODE_WAIT_MS");

/* A keydown whose end the modem never reported: the call held behind it
 * goes anyway.  The ID is 3.7 s on DATAC16 and 27 s at most on the MFSK
 * floor, behind at most a keydown of anything else queued. */
#define ARQ_SID_AIR_BACKSTOP_MS 90000

void arq_station_id_configure(int mode)
{
    if (mode < STATION_ID_DISABLED || mode > STATION_ID_ALWAYS_ON)
        mode = STATION_ID_MODE_DEFAULT;
    atomic_store(&g_sid_mode, mode);
}

void arq_station_id_host(bool cwid_on)
{
    atomic_store(&g_sid_host_on, cwid_on);
}

/* The ID is on (the setting and the host's CWID) and MYCALL fits it: the
 * frame built into `frame` and the callsign into `call` when not NULL.  A
 * MYCALL of 14 or 15 characters does not fit: no ID, and with `log` a line
 * that says why, once. */
static bool sid_on(uint8_t *frame, char call_out[CALLSIGN_MAX_SIZE], bool log)
{
    if (!station_id_mode_on((station_id_mode_t)atomic_load(&g_sid_mode),
                            atomic_load(&g_sid_host_on)))
        return false;
    char call[CALLSIGN_MAX_SIZE];
    pthread_mutex_lock(&g_conn_lock);
    snprintf(call, sizeof(call), "%s", arq_conn.my_call_sign);
    pthread_mutex_unlock(&g_conn_lock);
    uint8_t f[STATION_ID_LEN];
    if (station_id_build(f, call) < 0)
    {
        if (log && !atomic_exchange(&g_sid_warned, true))
            HLOGW(LOG_COMP, "Station ID not sent: MYCALL '%s' does not fit it "
                  "(1 to %d characters, A-Z 0-9 - /)", call, STATION_ID_CALL_MAX);
        return false;
    }
    if (log)
        atomic_store(&g_sid_warned, false);
    if (frame)
        memcpy(frame, f, STATION_ID_LEN);
    if (call_out)
        snprintf(call_out, CALLSIGN_MAX_SIZE, "%s", call);
    return true;
}

bool arq_station_id_query(void)
{
    return sid_on(NULL, NULL, false);
}

static void sid_session_started(bool callee)
{
    g_sid_session = true;
    g_sid_callee  = callee;
    /* Never carried into a session (IdIdle, NoCarry): a CALL answered
     * dropped it already (sid_answered), and our own call waited for it. */
    if (g_sid.owed != STATION_ID_OWED_NONE)
    {
        HLOGI(LOG_COMP, "Station ID dropped: a session has begun");
        g_sid.owed = STATION_ID_OWED_NONE;
    }
}

static void sid_session_ended(void)
{
    if (!g_sid_session)
        return;
    g_sid_session = false;
    if (!sid_on(NULL, NULL, true))
        return;
    station_id_owe_end(&g_sid, g_sid_callee, time_now_ms());
    HLOGI(LOG_COMP, "Station ID owed: once the session's ARQ has finished, %d s and a quiet channel",
          (g_sid_callee ? STATION_ID_CALLEE_WAIT_MS : STATION_ID_CALLER_WAIT_MS) / 1000);
}

/* The FSM has taken a CALL (cb_notify_pending).  With a CONNECT held the
 * answer is ended at once (sid_tick) and the ID still goes before the call;
 * otherwise an ID owed from the last session is dropped, and its hold is the
 * call's PENDING's now (no CANCELPENDING). */
static void sid_answered(const char *remote_call)
{
    if (g_sid_connect[0])
        return;
    if (g_sid.owed == STATION_ID_OWED_END)
    {
        station_id_unowe(&g_sid, STATION_ID_OWED_END);
        HLOGI(LOG_COMP, "Station ID dropped: a CALL from %s is answered first, and the ID at "
              "the end of that session stands for it", remote_call ? remote_call : "?");
    }
    g_sid_hold_ms = 0;
}

/* The host is to stay held for the ID: one owed after a session or on the
 * air, or a hold handed over before the session's end (an ABORT's).  Not
 * while the host waits on its own CONNECT. */
static bool sid_hold_owed(void)
{
    if (g_sid_connect[0])
        return false;
    return g_sid.owed == STATION_ID_OWED_END || (g_sid.on_air && g_sid_keyed_end) ||
           (g_sid_session && g_sid_hold_ms);
}

/* A linger's or an ABORT's hold is over: the station ID's carries on from
 * it, with no CANCELPENDING, if an ID is owed or will be. */
static bool sid_hold_take(uint64_t first, uint64_t last, const char *from)
{
    if (g_sid_connect[0])
        return false;
    bool owed = g_sid.owed == STATION_ID_OWED_END || (g_sid.on_air && g_sid_keyed_end) ||
                (g_sid_session && sid_on(NULL, NULL, false));
    if (!owed)
        return false;
    if (!g_sid_hold_ms)
    {
        g_sid_hold_ms   = first;
        g_sid_hold_last = last;
    }
    HLOGI(LOG_COMP, "%s: the scanner stays held for the station ID", from);
    return true;
}

static void sid_hold(uint64_t now)
{
    if (!sid_hold_owed())
    {
        if (!g_sid_hold_ms)
            return;
        uint64_t seen = atomic_load(&g_call_seen_ms);
        if (g_arrival_ms || (seen && now - seen < ARQ_ARRIVAL_STALE_MS))
            HLOGI(LOG_COMP, "The station ID is done: the scanner stays held for the frame arriving (%llu s held)",
                  (unsigned long long)((now - g_sid_hold_ms) / 1000));
        else
        {
            arq_tnc_send_cancelpending();
            HLOGI(LOG_COMP, "The station ID is done: the scanner released (%llu s held)",
                  (unsigned long long)((now - g_sid_hold_ms) / 1000));
        }
        g_sid_hold_ms = 0;
        return;
    }
    if (g_linger_hold_ms || g_abort_hold_ms)
        return;                          /* theirs goes on, and hands over */
    if (!g_sid_hold_ms)
    {
        /* In the pass that ended the session, after its DISCONNECTED, which
         * clears a pending connect at the host. */
        g_sid_hold_ms = now;
        HLOGI(LOG_COMP, "Holding a scanning host for the station ID (PENDING)");
    }
    else if (now - g_sid_hold_last < ARQ_PENDING_HOLD_MS)
        return;
    arq_tnc_send_pending();
    g_sid_hold_last = now;
}

/* Answering another station's CALL: ACCEPTING, or the ACCEPT fallback
 * after it. */
static bool sid_answering(void)
{
    return g_sess.conn_state == ARQ_CONN_ACCEPTING ||
           (g_sess.conn_state == ARQ_CONN_LISTENING && g_sess.accept_fallback && g_sess.crc_seed);
}

/* The host's CONNECT: held behind the ID (true), or for the FSM as before.
 * Under g_sess_lock, on the event loop. */
static bool sid_hold_connect(const char *call)
{
    /* A session that is not ending: the FSM's, as before (ignored). */
    bool live = g_sess.conn_state == ARQ_CONN_CALLING ||
                (g_sess.conn_state == ARQ_CONN_CONNECTED && g_sess.teardown != ARQ_TD_DRAINING);
    if (live && !g_sid_connect[0])
        return false;
    if (!sid_on(NULL, NULL, true))
    {
        if (!g_sid_connect[0])
        {
            /* Switched off since a session ended: its ID is not sent. */
            if (g_sid.owed == STATION_ID_OWED_END)
            {
                station_id_unowe(&g_sid, STATION_ID_OWED_END);
                HLOGI(LOG_COMP, "Station ID dropped: it is off, and the host calls");
            }
            return false;
        }
        /* switched off while one was held: this one goes as the held one
         * will, once the station has no session */
    }
    bool added = station_id_owe_call(&g_sid, time_now_ms());
    snprintf(g_sid_connect, sizeof(g_sid_connect), "%s", call);
    atomic_store(&g_sid_holding, true);
    HLOGI(LOG_COMP, "CONNECT to %s held: %s first", call,
          added ? "the station ID" :
          g_sid.on_air ? "the station ID on the air" : "the station ID owed from the last session");
    return true;
}

/* The host hangs up before its held CONNECT has gone: the call is off, and
 * so is the ID owed for it, if not yet keyed.  Under g_sess_lock. */
static bool sid_cancel_connect(const char *why)
{
    if (!g_sid_connect[0])
        return false;
    HLOGI(LOG_COMP, "%s: the CONNECT to %s held for the station ID is cancelled", why, g_sid_connect);
    /* No FSM session may ever have existed for this CONNECT. Retire
     * its ring, held and in-transit bytes before releasing the hold. */
    retire_host_writes();
    g_sid_connect[0] = '\0';
    atomic_store(&g_sid_holding, false);
    station_id_unowe(&g_sid, STATION_ID_OWED_CALL);
    return true;
}

static void sid_key(uint64_t now, station_id_owed_t was)
{
    uint8_t frame[STATION_ID_LEN];
    if (!sid_on(frame, g_sid_call, true))
    {
        station_id_aired(&g_sid);
        HLOGI(LOG_COMP, "Station ID not sent: it was switched off");
        return;
    }
    int mode = ARQ_TX_MFSK_ONLY ? arq_floor_mode(normalize_bandwidth_hz(arq_get_bw()))
                                : ARQ_CONTROL_MODE;
    g_sid_keyed_ms  = now;
    g_sid_keyed_end = was == STATION_ID_OWED_END;
    HLOGI(LOG_COMP, "Station ID %s: keying CALL=%s",
          g_sid_keyed_end ? "after the session" : "before the call", g_sid_call);
    cb_send_tx_frame(PACKET_TYPE_STATION, mode, STATION_ID_LEN, frame, 0);
}

/* A CONNECT held while we answer another station's CALL ends the answer at
 * once (Rafael, #791), through the host's hang-up path, whose DISCONNECTED
 * is left out (cb_notify_disconnected).  Right after the pass's events, so
 * the answer's timers never fire: no ACCEPT is keyed for it. */
static void sid_end_answer(void)
{
    if (!g_sid_connect[0] || !sid_answering())
        return;
    HLOGI(LOG_COMP, "CONNECT to %s held: the answer to %s ends", g_sid_connect, g_sess.remote_call);
    arq_event_t ev = { .id = ARQ_EV_APP_DISCONNECT };
    count_listen_end(arq_fsm_dispatch_ends_listening(&g_sess, &ev));
}

static void sid_tick(uint64_t now)
{
    if (g_sid.on_air && now - g_sid_keyed_ms >= ARQ_SID_AIR_BACKSTOP_MS)
    {
        HLOGW(LOG_COMP, "Station ID: its keydown's end never came, %d s on", ARQ_SID_AIR_BACKSTOP_MS / 1000);
        station_id_aired(&g_sid);
    }
    /* A session whose end the host was never told (the FSM's own deferred
     * CONNECT): it is over once the ARQ is. */
    if (g_sid_session && arq_fsm_finished(&g_sess))
        sid_session_ended();
    bool idle = arq_fsm_finished(&g_sess);
    bool sensed = g_sess.tx_active || arq_fsm_channel_keyed(&g_sess) != 0;
    station_id_owed_t was = g_sid.owed;
    switch (station_id_step(&g_sid, now, idle, sensed))
    {
    case STATION_ID_KEY:
        sid_key(now, was);
        break;
    case STATION_ID_DROP:
        HLOGI(LOG_COMP, "Station ID dropped: the channel stayed busy for %d s %s",
              (was == STATION_ID_OWED_END ? STATION_ID_END_DROP_MS : STATION_ID_CALL_DROP_MS) / 1000,
              was == STATION_ID_OWED_END ? "after the session" : "before the call");
        break;
    default:
        break;
    }

    /* The ID is out or dropped: the CONNECT goes to the FSM, which calls. */
    if (g_sid_connect[0] && idle && station_id_clear(&g_sid) && !g_sess.tx_active)
    {
        arq_event_t ev = { .id = ARQ_EV_APP_CONNECT };
        snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", g_sid_connect);
        g_sid_connect[0] = '\0';
        atomic_store(&g_sid_holding, false);
        HLOGI(LOG_COMP, "Placing the call to %s", ev.remote_call);
        count_listen_end(arq_fsm_dispatch_ends_listening(&g_sess, &ev));
    }
}

void arq_notify_station_id_sent(bool sent)
{
    pthread_mutex_lock(&g_sess_lock);
    station_id_aired(&g_sid);
    if (sent)
    {
        HLOGI(LOG_COMP, "Station ID sent: CALL=%s", g_sid_call);
        /* To a host that has asked for the ID (CWID ON): a new line, which a
         * host that never did need not know.  Under the lock, so it goes
         * before the CANCELPENDING the event loop sends once the ID is out. */
        if (atomic_load(&g_sid_host_on))
            arq_tnc_send_idsent(g_sid_call);
    }
    else
        HLOGW(LOG_COMP, "Station ID not sent: the modem did not key it");
    pthread_mutex_unlock(&g_sess_lock);
    arq_notify_virtual_time();   /* wake the event loop: a CONNECT may wait */
}

void arq_station_id_heard(const char *call, float snr)
{
    if (!call || !call[0])
        return;
    HLOGI(LOG_COMP, "Station ID heard: CALL=%s (%.1f dB)", call, snr);
    if (atomic_load(&g_sid_host_on))
        arq_tnc_send_idheard(call, (int)lroundf(snr));
}

/* A detached event, in queue order. Under g_sess_lock. */
static void dispatch_queued(const arq_event_t *ev)
{
    arrival_note_rival(ev);
    if (ev->id == ARQ_EV_APP_STOP_LISTEN)
        sid_release_for_listen_off();
    if (ev->id == ARQ_EV_APP_CONNECT)
        dispatch_connect(ev);
    else
        count_listen_end(arq_fsm_dispatch_ends_listening(&g_sess, ev));
}

static void *arq_event_loop_worker(void *arg)
{
    (void)arg;
    HLOGI(LOG_COMP, "Event loop started");

    while (g_running)
    {
        uint64_t now   = time_now_ms();
        pthread_mutex_lock(&g_sess_lock);
        int timeout_ms = arq_fsm_timeout_ms(&g_sess, now);
        pthread_mutex_unlock(&g_sess_lock);
        if (timeout_ms > 500 || timeout_ms < 0)
            timeout_ms = 500;

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += timeout_ms / 1000;
        ts.tv_nsec += (timeout_ms % 1000) * 1000000LL;
        if (ts.tv_nsec >= 1000000000LL) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000LL;
        }

        pthread_mutex_lock(&g_evq_lock);
        if (g_evq_count == 0)
            pthread_cond_timedwait(&g_evq_cond, &g_evq_lock, &ts);

        arq_event_t events[ARQ_EV_QUEUE_CAP];
        size_t n = 0;
        arq_event_t ev;
        while (evq_pop_locked(&ev) && n < ARQ_EV_QUEUE_CAP)
            events[n++] = ev;
        pthread_cond_signal(&g_evq_room);
        pthread_mutex_unlock(&g_evq_lock);

        pthread_mutex_lock(&g_sess_lock);
        for (size_t i = 0; i < n; i++)
            dispatch_queued(&events[i]);
        sid_end_answer();

        /* Fire deadline */
        now = time_now_ms();
        if (g_sess.deadline_ms != UINT64_MAX && now >= g_sess.deadline_ms)
        {
            g_sess.deadline_ms = UINT64_MAX;
            arq_event_t tev = { .id = g_sess.deadline_event };
            count_listen_end(arq_fsm_dispatch_ends_listening(&g_sess, &tev));
        }
        call_progress(now);
        pending_hold(now);
        abort_hold(now);
        linger_hold(now);
        sid_end_answer();   /* an answer the deadline began */
        sid_tick(now);
        sid_hold(now);
        rx_abort_tick();
        arrival_hold(now);
        pthread_mutex_unlock(&g_sess_lock);
    }

    HLOGI(LOG_COMP, "Event loop stopped");
    return NULL;
}

/* ======================================================================
 * Incoming frame handling (called from modem.c worker)
 * ====================================================================== */

/* Use the frame the decoder checked. The current modem seed may
 * already be a later call's, even before we enqueue the event. */
static void enqueue_round(arq_event_t *ev, const uint8_t *frame, size_t size)
{
    if (!frame || size <= 2 || size - 2 > sizeof(ev->payload))
        return;
    ev->payload_len = size - 2;
    memcpy(ev->payload, frame, ev->payload_len);
    uint16_t wire = (uint16_t)((frame[size - 2] << 8) | frame[size - 1]);
    ev->rx_frame_seed = wire ^ freedv_gen_crc16(ev->payload, (int)ev->payload_len);
    if (!ev->rx_frame_seed)
        return;
    ARQ_TRACE(ARQ_TR_RX_FRAME, 0xCA, (uint8_t)(ev->from_control ? 1 : 0), (uint16_t)ev->payload_len);
    evq_push(ev);
}

/* A frame that passed the session's seeded CRC: the carousel data plane's. */
void arq_handle_carousel_frame(const uint8_t *data, size_t frame_size, int mode,
                               bool from_control, float rx_snr, uint32_t age_ms, float fade_db)
{
    arq_event_t ev = {0};
    ev.id           = ARQ_EV_RX_CAROUSEL;
    ev.mode         = mode;
    ev.from_control = from_control;
    ev.rx_snr       = rx_snr;
    ev.rx_age_ms    = age_ms;
    ev.rx_fade_db   = fade_db;
    enqueue_round(&ev, data, frame_size);
}

/* Dump a connect frame's raw bytes at TRACE level.  A CALL/ACCEPT control
 * frame is ARQ_CONTROL_FRAME_SIZE bytes (the two CRC bytes have already been
 * stripped by the caller), so a fixed 3-chars-per-byte buffer is plenty. */
static void log_connect_frame_hex(const char *kind, const uint8_t *data, size_t len)
{
    char buf[3 * ARQ_CONTROL_FRAME_SIZE + 1];
    size_t off = 0;

    if (len > ARQ_CONTROL_FRAME_SIZE)
        len = ARQ_CONTROL_FRAME_SIZE;
    for (size_t i = 0; i < len; i++)
        off += (size_t)snprintf(buf + off, sizeof(buf) - off,
                                "%s%02x", i ? " " : "", data[i]);
    HLOGTR(LOG_COMP, "%s frame bytes: %s", kind, buf);
}

bool arq_handle_incoming_connect_frame(uint8_t *data, size_t frame_size, float rx_snr, int mode,
                                       uint32_t age_ms)
{
    if (!data || frame_size < 2) return false;
    /* arq:short_connect off: a short connect frame is neither answered nor
     * taken for an answer, whatever decoder it came from. */
    if (mercury_mode_is_mfsk_sc(mode) && !atomic_load(&arq_short_connect)) return false;

    bool is_accept = (data[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_ACCEPT_FLAG) != 0;
    uint8_t session_id = 0;
    char caller[CALLSIGN_MAX_SIZE] = {0};
    arq_accept_t acc;
    int bw_hz = 0;
    bool tx_mfsk = false;
    int rc;

    if (!arq_protocol_connect_version_ok(data, frame_size))
        rc = -2;   /* another protocol version: below, once we know it is for us */
    else if (!arq_protocol_connect_compatible(data))
        rc = -3;   /* an older 2.x minor: likewise */
    else if (is_accept)
    {
        rc = arq_protocol_parse_accept(data, frame_size, &acc);
        session_id = acc.session_id;
        bw_hz = acc.bw_hz;
        tx_mfsk = acc.tx_mfsk;
    }
    else
        rc = arq_protocol_parse_call(data, frame_size, &session_id, caller, &bw_hz, &tx_mfsk);

    /* CALL/ACCEPT do not pass through arq_handle_incoming_frame, so without
     * this the connect exchange is invisible to the trace -- which is exactly
     * the exchange whose reliability decides whether a link comes up. */
    ARQ_TRACE(ARQ_TR_RX_FRAME, is_accept ? 2 : 1, (uint8_t)(rc < 0 ? 0xff : 0),
              (uint16_t)frame_size);
    log_connect_frame_hex(is_accept ? "ACCEPT" : "CALL", data, frame_size);

    if (rc == -1)
    {
        HLOGD(LOG_COMP, "CALL/ACCEPT parse failed");
        return false;
    }

    /* Copy callsigns out under g_conn_lock, compare CRCs unlocked */
    char my_call[CALLSIGN_MAX_SIZE];
    char sec[CALLSIGN_MAX_SECONDARY][CALLSIGN_MAX_SIZE];
    int  sec_count;
    pthread_mutex_lock(&g_conn_lock);
    snprintf(my_call, sizeof(my_call), "%s", arq_conn.my_call_sign);
    sec_count = arq_conn.secondary_call_count;
    memcpy(sec, arq_conn.secondary_calls, sizeof(sec));
    pthread_mutex_unlock(&g_conn_lock);

    /* Validate that DST CRC16 matches our own callsign or a secondary.
     * Record WHICH of our callsigns matched (the SSID the caller dialed) so the
     * callee reports it as the local address — a station listening on several
     * SSIDs must show the dialed one, not just the primary.
     *
     * With no callsign of ours yet (a restart, before the host's MYCALL) no
     * frame is for us.  This was skipped then, so every CALL went on as ours:
     * LISTEN ON does not wait for MYCALL, and a station listening without a
     * callsign answered a CALL for any other station -- PENDING to its host
     * and ACCEPTs keyed over the real callee's (they name the CRC of "", so
     * the caller ignored them, but they took the channel). */
    const char *dialed_call = my_call;
    {
        bool match = my_call[0] && arq_protocol_connect_dst_matches(data, frame_size, my_call);
        for (int i = 0; !match && i < sec_count; i++)
        {
            if (arq_protocol_connect_dst_matches(data, frame_size, sec[i]))
            {
                match       = true;
                dialed_call = sec[i];
            }
        }
        if (!match)
        {
            /* Bytes 2-3 are the recipient's CRC in every version (the called
             * station's on a CALL, the caller's on an ACCEPT), so the intended
             * recipient is always identifiable (unless the frame is too short
             * to hold them).  The sender is only ever a full callsign on a
             * CALL; an ACCEPT carries both ends as CRCs. */
            char dst[16];
            if (frame_size >= ARQ_CONNECT_PAYLOAD_IDX + 2)
                snprintf(dst, sizeof(dst), "crc16:0x%04X",
                         (unsigned)(data[ARQ_CONNECT_PAYLOAD_IDX] |
                                    (data[ARQ_CONNECT_PAYLOAD_IDX + 1] << 8)));
            else
                snprintf(dst, sizeof(dst), "?");
            const char *kind = is_accept ? "ACCEPT" : "CALL";
            if (!my_call[0] && !is_accept)
                HLOGI(LOG_COMP, "CALL to %s not answered: no callsign of ours yet (MYCALL)", dst);
            if (rc == 0 && is_accept)
                HLOGD(LOG_COMP, "ACCEPT not for us: from=crc16:0x%04X to=%s",
                      acc.called_crc, dst);
            else if (rc == 0)
                HLOGD(LOG_COMP, "CALL not for us: from=%s to=%s",
                      caller[0] ? caller : "?", dst);
            else
                HLOGD(LOG_COMP, "%s not for us: from=? to=%s (not our protocol version)",
                      kind, dst);
            /* Still news for a CALL of ours to either station: it is taking
             * another caller (call_held_for_rival).  A CALL names the called
             * station's CRC in every version, and its caller in ours; an
             * ACCEPT of ours names both ends (called_crc answering, bytes 2-3
             * the caller). */
            if (frame_size >= ARQ_CONNECT_PAYLOAD_IDX + 2 && (!is_accept || rc == 0))
            {
                arq_event_t rev = {0};
                rev.id = ARQ_EV_RX_RIVAL;
                uint16_t b23 = (uint16_t)(data[ARQ_CONNECT_PAYLOAD_IDX] |
                                          (data[ARQ_CONNECT_PAYLOAD_IDX + 1] << 8));
                rev.rival_accept = is_accept;
                if (is_accept)
                {
                    rev.car_called_crc   = acc.called_crc;
                    rev.rival_caller_crc = b23;
                }
                else
                {
                    rev.car_called_crc = b23;
                    if (rc == 0 && caller[0])
                    {
                        snprintf(rev.remote_call, CALLSIGN_MAX_SIZE, "%s", caller);
                        rev.rival_caller_crc = arq_protocol_callsign_crc16(caller);
                    }
                }
                evq_push(&rev);
            }
            return false;
        }
    }
    if (rc == -2)
    {
        /* Bytes 2-3 are the called CRC in every version, so this is a call
         * for us from an older release, 1.9.19, 1.9.18 or 1.9.x: the
         * versions do not connect (docs/CAROUSEL-ARQ.md, "Wire formats"). */
        if (!is_accept)
            HLOGW(LOG_COMP, "CALL for %s from another protocol version (Mercury 1.9.x?): not answered",
                  dialed_call);
        return false;
    }
    if (rc == -3)
    {
        /* Minors 1-3 (1.9.21-1.9.27) map the ladder's levels to other
         * modes (arq_protocol_connect_compatible): a session would lose
         * its rounds.  A build's version string does not say its minor:
         * the log names them. */
        HLOGW(LOG_COMP, "%s for %s from a station of protocol minor %d (Mercury 1.9.27 or older; "
              "this build is minor %d, wrapped): the versions do not connect, %s",
              is_accept ? "ACCEPT" : "CALL", dialed_call, arq_protocol_connect_minor(data),
              ARQ_CONNECT_MINOR, is_accept ? "ignored" : "not answered");
        /* An ACCEPT has the wire format of every 2.x minor: the FSM checks it
         * answers the CALL it is making, and that call ends. */
        if (is_accept && arq_protocol_parse_accept(data, frame_size, &acc) == 0)
        {
            arq_event_t old = {0};
            old.id             = ARQ_EV_RX_ACCEPT_OLD;
            old.session_id     = acc.session_id;
            old.car_called_crc = acc.called_crc;
            old.mode           = mode;
            evq_push(&old);
        }
        return false;
    }

    /* Required mode never answers a CALL it cannot encrypt: there is no
     * session to disconnect yet, so silence is the refusal.  Checked only
     * once the DST CRC has matched, so it applies only to calls for us. */
    bool crypto = arq_protocol_connect_crypto(data);
    bool compress = arq_protocol_connect_compress(data);
    /* An ACCEPT that takes a compression offer we did not make is not ours,
     * as with the encryption offer below. */
    if (is_accept && compress)
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        bool offered = g_cneg.valid && g_cneg.caller && g_cneg.session_id == session_id && g_cneg.offer;
        pthread_mutex_unlock(&g_app_tx_mtx);
        if (!offered)
        {
            HLOGI(LOG_COMP, "ACCEPT taking a compression offer we did not make: ignored");
            return false;
        }
    }
    /* ...nor one that takes the FSK ladder with ours off: no CALL of ours
     * offers it then. */
    bool fsk = arq_protocol_connect_fsk(data);
    if (is_accept && fsk && !atomic_load(&arq_fsk_ladder))
    {
        HLOGI(LOG_COMP, "ACCEPT taking an FSK ladder offer we did not make: ignored");
        return false;
    }
    /* An ACCEPT that takes an offer we did not make is not ours: the session
     * id carries the offer, so no ACCEPT of our id should (specs/connect,
     * Agree, Mut_anyaccept). */
    if (is_accept && crypto)
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        bool offered = g_neg.valid && g_neg.caller && g_neg.session_id == session_id && g_neg.offer;
        pthread_mutex_unlock(&g_app_tx_mtx);
        if (!offered)
        {
            HLOGI(LOG_COMP, "ACCEPT taking an encryption offer we did not make: ignored");
            return false;
        }
    }
    /* Only required mode can refuse, so only there is the peer's key looked
     * up here, on the modem's RX thread: a peers/<CALL>.pub read for every
     * CALL to us, repeats included, put a blocking read on the demod path
     * (an SD card, NFS) for an answer optional mode never uses (#410 review). */
    if (!is_accept && arq_crypto_mode() == ARQ_CRYPTO_REQUIRED &&
        arq_crypto_answer_call(caller, crypto) == ARQ_CRYPTO_ANSWER_REFUSE)
    {
        HLOGI(LOG_COMP, "Not answering %s: encryption is required and %s",
              caller, crypto ? "there is no key for that station"
                             : "the CALL did not offer it");
        return false;
    }

    arq_event_t ev = {0};
    ev.id         = is_accept ? ARQ_EV_RX_ACCEPT : ARQ_EV_RX_CALL;
    ev.session_id = session_id;
    ev.rx_snr     = rx_snr;
    ev.mode       = mode;          /* the carrier: an answer goes back on it */
    ev.tx_mfsk    = tx_mfsk;       /* the peer can only transmit MFSK */
    ev.rx_age_ms  = age_ms;        /* a CALL decoded too late is not answered */
    if (is_accept)
    {
        /* The callee's callsign is not on the air, only its CRC: the FSM
         * checks it against the station it called. */
        ev.car_level      = acc.start_level;
        ev.car_ctl_deaf   = acc.ctl_deaf;
        ev.car_call_snr   = acc.call_snr_db;   /* NAN: none (0 dB is a report) */
        ev.car_nonce      = acc.nonce;
        ev.car_called_crc = acc.called_crc;
    }
    else
        snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", caller);
    ev.crypto     = crypto;
    ev.compress   = compress;
    ev.fsk        = fsk;
    /* local = the one of our callsigns the caller dialed (primary or secondary) */
    snprintf(ev.local_call, CALLSIGN_MAX_SIZE, "%s", dialed_call);
    /* The bandwidth the frame advertises: the FSM makes it the session's when
     * it takes the frame (arq_set_session_bw), not here -- another station's
     * CALL, or a stray ACCEPT, would change the bandwidth of the session being
     * answered, and its ends then capped their rungs and chose their floor
     * apart. */
    ev.bw_hz = bw_hz;
    evq_push(&ev);
    return true;
}

void arq_set_session_bw(int bw_hz, bool from_call)
{
    pthread_mutex_lock(&g_conn_lock);
    int local_bw = normalize_bandwidth_hz(arq_conn.bw);
    /* the callee answers with min(its own, the CALL's); the caller takes it */
    arq_conn.session_bw = normalize_bandwidth_hz(from_call && local_bw < bw_hz ? local_bw : bw_hz);
    pthread_mutex_unlock(&g_conn_lock);
}

void arq_clear_session_bw(void)
{
    pthread_mutex_lock(&g_conn_lock);
    arq_conn.session_bw = 0;
    pthread_mutex_unlock(&g_conn_lock);
}

bool arq_handle_incoming_cq_frame(uint8_t *data, size_t frame_size)
{
    char source_call[CALLSIGN_MAX_SIZE] = {0};
    int bw_hz = 0;

    if (!data || frame_size < ARQ_CONTROL_FRAME_SIZE)
        return false;

    if (arq_protocol_parse_cq(data, frame_size, source_call, &bw_hz) < 0)
    {
        HLOGD(LOG_COMP, "CQ parse failed");
        return false;
    }

    arq_tnc_send_cqframe(source_call, normalize_bandwidth_hz(bw_hz));
    HLOGI(LOG_COMP, "CQ frame decoded from %s (%d Hz)", source_call, bw_hz);
    return true;
}

void arq_notify_cq_tx_started(void)
{
    arq_tnc_send_pending();
    HLOGI(LOG_COMP, "CQ transmission started");
}

void arq_notify_cq_tx_complete(void)
{
    arq_tnc_send_cancelpending();
    HLOGI(LOG_COMP, "CQ transmission completed");
}

void arq_handle_incoming_frame(uint8_t *data, size_t frame_size, float rx_snr)
{
    if (!data || frame_size < ARQ_FRAME_HDR_SIZE) return;

    arq_frame_hdr_t hdr;
    if (arq_protocol_decode_hdr(data, frame_size, &hdr) < 0)
    {
        HLOGD(LOG_COMP, "Frame header decode failed");
        return;
    }

    ARQ_TRACE(ARQ_TR_RX_FRAME, hdr.packet_type, hdr.subtype, (uint16_t)frame_size);

    /* The one plain session frame there is: the DISCONNECT.  Everything a
     * session moves goes on the carousel's seeded frames (ARQ_EV_RX_CAROUSEL);
     * 1.9.x's DATA, ACK, MODE, TURN and KEEPALIVE frames are not read. */
    if (hdr.packet_type != PACKET_TYPE_ARQ_CONTROL || hdr.subtype != ARQ_SUBTYPE_DISCONNECT)
        return;
    arq_event_t ev = {0};
    ev.id         = ARQ_EV_RX_DISCONNECT;
    ev.session_id = hdr.session_id;

    evq_push(&ev);
}

/* ======================================================================
 * Public arq.h API
 * ====================================================================== */

int arq_init(size_t frame_size, int mode)
{
    if (frame_size == 0 || frame_size > INT_BUFFER_SIZE)
    {
        HLOGE(LOG_COMP, "Init failed: bad frame_size=%zu", frame_size);
        return -1;
    }

    /* single-threaded: before worker threads start -- no lock needed */
    memset(&arq_conn, 0, sizeof(arq_conn));
    g_connect_src[0] = '\0';
    g_host_told = false;
    arq_conn.frame_size      = frame_size;
    arq_conn.mode            = mode;
    arq_conn.call_burst_size = 1;
    arq_conn.bw              = ARQ_BANDWIDTH_FULL_HZ;
    arq_conn.session_bw      = 0;

    init_model();


    g_connect_sent = g_connect_handled = g_connect_floor = 0;
    g_dial_count = 0;
    g_dial_refused = false;
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    if (!g_app_tx_buf)
    {
        HLOGE(LOG_COMP, "Failed to init app TX buffer");
        return -1;
    }

    arq_timing_init(&g_timing);
    arq_fsm_init(&g_sess);
    /* Record the startup payload mode (= broadcast RX mode) so that
     * sess_enter() can restore peer_tx_mode on disconnect, allowing
     * the payload decoder to receive broadcast frames while LISTENING. */
    g_sess.initial_payload_mode = mode;
    g_sess.peer_tx_mode         = mode;  /* match broadcast mode at startup */

    static const arq_fsm_callbacks_t cbs = {
        .send_tx_frame       = cb_send_tx_frame,
        .notify_connected    = cb_notify_connected,
        .notify_pending      = cb_notify_pending,
        .notify_pending_again = cb_notify_pending_again,
        .notify_cancelpending = cb_notify_cancelpending,
        .notify_disconnected = cb_notify_disconnected,
        .deliver_rx_data     = cb_deliver_rx_data,
        .tx_backlog          = cb_fsm_tx_backlog,
        .tx_read             = cb_tx_read,
        .tx_read_app         = cb_tx_read_app,
        .crypto_negotiate    = cb_crypto_negotiate,
        .compression_negotiate = cb_compression_negotiate,
        .send_buffer_status  = cb_send_buffer_status,
        /* Energy-based channel occupancy, so the FSM can avoid keying over a
         * transmission it cannot decode.  modem_channel_busy() returns false
         * when the detector is disabled (the default), which degrades this to
         * the decoder-sync signal alone rather than breaking anything. */
        .channel_busy        = arq_modem_channel_busy,
        .send_keydown        = cb_send_keydown,
        .send_pattern        = cb_send_pattern,
        .burst_ms            = arq_protocol_burst_ms,
        .set_crc_seed        = arq_modem_crc_seed,
        .set_floor_mode      = arq_modem_floor_mode,
        .cut_tx              = arq_modem_cut_tx,
    };
    arq_fsm_set_callbacks(&cbs);
    arq_fsm_set_timing(&g_timing);
    arq_modem_set_event_fn(ptt_event_inject);
    arq_modem_queue_init(64);

    if (arq_channel_bus_init(&g_bus) < 0)
    {
        HLOGE(LOG_COMP, "Channel bus init failed");
        return -1;
    }

    g_running = true;
    if (pthread_create(&g_loop_tid, NULL, arq_event_loop_worker, NULL) != 0)
    {
        HLOGE(LOG_COMP, "Failed to start event loop thread");
        arq_channel_bus_dispose(&g_bus);
        arq_fsm_release(&g_sess);
        return -1;
    }

    if (pthread_create(&g_cmd_tid, NULL, arq_cmd_bridge_worker, NULL) != 0 ||
        pthread_create(&g_payload_tid, NULL, arq_payload_bridge_worker, NULL) != 0)
    {
        HLOGE(LOG_COMP, "Failed to start bridge threads");
        g_running = false;
        pthread_mutex_lock(&g_evq_lock);
        pthread_cond_broadcast(&g_evq_cond);
        pthread_cond_broadcast(&g_evq_room);
        pthread_mutex_unlock(&g_evq_lock);
        arq_channel_bus_close(&g_bus);
        pthread_join(g_loop_tid, NULL);
        arq_channel_bus_dispose(&g_bus);
        arq_fsm_release(&g_sess);
        return -1;
    }

    g_initialized = true;
    HLOGI(LOG_COMP, "ARQ initialized (frame=%zu mode=%d)", frame_size, mode);
    return 0;
}

void arq_shutdown(void)
{
    if (!g_initialized) return;
    g_initialized = false;
    g_running     = false;

    pthread_mutex_lock(&g_app_tx_mtx);
    pthread_cond_broadcast(&g_tx_changed);
    pthread_mutex_unlock(&g_app_tx_mtx);
    arq_channel_bus_close(&g_bus);

    pthread_mutex_lock(&g_evq_lock);
    pthread_cond_broadcast(&g_evq_cond);
    pthread_cond_broadcast(&g_evq_room);
    pthread_mutex_unlock(&g_evq_lock);

    arq_modem_queue_shutdown();

    pthread_join(g_loop_tid, NULL);
    pthread_join(g_cmd_tid, NULL);
    pthread_join(g_payload_tid, NULL);

    arq_channel_bus_dispose(&g_bus);

    if (g_app_tx_buf)
    {
        circular_buf_free(g_app_tx_buf);
        g_app_tx_buf = NULL;
    }

    HLOGI(LOG_COMP, "ARQ shutdown complete");
}

void arq_tick_1hz(void) { }

void arq_post_event(int event) { (void)event; }

void arq_post_pattern_ack(bool is_break)
{
    arq_event_t ev = {0};
    ev.id       = ARQ_EV_RX_PATTERN;
    ev.pattern_break = is_break;
    evq_push(&ev);
}

/* What is on the air tells the peer the session is over (arq_fsm_keydown_tells_peer). */
static bool keydown_tells_peer(void)
{
    pthread_mutex_lock(&g_sess_lock);
    bool tells = arq_fsm_keydown_tells_peer(&g_sess);
    pthread_mutex_unlock(&g_sess_lock);
    return tells;
}

/* The FSM will still say DISCONNECTED for the session (arq_fsm_notice_owed):
 * then a host DISCONNECT waits for it, and ABORT's own answer stands for it. */
static bool notice_owed(void)
{
    pthread_mutex_lock(&g_sess_lock);
    bool owed = arq_fsm_notice_owed(&g_sess);
    pthread_mutex_unlock(&g_sess_lock);
    return owed;
}

bool arq_session_active(void)
{
    pthread_mutex_lock(&g_sess_lock);
    int st = g_sess.conn_state;
    pthread_mutex_unlock(&g_sess_lock);
    return st == ARQ_CONN_CALLING || st == ARQ_CONN_ACCEPTING ||
           st == ARQ_CONN_CONNECTED || st == ARQ_CONN_DISCONNECTING;
}

bool arq_channel_heard(void)
{
    pthread_mutex_lock(&g_sess_lock);
    bool heard = arq_fsm_channel_keyed(&g_sess) != 0;
    pthread_mutex_unlock(&g_sess_lock);
    return heard;
}

bool arq_link_has_peer(void)
{
    pthread_mutex_lock(&g_sess_lock);
    bool has_peer = arq_conn_state_has_peer(g_sess.conn_state);
    pthread_mutex_unlock(&g_sess_lock);
    return has_peer;
}

int arq_goodbye_progress(void)
{
    pthread_mutex_lock(&g_sess_lock);
    int p = !arq_conn_state_has_peer(g_sess.conn_state) ? 0
          : (g_sess.conn_state == ARQ_CONN_DISCONNECTING && arq_td_sent(&g_sess)) ? 2 : 1;
    pthread_mutex_unlock(&g_sess_lock);
    return p;
}

bool arq_is_link_connected(void)
{
    pthread_mutex_lock(&g_sess_lock);
    bool connected = (g_sess.conn_state == ARQ_CONN_CONNECTED);
    pthread_mutex_unlock(&g_sess_lock);
    return connected;
}

/* While a DISCONNECT reply is pending the old session will clear its
 * own queue. A redial may already have replaced it, even between
 * handle_cmd and the FSM taking the CONNECT. Under g_sess_lock. */
static bool tx_idle_locked(void)
{
    if ((g_sess.conn_state != ARQ_CONN_DISCONNECTED && g_sess.conn_state != ARQ_CONN_LISTENING) ||
        arq_fsm_notice_owed(&g_sess) || g_sess.pending_connect_call[0] || g_sid_connect[0])
        return false;
    pthread_mutex_lock(&g_submit_mtx);
    bool idle = g_connect_sent == g_connect_handled;
    pthread_mutex_unlock(&g_submit_mtx);
    return idle;
}

/* For the TCP reactor, which must never wait on g_sess_lock: the event loop
 * holds it while it delivers received bytes, and a delivery larger than the
 * free room in data_rx_buffer_arq waits there for the reactor to drain it.
 * A reactor waiting on the lock then drained nothing, and both stopped for
 * good (Go harness, CCIR Poor 20 dB, a 30 kB transfer: the receiver's
 * delivery of 6 blocks at once, its periodic BUFFER report due).  So these
 * take the lock only if it is free. */
bool arq_call_in_progress(void)
{
    if (pthread_mutex_trylock(&g_sess_lock) != 0)
        return true;             /* the event loop is at work: say a call, the safe answer */
    bool call = g_initialized && !tx_idle_locked();
    pthread_mutex_unlock(&g_sess_lock);
    return call;
}

bool arq_link_connected_now(bool *connected)
{
    if (!connected || pthread_mutex_trylock(&g_sess_lock) != 0)
        return false;
    *connected = (g_sess.conn_state == ARQ_CONN_CONNECTED);
    pthread_mutex_unlock(&g_sess_lock);
    return true;
}

int arq_buffer_bytes_nowait(void)
{
    if (!g_initialized)
        return 0;
    /* The queue first: bytes leave it only once the other count is above 0
     * (arq_fsm.c, buffer_not_zero).  Read the other way round, both could
     * read 0 with the bytes in between. */
    pthread_mutex_lock(&g_app_tx_mtx);
    int queued = buffer_shown_locked(buffer_backlog_locked());
    pthread_mutex_unlock(&g_app_tx_mtx);
    return queued + arq_fsm_tx_inflight_published();
}

bool arq_rx_open_nowait(void)
{
    return g_initialized && arq_fsm_rx_open_published();
}

/* g_sess_lock for the TCP reactor: never waits on it for long, since the
 * event loop holds it while it waits on the reactor (above).  Up to ~1 s of
 * tries; false if it stayed busy. */
static bool sess_lock_for_reactor(void)
{
    for (int i = 0; i < 1000; i++)
    {
        if (pthread_mutex_trylock(&g_sess_lock) == 0)
            return true;
        hermes_usleep(1000);
    }
    return false;
}

void arq_discard_stale_rx(void)
{
    /* Every FSM dispatch -- so every CONNECTED transition and every delivery
     * into the buffer -- runs under g_sess_lock.  Holding it across the check
     * and the clear means a session cannot start in between and have its
     * first bytes wiped. */
    if (!sess_lock_for_reactor())
        return;          /* the event loop is busy delivering: a session is up */
    if (g_sess.conn_state != ARQ_CONN_CONNECTED)
        clear_buffer(data_rx_buffer_arq);
    pthread_mutex_unlock(&g_sess_lock);
}

size_t arq_discard_stale_tx(void)
{
    if (!g_initialized)
        return 0;

    /* Only with no call at all: idle or listening.  While calling or
     * accepting, the bytes belong to the session being set up (a host may
     * write as soon as it sends CONNECT, and may reopen its data socket);
     * with a session up, the session ends and flushes them itself.
     * g_sess_lock across the check and the clear, as arq_discard_stale_rx:
     * a CONNECT or an incoming CALL taken by the ARQ thread cannot slip in
     * between.  g_app_tx_mtx inside it, the order the FSM's dispatch takes
     * them in (cb_tx_read).
     *
     * A CONNECT already submitted, but not yet seen by the FSM, also
     * reserves its bytes. tx_idle_locked checks the two dial counters.
     *
     * Bytes the client wrote just before it closed may still be on the
     * payload bus, and must land before the last clear or they go out on the
     * next session anyway.  The bridge may also be blocked on a full queue
     * (an idle write beyond APP_TX_BUF_SIZE: nothing drains it with no
     * session); one clear would wake it to write the rest after the clear.
     * So clear until everything sent before now has landed: each clear makes
     * room for the next messages.  The TCP thread calls this, so no new
     * payload joins the bus meanwhile.  Bounded as wait_payload_written. */
    unsigned target = atomic_load(&g_payload_sent);
    size_t dropped = 0;
    for (int i = 0; i < 1000; i++)
    {
        /* Read before the clear: if everything had landed, this clear is
         * the last one needed. */
        bool landed = (int)(atomic_load(&g_payload_written) - target) >= 0;
        bool idle;

        if (!sess_lock_for_reactor())
            break;       /* busy for a second: a session is at work, not idle */
        idle = tx_idle_locked();
        if (idle)
        {
            pthread_mutex_lock(&g_app_tx_mtx);
            size_t n = size_buffer(g_app_tx_buf);
            if (n > 0)
            {
                reset_tx_locked();
                dropped += n;
            }
            pthread_mutex_unlock(&g_app_tx_mtx);
        }
        pthread_mutex_unlock(&g_sess_lock);

        if (landed || !idle)
            break;
        hermes_usleep(1000);
    }

    if (dropped > 0)
    {
        /* A partial chat line from those bytes must not be glued onto the
         * next session's first message. */
        msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_TX);
        HLOGW(LOG_COMP, "Data client left with no session up: discarded %zu "
              "queued byte(s) that no session would carry", dropped);
    }
    return dropped;
}

int arq_queue_data(const uint8_t *data, size_t len)
{
    if (!data || len == 0 || len > APP_TX_BUF_SIZE || !g_initialized) return -1;
    pthread_mutex_lock(&g_submit_mtx);
    uint64_t connect_id = g_connect_sent;
    bool valid = claim_write(connect_id);
    pthread_mutex_unlock(&g_submit_mtx);
    if (!valid) return -1;
    int rc = queue_app_bytes(data, len, connect_id);
    if (rc == 0)
    {
        arq_event_t ev = { .id = ARQ_EV_APP_DATA_READY };
        evq_push(&ev);
    }
    return rc;
}

int arq_get_tx_backlog_bytes(void)  { return cb_tx_backlog(); }

/* Operator-selected idle ("listen") payload mode.  initial_payload_mode is
 * what sess_enter() restores peer_tx_mode to whenever the session falls back
 * to DISCONNECTED/LISTENING, so it is the single field that decides which
 * payload mode the RX decoder sits on while no ARQ session is up (and hence
 * which broadcast frames we can hear).
 *
 * Refused unless the link is actually idle: while a session is up the
 * carousel owns peer_tx_mode and would overwrite an operator setting within one
 * RX-loop iteration, so accepting the command there would silently do nothing.
 * The state test is inside the lock deliberately -- checking it in the caller
 * would race the event loop, which is the same unsynchronized-g_sess class of
 * bug as the on-air handshake freeze.
 *
 * A session that starts later is unaffected: every session-start path
 * (APP_CONNECT, RX_ACCEPT, and the ACCEPTING data/ack paths) hard-resets
 * payload_mode and peer_tx_mode to DATAC15, so the listen mode cannot leak
 * into a connection's mode ladder. */
int arq_set_listen_mode(int mode)
{
    int rc = -1;
    pthread_mutex_lock(&g_sess_lock);
    if (g_sess.conn_state == ARQ_CONN_DISCONNECTED ||
        g_sess.conn_state == ARQ_CONN_LISTENING)
    {
        g_sess.initial_payload_mode = mode;
        /* Apply now rather than waiting for the next sess_enter(): we are
         * already in an idle state, so no further transition is guaranteed. */
        g_sess.peer_tx_mode = mode;
        rc = 0;
    }
    pthread_mutex_unlock(&g_sess_lock);
    return rc;
}

void arq_set_active_modem_mode(int mode, size_t frame_size)
{
    /* Neither the long nor the short control TX changes the payload mode. */
    pthread_mutex_lock(&g_sess_lock);
    if (mode != g_sess.control_mode && mode != ARQ_CONTROL_MODE_FAST)
        g_sess.payload_mode = mode;
    pthread_mutex_unlock(&g_sess_lock);
    pthread_mutex_lock(&g_conn_lock);
    arq_conn.mode       = mode;
    arq_conn.frame_size = frame_size;
    pthread_mutex_unlock(&g_conn_lock);
}

/* Carrier sense is a decoder holding sync, and a decoder can lose it inside a
 * frame that is still on the air: on air (car28) the gateway caught a 7.4 s
 * DATAC17 frame, lost it 1.2 s in, and its receiver polled 2.7 s into the
 * frame.  A caught preamble starts a frame of known length; the channel is
 * busy for that long.  When a frame decodes it is over. */
void arq_note_rx_preamble(int mode)
{
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    if (!tm || tm->frame_duration_s <= 0.0f)
        return;
    uint64_t until = time_now_ms() + (uint64_t)(tm->frame_duration_s * 1000.0f);
    pthread_mutex_lock(&g_sess_lock);
    if (until > g_sess.rx_frame_busy_until_ms)
        g_sess.rx_frame_busy_until_ms = until;
    pthread_mutex_unlock(&g_sess_lock);
}

void arq_note_rx_nav(uint32_t age_ms, uint32_t hold_ms)
{
    if (age_ms >= hold_ms)
        return;
    uint64_t until = time_now_ms() + (uint64_t)(hold_ms - age_ms);
    pthread_mutex_lock(&g_sess_lock);
    if (g_sess.car_active && until > g_sess.nav_busy_until_ms)
        g_sess.nav_busy_until_ms = until;
    pthread_mutex_unlock(&g_sess_lock);
}

void arq_note_rx_frame_done(void)
{
    pthread_mutex_lock(&g_sess_lock);
    g_sess.rx_frame_busy_until_ms = 0;
    pthread_mutex_unlock(&g_sess_lock);
}

void arq_update_link_metrics(int sync, float snr, int rx_status, bool frame_decoded)
{
    (void)rx_status;
    /* A decoder holding sync means a burst is arriving, i.e. the peer is
     * transmitting.  Record when we last saw that so the FSM can avoid keying
     * on top of it (see ARQ_CHANNEL_SYNC_HOLD_MS).  This argument used to be
     * discarded, which is why nothing in the FSM could tell a busy channel
     * from an idle one. */
    if (sync)
    {
        pthread_mutex_lock(&g_sess_lock);
        g_sess.last_rx_sync_ms = time_now_ms();
        pthread_mutex_unlock(&g_sess_lock);
    }
    if (frame_decoded && snr > -100.0f && snr < 100.0f)
    {
        pthread_mutex_lock(&g_sess_lock);
        if (g_sess.conn_state != ARQ_CONN_LISTENING && g_sess.conn_state != ARQ_CONN_DISCONNECTED)
        {
            int sample = (int)(snr * 10.0f);
            g_sess.local_snr_x10 = g_sess.local_snr_x10 == ARQ_SNR_X10_UNKNOWN
                                   ? sample : (g_sess.local_snr_x10 * 3 + sample) / 4;
        }
        pthread_mutex_unlock(&g_sess_lock);
    }
}

bool arq_try_dequeue_action(arq_action_t *action)
{
    if (!action) return false;
    return arq_modem_dequeue(action, 0);
}

bool arq_wait_dequeue_action(arq_action_t *action, int timeout_ms)
{
    if (!action) return false;
    return arq_modem_dequeue(action, timeout_ms);
}

bool arq_get_runtime_snapshot(arq_runtime_snapshot_t *snapshot)
{
    if (!snapshot || !g_initialized) return false;
    int backlog = cb_tx_backlog();   /* takes g_app_tx_mtx; compute before g_sess_lock */
    int trx     = arq_get_trx();     /* takes g_conn_lock (leaf); before g_sess_lock */
    int own_bw  = arq_get_bw();      /* likewise */
    pthread_mutex_lock(&g_sess_lock);
    snapshot->initialized      = true;
    snapshot->connected        = (g_sess.conn_state == ARQ_CONN_CONNECTED);
    snapshot->expect_pattern_ack = arq_fsm_expect_pattern(&g_sess, time_now_ms());
    snapshot->in_carousel = g_sess.car_active;
    /* ACCEPTING too: a caller that hears none of our ACCEPTs -- a strong
     * forward path, a weak return one -- escalates to MFSK CALLs, and those
     * are what we must answer (on MFSK, #235).  With the listener off while
     * ACCEPTING, the callee only ever heard the DATAC16 CALLs it could not
     * usefully answer: on air (car17, st2 calling the gateway at 2 %), both
     * MFSK CALLs arrived mid-ACCEPTING, and the call never connected. */
    snapshot->listening_for_calls = (g_sess.conn_state == ARQ_CONN_LISTENING ||
                                     g_sess.conn_state == ARQ_CONN_ACCEPTING);
    snapshot->listen_spells_ended = g_listen_spells_ended;
    snapshot->listen_releases     = g_listen_releases;
    snapshot->listen_floor_mode = arq_floor_mode(normalize_bandwidth_hz(own_bw));
    snapshot->trx              = trx;
    snapshot->tx_backlog_bytes = backlog + g_sess.tx_inflight_bytes;
    snapshot->payload_mode      = g_sess.payload_mode;
    snapshot->peer_tx_mode      = g_sess.peer_tx_mode;
    snapshot->control_mode      = g_sess.control_mode;
    snapshot->preferred_rx_mode = arq_modem_preferred_rx_mode(&g_sess);
    snapshot->preferred_tx_mode = arq_modem_preferred_tx_mode(&g_sess);
    snapshot->tx_bytes          = g_timing.tx_bytes;
    snapshot->rx_bytes          = g_timing.rx_bytes;
    bool car_up = g_sess.car_active && g_sess.car;
    snapshot->car_tx_mode   = car_up ? car_ui_tx_mode(g_sess.car) : -1;
    snapshot->car_rx_mode   = car_up ? car_ui_rx_mode(g_sess.car) : -1;
    snapshot->car_peer_mode = car_up ? car_ui_peer_mode(g_sess.car) : -1;
    snapshot->car_peer_snr_db = 0.0f;
    snapshot->car_peer_snr_age_ms = 0;
    uint64_t peer_snr_at = 0;
    snapshot->car_peer_snr_valid = car_up && car_ui_peer_snr(g_sess.car, &snapshot->car_peer_snr_db, &peer_snr_at);
    if (snapshot->car_peer_snr_valid) {
        /* The connect's report: as old as the session (the ACCEPT). */
        uint64_t at = peer_snr_at ? peer_snr_at : g_sess.state_enter_ms;
        uint64_t now = time_now_ms();
        snapshot->car_peer_snr_age_ms = now > at ? now - at : 0;
    }
    pthread_mutex_unlock(&g_sess_lock);
    return true;
}

int arq_submit_tcp_cmd(const arq_cmd_msg_t *cmd)
{
    if (!cmd || !g_initialized) return -1;
    return bus_send_cmd(cmd);
}

bool arq_wait_tcp_cmds_handled(int timeout_ms)
{
    if (!g_initialized)
        return false;
    unsigned target = atomic_load(&g_cmd_sent);
    for (int i = 0; (int)(atomic_load(&g_cmd_handled) - target) < 0; i++)
    {
        if (i >= timeout_ms)
            return false;
        hermes_usleep(1000);
    }
    return true;
}

void arq_abandon_tcp_piece(uint64_t *ticket)
{
    if (!ticket || *ticket == UINT64_MAX) return;
    pthread_mutex_lock(&g_submit_mtx);
    release_write(*ticket, false);
    *ticket = UINT64_MAX;
    pthread_mutex_unlock(&g_submit_mtx);
}

int arq_submit_tcp_payload(const uint8_t *data, size_t len)
{
    uint64_t ticket = UINT64_MAX;
    int rc = arq_submit_tcp_piece(data, len, &ticket);
    if (rc != 0)
        arq_abandon_tcp_piece(&ticket);
    return rc;
}

int arq_submit_tcp_piece(const uint8_t *data, size_t len, uint64_t *ticket)
{
    if (!data || len == 0 || !g_initialized || !ticket)
    {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_submit_mtx);
    if (*ticket == UINT64_MAX)
    {
        if (!claim_write(g_connect_sent))
        {
            pthread_mutex_unlock(&g_submit_mtx);
            return -1;
        }
        *ticket = g_connect_sent;
    }
    else if (tx_retired(*ticket))
    {
        release_write(*ticket, false);
        *ticket = UINT64_MAX;
        pthread_mutex_unlock(&g_submit_mtx);
        return 0;    /* release a held piece that no longer has a call */
    }
    int rc = arq_channel_bus_try_send_payload(&g_bus, data, len, *ticket);
    if (rc == 0)
    {
        *ticket = UINT64_MAX;   /* the payload bridge now owns the write */
        atomic_fetch_add(&g_payload_sent, 1);
    }
    pthread_mutex_unlock(&g_submit_mtx);
    return rc;
}
void clear_connection_data(void)
{
    pthread_mutex_lock(&g_app_tx_mtx);
    reset_tx_locked();
    pthread_mutex_unlock(&g_app_tx_mtx);
    clear_buffer(data_rx_buffer_arq);
    clear_buffer(data_tx_buffer_arq);
    clear_buffer(data_tx_buffer_arq_control);
}

void arq_set_disconnect_drain_timeout_s(int seconds)
{
    if (seconds > 0)
        atomic_store(&arq_disconnect_drain_timeout_s, seconds);
    else
        atomic_store(&arq_disconnect_drain_timeout_s,
                     ARQ_DISCONNECT_DRAIN_TIMEOUT_S_DEFAULT);
    HLOGI(LOG_COMP, "ARQ disconnect drain timeout: %ds",
          atomic_load(&arq_disconnect_drain_timeout_s));
}

void arq_set_retry_slots(int slots)
{
    if (slots <= 0)
    {
        atomic_store(&arq_call_retry_slots,       ARQ_CALL_RETRY_SLOTS_DEFAULT);
        arq_protocol_set_call_fast_slots(0);
        atomic_store(&arq_accept_retry_slots,     ARQ_ACCEPT_RETRY_SLOTS_DEFAULT);
        atomic_store(&arq_disconnect_retry_slots, ARQ_DISCONNECT_RETRY_SLOTS_DEFAULT);
    }
    else
    {
        atomic_store(&arq_call_retry_slots,   slots);
        /* More retries mean more fast CALLs first (#442), never fewer than
         * the default. */
        arq_protocol_set_call_fast_slots(slots);
        atomic_store(&arq_accept_retry_slots, slots);
        /* Leave disconnect retries at default — no benefit to long teardown */
        atomic_store(&arq_disconnect_retry_slots, ARQ_DISCONNECT_RETRY_SLOTS_DEFAULT);
    }
    HLOGI(LOG_COMP, "Retry slots: call=%d (fast=%d) accept=%d disconnect=%d",
          atomic_load(&arq_call_retry_slots), atomic_load(&arq_call_fast_slots), atomic_load(&arq_accept_retry_slots),
          atomic_load(&arq_disconnect_retry_slots));
}

void arq_set_retry_stagger_ms(int ms)
{
    /* 0 is a valid (and useful) value: it disables the retry stagger entirely. */
    if (ms < 0) ms = 0;
    if (ms > ARQ_RETRY_STAGGER_MS_MAX) ms = ARQ_RETRY_STAGGER_MS_MAX;
    atomic_store(&arq_retry_stagger_ms, ms);
    HLOGI(LOG_COMP, "retry_stagger_ms = %d", atomic_load(&arq_retry_stagger_ms));
}

void arq_set_tx_mfsk_only(bool on)
{
    atomic_store(&arq_tx_mfsk_only, on ? 1 : 0);
    HLOGI(LOG_COMP, "MFSK-only transmit %s", on ? "enabled" : "disabled");
}

void arq_set_max_keydown_s(int s)
{
    car_set_max_keydown_ms(s > 0 ? (uint32_t)s * 1000u : 0);
    if (s > 0)
        HLOGI(LOG_COMP, "Carousel rounds held to %d s of airtime", s);
}

void reset_arq_info(arq_info *conn)
{
    if (!conn) return;
    char my_call[CALLSIGN_MAX_SIZE];
    snprintf(my_call, CALLSIGN_MAX_SIZE, "%s", conn->my_call_sign);
    char secondary[CALLSIGN_MAX_SECONDARY][CALLSIGN_MAX_SIZE];
    int  secondary_count = conn->secondary_call_count;
    memcpy(secondary, conn->secondary_calls, sizeof(secondary));
    int bw = conn->bw;
    bool listen = conn->listen;
    memset(conn, 0, sizeof(*conn));
    snprintf(conn->my_call_sign, CALLSIGN_MAX_SIZE, "%s", my_call);
    memcpy(conn->secondary_calls, secondary, sizeof(secondary));
    conn->secondary_call_count = secondary_count;
    conn->bw              = bw;
    conn->listen          = listen;
    conn->call_burst_size = 1;
}

void call_remote(void)         { }
void callee_accept_connection(void) { }
