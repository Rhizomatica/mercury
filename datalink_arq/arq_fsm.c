/* HERMES Modem — ARQ FSM implementation
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "arq_fsm.h"
#include "../modem/modem_mfsk.h"   /* MERCURY_MODE_MFSK, mercury_mode_is_mfsk */
#include "arq_protocol.h"
#include "arq_timing.h"
#include "arq.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdio.h>

#include "../common/hermes_log.h"
#include "../common/virtual_clock.h"
#include "../modem/framer.h"
#include "../modem/freedv/freedv_api.h"

#define LOG_COMP  "arq-fsm"
#define INT_BUFFER_SIZE 4096

/* ======================================================================
 * State/event name tables
 * ====================================================================== */

const char *arq_conn_state_name(arq_conn_state_t s)
{
    static const char *names[] = {
        [ARQ_CONN_DISCONNECTED]  = "DISCONNECTED",
        [ARQ_CONN_LISTENING]     = "LISTENING",
        [ARQ_CONN_CALLING]       = "CALLING",
        [ARQ_CONN_ACCEPTING]     = "ACCEPTING",
        [ARQ_CONN_CONNECTED]     = "CONNECTED",
        [ARQ_CONN_DISCONNECTING] = "DISCONNECTING",
    };
    if ((unsigned)s < ARQ_CONN__COUNT) return names[s];
    return "UNKNOWN";
}

bool arq_conn_state_has_peer(arq_conn_state_t s)
{
    return s == ARQ_CONN_CONNECTED || s == ARQ_CONN_DISCONNECTING;
}

const char *arq_event_name(arq_event_id_t ev)
{
    static const char *names[] = {
        [ARQ_EV_APP_LISTEN]         = "APP_LISTEN",
        [ARQ_EV_APP_STOP_LISTEN]    = "APP_STOP_LISTEN",
        [ARQ_EV_APP_CONNECT]        = "APP_CONNECT",
        [ARQ_EV_APP_DISCONNECT]     = "APP_DISCONNECT",
        [ARQ_EV_APP_DATA_READY]     = "APP_DATA_READY",
        [ARQ_EV_RX_CALL]            = "RX_CALL",
        [ARQ_EV_RX_ACCEPT]          = "RX_ACCEPT",
        [ARQ_EV_RX_DISCONNECT]      = "RX_DISCONNECT",
        [ARQ_EV_TIMER_RETRY]        = "TIMER_RETRY",
        [ARQ_EV_TIMER_ACK]          = "TIMER_ACK",
        [ARQ_EV_TX_STARTED]         = "TX_STARTED",
        [ARQ_EV_TX_COMPLETE]        = "TX_COMPLETE",
        [ARQ_EV_RX_CAROUSEL]        = "RX_CAROUSEL",
        [ARQ_EV_TIMER_CAROUSEL]     = "TIMER_CAROUSEL",
        [ARQ_EV_RX_PATTERN]         = "RX_PATTERN",
        [ARQ_EV_RX_ACCEPT_OLD]      = "RX_ACCEPT_OLD",
        [ARQ_EV_RX_RIVAL]           = "RX_RIVAL",
    };
    if ((unsigned)ev < ARQ_EV__COUNT) return names[ev];
    return "UNKNOWN";
}

/* ======================================================================
 * Callbacks and timing context registry
 * ====================================================================== */

static arq_fsm_callbacks_t g_cbs;
static arq_timing_ctx_t   *g_timing;

static uint16_t car_seed(const arq_session_t *sess, bool is_caller);
static void car_set_seed(arq_session_t *sess, uint16_t seed);
static void car_connect_callee(arq_session_t *sess, const arq_event_t *ev);

void arq_fsm_set_callbacks(const arq_fsm_callbacks_t *cbs)
{
    if (cbs) g_cbs = *cbs;
}

void arq_fsm_set_timing(arq_timing_ctx_t *timing)
{
    g_timing = timing;
}

/* ======================================================================
 * arq_fsm_init / arq_fsm_timeout_ms
 * ====================================================================== */

void arq_fsm_init(arq_session_t *sess)
{
    car_t *car = sess->car;
    if (car) car_set_comp(car, false);     /* a session that ended without a disconnect callback */
    memset(sess, 0, sizeof(*sess));
    sess->local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
    sess->car = car ? car : calloc(1, sizeof(car_t));
    sess->conn_state     = ARQ_CONN_DISCONNECTED;
    arq_protocol_rivals_clear();
    sess->deadline_ms    = UINT64_MAX;
    sess->deadline_event = ARQ_EV_TIMER_RETRY;
    sess->control_mode        = ARQ_CONTROL_MODE;
    sess->payload_mode        = FREEDV_MODE_DATAC15;
    sess->peer_tx_mode        = FREEDV_MODE_DATAC15;
    sess->floor_mode          = MERCURY_MODE_MFSK;
    sess->initial_payload_mode = FREEDV_MODE_DATAC15;  /* overwritten by arq_set_initial_mode */
}

void arq_fsm_release(arq_session_t *sess)
{
    if (sess->car) car_set_comp(sess->car, false);
    free(sess->car);
    sess->car = NULL;
}

int arq_fsm_timeout_ms(const arq_session_t *sess, uint64_t now)
{
    if (sess->deadline_ms == UINT64_MAX) return INT_MAX;
    if (sess->deadline_ms <= now)        return 0;
    uint64_t diff = sess->deadline_ms - now;
    return (diff > (uint64_t)INT_MAX) ? INT_MAX : (int)diff;
}

/* ======================================================================
 * Internal helpers
 * ====================================================================== */

static void car_stop(arq_session_t *sess);
static void end_linger(arq_session_t *sess, const char *why);
static bool fsm_connected_carousel(arq_session_t *sess, const arq_event_t *ev);
static void car_begin_disconnect(arq_session_t *sess, uint64_t now, bool lost);
static bool abort_teardown(arq_session_t *sess, uint64_t now);

/* The station enters a connection state, at teardown step td (ARQ_TD_NONE
 * but for a reply owed to the peer's DISCONNECT): no step outlives its
 * state. */
/* What BUFFER counts of the carousel's open blocks: those no floor BREAK has
 * said are in (car_tx_inflight_unstopped) -- but never 0 while any is
 * unconfirmed, for BUFFER 0 means "all data has been acknowledged by the
 * peer" (docs/TNC.md), and only a poll says that.  A BREAK never retires a
 * block (spec risk R5): this is the figure the host is shown, nothing more.
 * On air, VE4KLM -> K7EK 15 Nov 2026: the first block of a 753-byte message
 * was in by 18:03:07, the polls after it were lost, and BUFFER read 753
 * until the host's ABORT at 18:05:21. */
int arq_buffer_inflight_shown(int inflight, int unstopped)
{
    if (inflight <= 0)
        return 0;
    if (unstopped < 0 || unstopped > inflight)
        unstopped = inflight;
    return unstopped > 0 ? unstopped : 1;
}

static int car_inflight_shown(const car_t *car)
{
    return car ? arq_buffer_inflight_shown((int)car_tx_inflight(car), (int)car_tx_inflight_unstopped(car)) : 0;
}

/* tx_inflight_bytes, exact: the drain, the unconfirmed-bytes warnings and the
 * modem's "ARQ traffic queued" read it.  Published with it, for the TCP
 * reactor's BUFFER figure, which must not take the session lock
 * (arq_buffer_bytes_nowait): the same blocks as BUFFER shows them
 * (car_inflight_shown), so the reactor's periodic BUFFER and the FSM's own
 * report agree.  Written only here and in buffer_not_zero.  One per process:
 * the runtime has one session.  NULL: none in flight. */
static _Atomic int g_tx_inflight_pub = 0;
/* The peer's data is still on its way and the application is still there to
 * take it: for the TCP reactor's BUFFER pulse (tnc_buffer_pulse_due), so also
 * without the session lock.  Never set once the host has asked to hang up. */
static _Atomic bool g_rx_open_pub = false;
static void set_tx_inflight(arq_session_t *sess, const car_t *car)
{
    sess->tx_inflight_bytes = car ? (int)car_tx_inflight(car) : 0;
    atomic_store(&g_tx_inflight_pub, car_inflight_shown(car));
    atomic_store(&g_rx_open_pub, car && sess->conn_state == ARQ_CONN_CONNECTED &&
                                 sess->teardown == ARQ_TD_NONE && !sess->host_released &&
                                 car_peer_data_open(car));
}
int arq_fsm_tx_inflight_published(void) { return atomic_load(&g_tx_inflight_pub); }
bool arq_fsm_rx_open_published(void) { return atomic_load(&g_rx_open_pub); }

static void sess_enter_td(arq_session_t *sess, arq_conn_state_t new_state, arq_teardown_t td,
                          uint64_t deadline_ms, arq_event_id_t deadline_event)
{
    HLOGD(LOG_COMP, "conn: %s -> %s",
          arq_conn_state_name(sess->conn_state),
          arq_conn_state_name(new_state));
    /* A linger (ARQ_TD_LINGER) ends with any move: a CALL, a LISTEN OFF (a
     * scanner hopping), a CONNECT of the host's. */
    if (sess->teardown == ARQ_TD_LINGER)
        end_linger(sess, new_state == ARQ_CONN_ACCEPTING   ? "a CALL came" :
                         new_state == ARQ_CONN_DISCONNECTED ? "the host's LISTEN OFF or CONNECT" :
                         arq_conn_state_name(new_state));
    sess->teardown = td;
    if (new_state == ARQ_CONN_CONNECTED && sess->conn_state != ARQ_CONN_CONNECTED)
    {
        sess->host_released  = false;        /* a new session: a new reader */
    }
    if ((new_state == ARQ_CONN_DISCONNECTING || new_state == ARQ_CONN_CALLING) &&
        sess->conn_state != new_state)
    {
        sess->defer_count = 0;          /* a fresh teardown or call: a fresh budget */
    }
    /* The carousel runs only in CONNECTED; its seed lasts until the station is
     * idle, so the teardown still hears its peer. */
    if (new_state != ARQ_CONN_CONNECTED && !(new_state == ARQ_CONN_DISCONNECTING && !car_is_master(sess->car)))
    {
        /* The DISCONNECT exchange after it keeps the carousel's view of the
         * peer (session_ctl_mode): here, not in car_stop, which runs only
         * once the station is idle.  A callee ending the session keeps the
         * carousel running: its DISCONNECT goes in the carousel's slots. */
        if (sess->car_active)
            sess->ctl_floor_at_stop = car_peer_ctl_deaf(sess->car);
        sess->car_active = false;
    }
    if (new_state == ARQ_CONN_DISCONNECTED || new_state == ARQ_CONN_LISTENING)
        car_stop(sess);
    sess->conn_state     = new_state;
    if (new_state != ARQ_CONN_CONNECTED)
        atomic_store(&g_rx_open_pub, false);
    sess->state_enter_ms = time_now_ms();
    sess->deadline_ms    = deadline_ms;
    sess->deadline_event = deadline_event;
    /* The right to complete a session from LISTENING is granted only by the
     * ACCEPT-exhaustion fallback, which sets it right after this call. */
    sess->accept_fallback = false;
    /* The right to key an ACCEPT is earned by hearing a CALL, and it does not
     * survive leaving ACCEPTING. */
    if (new_state != ARQ_CONN_ACCEPTING)
        sess->accept_tx_pending = false;
    /* Back to idle: restore peer_tx_mode to initial_payload_mode (= the
     * broadcast mode) so the payload decoder can receive broadcast frames
     * while LISTENING. */
    if (new_state == ARQ_CONN_DISCONNECTED || new_state == ARQ_CONN_LISTENING)
    {
        sess->peer_tx_mode = sess->initial_payload_mode;
        /* A delayed reply or a lingering retry can still build this
         * session's DISCONNECT. Clear its reading when that ends. */
        if (td != ARQ_TD_REPLYING && td != ARQ_TD_LINGER)
            sess->local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
    }
    /* Nothing is in flight any more -- but BUFFER keeps its count until the
     * host has its DISCONNECTED (enter_idle_after_call), which waits for our
     * reply to the peer's DISCONNECT.  Zeroed here, the count said "all
     * acknowledged" for about a second, of bytes the peer never got, and a
     * host that waits for BUFFER 0 took them as delivered (#834). */
    if (td == ARQ_TD_REPLYING)
        sess->tx_inflight_bytes = 0;
    else if (new_state != ARQ_CONN_CONNECTED && new_state != ARQ_CONN_DISCONNECTING)
        set_tx_inflight(sess, NULL);
}

static void sess_enter(arq_session_t *sess, arq_conn_state_t new_state,
                       uint64_t deadline_ms, arq_event_id_t deadline_event)
{
    sess_enter_td(sess, new_state, ARQ_TD_NONE, deadline_ms, deadline_event);
}

/* The callee ends a carousel session in the carousel's slots (car_io_end),
 * and only then does the carousel run through DISCONNECTING (sess_enter). */
static bool callee_ending(const arq_session_t *sess)
{
    return sess->conn_state == ARQ_CONN_DISCONNECTING && sess->car_active;
}

/* A CONNECT that came during the teardown waits to be placed. */
static bool call_queued(const arq_session_t *sess)
{
    return sess->pending_connect_call[0] != '\0';
}

/* The peer's DISCONNECT is still being answered: its reply or, after it, the
 * host's DISCONNECTED. */
static bool answering_peer_end(const arq_session_t *sess)
{
    return sess->teardown == ARQ_TD_REPLYING || sess->teardown == ARQ_TD_NOTIFYING;
}


static void send_frame(int ptype, int mode, size_t len, const uint8_t *frame,
                       int burst_remaining)
{
    if (!g_cbs.send_tx_frame)
        return;

    /* Pad short frames (e.g. 8-byte control headers) to the modem slot size
     * so the action.frame_size check and fallback buffer path both pass. */
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    size_t slot = tm ? (size_t)tm->payload_bytes : len;
    if (len < slot) {
        uint8_t padded[INT_BUFFER_SIZE];
        memcpy(padded, frame, len);
        memset(padded + len, 0, slot - len);
        write_frame_header(padded, ptype, frame_header_extension(frame[0]));
        g_cbs.send_tx_frame(ptype, mode, slot, padded, burst_remaining);
        return;
    }

    g_cbs.send_tx_frame(ptype, mode, len, frame, burst_remaining);
}

static uint64_t retry_deadline_from_s(const arq_session_t *sess, float seconds)
{
    char my_call[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, NULL, NULL, sizeof(my_call));
    const char *local = sess->local_call[0] ? sess->local_call : my_call;
    int rank = arq_protocol_retry_rank(local, sess->remote_call);
    return arq_protocol_retry_deadline_ms(seconds, rank);
}


/* The application's TX stream: the bytes it has queued and not yet handed to
 * the carousel. */
static int session_tx_backlog(const arq_session_t *sess)
{
    (void)sess;
    return g_cbs.tx_backlog ? g_cbs.tx_backlog() : 0;
}

/* Queued bytes are about to leave the queue, for the carousel or dropped at
 * the end of a session.  The TCP reactor reads the queue and the published
 * count one after the other, at any moment: with the queue empty and the
 * count still to be set, it told the host BUFFER 0 of bytes the peer has not
 * got (specs/notices/BufferZero.tla).  So the count is not 0 meanwhile; the
 * exact one follows in the same dispatch. */
static void buffer_not_zero(void)
{
    if (atomic_load(&g_tx_inflight_pub) == 0)
        atomic_store(&g_tx_inflight_pub, 1);
}

void arq_fsm_tx_dropped_by_host(arq_session_t *sess)
{
    /* As at the end of a dispatch: past CONNECTED the count stays where it is
     * until the host has its DISCONNECTED. */
    if (sess->car_active && sess->conn_state == ARQ_CONN_CONNECTED)
        set_tx_inflight(sess, sess->car);
}

static int session_tx_read(arq_session_t *sess, uint8_t *buf, size_t len)
{
    if (!g_cbs.tx_read)
        return 0;
    if (session_tx_backlog(sess) > 0)
        buffer_not_zero();
    int n = g_cbs.tx_read(buf, len);
    return n > 0 ? n : 0;
}

/* The CALLs on the control mode before the MFSK ones.  One with
 * arq:short_connect: the CALL after a repeat waits out a floor ACCEPT
 * (call_interval_s), so with two the first short CALL ended ~45 s into the
 * call and connected no more often within 60 s than without the short frames
 * (sim, 60 seeds, fade:-9: 3, 3 and 58 of 60 with neither, two and one). */
static int call_fast_slots(void)
{
    return atomic_load(&arq_short_connect) ? 1 : ARQ_CALL_FAST_SLOTS;
}

int arq_call_carrier(const arq_session_t *sess)
{
    if (!sess) return ARQ_CONTROL_MODE;
    /* A station that can only transmit MFSK calls on MFSK from the first
     * CALL: its fast DATAC16 slots would never reach the peer, so its
     * rotation starts where the others' does after them, without the
     * control-mode CALLs. */
    bool mfsk_only = ARQ_TX_MFSK_ONLY;
    /* For a callee that scans: the control mode, which its stay can catch,
     * and now and then the floor, for a path that needs it. */
    if (atomic_load(&arq_call_scanning)) {
        bool floor_turn = sess->call_sends_done % ARQ_CALL_SCAN_FLOOR_EVERY ==
                          ARQ_CALL_SCAN_FLOOR_EVERY - 1;
        return mfsk_only || floor_turn ? arq_floor_mode(arq_get_bw()) : sess->control_mode;
    }
    if (!mfsk_only && sess->call_sends_done < call_fast_slots())
        return sess->control_mode;
    /* The floor of my own bandwidth: the callee answers min(its own, mine),
     * and a BW500 station listens on the 500 Hz floor. */
    int floor = arq_floor_mode(arq_get_bw());
    int n = sess->call_sends_done - (mfsk_only ? 0 : call_fast_slots());
    /* arq:short_connect: the short frames first, then the normal ones, for a
     * callee that does not hear them.  A short burst is 2.4 times shorter than
     * its floor's and decoded 22/30 at -10 dB (SNR3k, Watterson poor) where
     * the floor's decoded 2. */
    if (atomic_load(&arq_short_connect))
    {
        /* RETRIES may leave fewer than four MFSK slots. After the first
         * short CALL keep one ordinary CALL per available floor, in order.
         * TIMER_RETRY already charged the current CALL. */
        bool both = floor != MERCURY_MODE_MFSK_N32 && atomic_load(&arq_call_mfsk500);
        if (n == 1 && sess->tx_retries_left < (both ? 2 : 1))
            return floor;
        if (both && n == 2 && !sess->tx_retries_left)
            return MERCURY_MODE_MFSK_N32;
        /* One carrier at a time: the short frame of my floor's geometry
         * twice, then the floor and the control mode. */
        if (!both)
        {
            int s = floor == MERCURY_MODE_MFSK_N32 ? MERCURY_MODE_MFSK_N32_SC : MERCURY_MODE_MFSK_SC;
            const int r[4] = { s, s, floor, mfsk_only ? floor : sess->control_mode };
            return r[n % 4];
        }
        /* Each once, so that the default 5 CALLs reach the 500 Hz floor: with
         * the 1 kHz short frame twice, a callee without the short frames was
         * never called there and none of 60 connected at -15 dB (sim; 59 so). */
        const int r[4] = { MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC, floor, MERCURY_MODE_MFSK_N32 };
        return r[n % 4];
    }
    /* At 500 Hz, or wider with arq:call_mfsk500 off: the floor and the
     * control mode in turn.  On air (KG9NI calling K7EK, 2026-11-22) K7EK
     * scanned four channels, 16.7 s on each; every 27 s CALL of KG9NI's fell
     * where it could not be caught, and they took 133 s of the 300. */
    if (floor == MERCURY_MODE_MFSK_N32 || !atomic_load(&arq_call_mfsk500))
        return mfsk_only || n % 2 == 0 ? floor : sess->control_mode;
    /* Wider than 500 Hz, the 500 Hz MFSK too, after the floor: every
     * listener decodes it (#451), ~3 dB below the 1 kHz floor, and a
     * session connected on it keeps it as its floor (session_floor_mode).
     * In the Go harness a BW500 session completed at -15..-17 dB on white
     * noise and -13/-14 dB under CCIR Moderate, where a BW2300 one never
     * connected.  Twice for each floor CALL, and no more control-mode
     * CALLs: in the connect sim (60 seeds) floor, 500 Hz, 500 Hz connected
     * as often and as fast as floor, 500 Hz, control mode wherever that
     * did, and more often under fading (-13 dB 59 vs 52, -14 dB 56 vs 43,
     * -15 dB 49 vs 34 of 60); the control-mode CALL added nothing, and the
     * 500 Hz CALL first cost every -9..-13 dB connect 27 s. */
    return n % 3 == 0 ? floor : MERCURY_MODE_MFSK_N32;
}

/* The carrier an ACCEPT to my last CALL may come back on: the CALL's own, or
 * my floor for a repeat on the control mode, which the callee may answer there
 * (accept_carrier).  The first CALL is no repeat. */
static int call_answer_carrier(const arq_session_t *sess)
{
    if (mercury_mode_is_mfsk(sess->call_carrier) || sess->call_sends_done < 2)
        return sess->call_carrier;
    return arq_floor_mode(arq_get_bw());
}

/* How long after my last CALL ends the next one is due: the call interval of
 * the carrier its ACCEPT may come back on (call_answer_carrier), not of the
 * CALL's own.  An ACCEPT on the floor to a repeat on the control mode is a
 * 13.5 s frame (26 s at 500 Hz): the control mode's 8 s interval keyed the
 * next CALL over it, held back only while a decoder of ours was on it
 * (call_must_wait), and at the SNR that wants the floor one seldom is.  On
 * air (KG9NI calling K7EK, 1.9.23, 2026-11-10) 5 of K7EK's 6 floor ACCEPTs
 * were keyed over, 3.7-4.9 s of each; no ACCEPT on the control mode got
 * through, so the floor's was the one that could have. */
static bool call_held_for_rival(arq_session_t *sess);
static void log_rival_hold(const arq_session_t *sess, bool extended);
static void fsm_calling(arq_session_t *sess, const arq_event_t *ev);

static float call_interval_s(const arq_session_t *sess)
{
    /* To a callee that scans, soon after a control-mode CALL: an ACCEPT on
     * either carrier is arriving by then and holds the next one
     * (ARQ_CALL_SCAN_INTERVAL_S; call_must_wait).  Not before a floor CALL
     * (the next one's carrier: this one is counted), which must find the
     * callee listening, not keying a floor ACCEPT we did not catch. */
    if (atomic_load(&arq_call_scanning) && !mercury_mode_is_mfsk(sess->call_carrier) &&
        !mercury_mode_is_mfsk(arq_call_carrier(sess)) &&
        atomic_load(&arq_callint_override_s) <= 0.0f)
        return ARQ_CALL_SCAN_INTERVAL_S +
               (sess->call_sends_done % 2 == 0 ? ARQ_CALL_SCAN_STEP_S : 0.0f);
    return arq_protocol_call_interval_for_mode_s(call_answer_carrier(sess));
}

/* The callee's carrier for an ACCEPT to this CALL, of a session it has
 * answered already: the CALL's own, except a repeat on the control mode.  That
 * one says the caller heard none of our ACCEPTs there -- a weak return path:
 * on air (2026-10-21, sBitx calling an IC-7100) 0 of 3 DATAC16 ACCEPTs
 * arrived and every MFSK one did, and the caller's MFSK CALL then cost 22 s
 * more.  Answered on the floor the caller listens on after a repeat
 * (call_answer_carrier), if that is the session's floor too. */
static int accept_carrier(const arq_session_t *sess, const arq_event_t *ev)
{
    int floor = arq_floor_mode(ev->bw_hz);
    /* (The bandwidth's floor, not sess->floor_mode: an ACCEPT of ours on the
     * 500 Hz MFSK, to a wider caller's CALL there, made that the session's.) */
    /* Not twice running: the caller's floor CALL after this one gets ours
     * on the floor anyway, and the control mode between is the fast path's
     * second chance.  (It was also there because the caller keyed over a
     * floor ACCEPT its decoders missed; it now waits one out,
     * call_interval_s, and specs/connect's Mut_noalt connects too.) */
    if (mercury_mode_is_mfsk(ev->mode) || floor != arq_floor_mode(arq_reported_bandwidth_hz()) ||
        sess->call_rx_mode == floor)
        return ev->mode;
    return floor;
}

/* Say why the ACCEPT to this CALL goes where it does, when that is the floor:
 * the CALL came on it, or it repeated one on the control mode, which
 * accept_carrier answers on the floor, where such a caller listens.  Logged
 * here, where the CALL is at hand; the ACCEPT goes out one guard later. */
static void log_accept_carrier(const arq_session_t *sess, const arq_event_t *ev)
{
    if (!mercury_mode_is_mfsk(sess->call_rx_mode))
        return;
    if (mercury_mode_is_mfsk(ev->mode))
        HLOGI(LOG_COMP, "CALL from %s on the MFSK floor: the ACCEPT goes there too",
              ev->remote_call);
    else
        HLOGI(LOG_COMP, "CALL from %s repeated on the control mode: the ACCEPT goes "
              "on the MFSK floor, where a repeating caller listens", ev->remote_call);
}

/* Does the ACCEPT go out, on the carrier chosen for it (call_rx_mode)?  Not
 * from a station that transmits only MFSK where that is the control mode:
 * it stays silent there, and answers the caller's next CALL, which the
 * caller sends on the floor or, a repeat, listens for there
 * (call_answer_carrier).  On the floor to a first CALL, the ACCEPT outlasts
 * the call interval and the caller, listening on the control mode only,
 * keys its repeat over it (specs/connect/ConnectCarrier.tla, MfskTx). */
static bool accept_keys(const arq_session_t *sess)
{
    return !ARQ_TX_MFSK_ONLY || mercury_mode_is_mfsk(sess->call_rx_mode);
}

/* Is this CALL too old to answer?  An ACCEPT goes one channel guard after
 * the CALL it answers, in the gap the caller opened by dropping PTT; for a
 * CALL decoded late the gap is partly or wholly gone, and an ACCEPT keyed
 * then may run into the caller's next keydown.  Not answered, then, when:
 *   - it decoded later than its mode's decode bound (car_decode_bound_ms,
 *     R4 in docs/CAROUSEL-TURNS.md, the carousel's rule for its frames);
 *   - or it decoded while we are keyed: half duplex, its audio came in before
 *     our keydown, so its gap is already behind the ACCEPT we are sending,
 *     and another could start only when ours ends.  tx_active follows the
 *     radio's PTT (ptt_event_inject in arq.c), so any keydown counts, not
 *     only this session's ACCEPT (a CQ, a broadcast): the radio is keyed
 *     all the same, and the CALL's gap is gone all the same.
 * Of the two, the keyed check is the one that fired on air (below); the age
 * check covers a late CALL decoded after our keydown is over.
 * On air (K7EK <- N3MEL-7, BW500, 2026-11-13 14:55): an MFSK500 CALL
 * decoded 3.9 s late (decoder backlog) while K7EK's ACCEPT to the caller's
 * newer DATAC16 CALL was on the air drew a second, 26 s ACCEPT straight
 * after it, where the caller would send its first frame or next CALL.
 * The CALL still says the caller is there: PENDING again, and the retries
 * restart.  Its next CALL, decoded on time, is answered. */
static bool call_too_late(const arq_session_t *sess, const arq_event_t *ev)
{
    uint32_t bound = car_decode_bound_ms(ev->mode);
    if (ev->rx_age_ms > bound || sess->tx_active) {
        HLOGI(LOG_COMP, "CALL from %s %s: not answered, its gap has gone (the next CALL is)",
              ev->remote_call,
              sess->tx_active ? "decoded while we are keyed" : "decoded too late");
        HLOGD(LOG_COMP, "late CALL: age %u ms (bound %u ms), keyed %d",
              (unsigned)ev->rx_age_ms, (unsigned)bound, (int)sess->tx_active);
        return true;
    }
    return false;
}

/* The ACCEPT names the caller's start rung and says whether we hear it below
 * the control mode (then the rung is the floor).  A floor-only caller's first
 * control from us would otherwise be its only way to learn that, and at the
 * floor we answer with patterns, which carry no bits: a 1 KB transfer went by
 * without one, and its DISCONNECT then went out on a mode we could not hear
 * (harness, forward below DATAC16). */
static int accept_level(const arq_session_t *sess)
{
    return sess->car_ctl_deaf ? 0 : sess->car_rx_level;
}

static int session_floor_mode(const arq_session_t *sess);

/* The callee's wait, from the end of its ACCEPT, for the caller's first
 * round: on the 500 Hz floor that round is a frame 13.5 s longer than on the
 * 1 kHz one. */
static uint64_t accept_rx_window_ms(const arq_session_t *sess)
{
    int call_mode = sess->call_rx_mode;
    if (!mercury_mode_is_mfsk(call_mode))
        return ARQ_ACCEPT_RX_WINDOW_MS;
    /* After a short ACCEPT the caller's frames come on the session's floor,
     * as after a floor one. */
    if (mercury_mode_is_mfsk_sc(call_mode))
        call_mode = session_floor_mode(sess);
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(call_mode),
                            *t1 = arq_protocol_mode_timing(MERCURY_MODE_MFSK);
    float longer_s = tm && t1 ? tm->frame_duration_s - t1->frame_duration_s : 0.0f;
    return ARQ_ACCEPT_RX_WINDOW_FLOOR_MS + (uint64_t)(longer_s * 1000.0f + 0.5f);
}

static void send_call_accept(arq_session_t *sess, bool is_accept)
{
    uint8_t frame[INT_BUFFER_SIZE];
    int n;
    /* Read shared arq_conn through the locked accessors (g_conn_lock):
     * this runs on the FSM/event-loop thread while handle_cmd may be writing
     * my_call_sign/bw from the command-bridge thread. */
    char my_call[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, NULL, NULL, sizeof(my_call));
    int bw_hz = is_accept ? arq_reported_bandwidth_hz() : arq_get_bw();
    /* a CALL's encryption offer is its session id's low bit (ARQ_EV_APP_CONNECT) */
    bool crypto = is_accept && g_cbs.crypto_negotiate &&
                  g_cbs.crypto_negotiate(ARQ_NEG_ACCEPT_OUT, sess->remote_call, sess->session_id, false);
    bool compress = g_cbs.compression_negotiate &&
                    g_cbs.compression_negotiate(is_accept ? ARQ_NEG_ACCEPT_OUT : ARQ_NEG_CALL_TX,
                                                sess->remote_call, sess->session_id, false);
    if (is_accept)
    {
        /* The callsign the caller dialed: a station answering on a secondary
         * callsign is matched on that one's CRC. */
        const char *called = sess->local_call[0] ? sess->local_call : my_call;
        n = arq_protocol_build_accept(frame, sizeof(frame), sess->session_id,
                                      called, sess->remote_call, bw_hz,
                                      accept_level(sess), sess->car_ctl_deaf,
                                      sess->car_call_snr,
                                      sess->car_nonce, ARQ_TX_MFSK_ONLY, crypto, compress);
        /* The ACCEPT is the carousel's first poll: from here the caller's
         * frames carry the session seed, and its first round comes on the rung
         * the ACCEPT names. */
        car_set_seed(sess, car_seed(sess, false));
        sess->peer_tx_mode = sess->car_rx_level == 0 ? sess->floor_mode
                                                     : car_bw_level_mode(arq_reported_bandwidth_hz(), sess->car_rx_level);
    }
    else
        n = arq_protocol_build_call(frame, sizeof(frame), sess->session_id,
                                    my_call, sess->remote_call, bw_hz,
                                    ARQ_TX_MFSK_ONLY, compress);
    if (n > 0)
    {
        /* A CALL escalates to the MFSK floor once the fast slots are spent; an
         * ACCEPT answers on the carrier the CALL came on, so the two ends
         * never disagree about it.  A station that transmits only MFSK
         * sends both on MFSK (arq_call_carrier, accept_keys). */
        int mode = is_accept ? (sess->call_rx_mode > 0 ? sess->call_rx_mode : sess->control_mode)
                             : arq_call_carrier(sess);
        /* PSKC spans 1300 Hz. Both control carriers are heard in
         * parallel, so a narrow station can still answer on DATAC16. */
        if (is_accept && mode == ARQ_CONTROL_MODE_FAST && bw_hz == ARQ_BANDWIDTH_NARROW_HZ)
            mode = sess->call_rx_mode = ARQ_CONTROL_MODE;   /* the connect log names the ACCEPT's carrier */
        if (!is_accept) {
            sess->call_carrier = mode;
            sess->call_sends_done++;
            /* An ACCEPT to an MFSK CALL, or to a repeat, comes back on MFSK:
             * listen for it. */
            int answer = call_answer_carrier(sess);
            if (mercury_mode_is_mfsk(answer))
                sess->peer_tx_mode = answer;
        }
        /* Why an ACCEPT goes on the floor is logged where the CALL is at
         * hand (log_accept_carrier): the CALL came on it, or a repeat on the
         * control mode moved it there. */
        if (mode != sess->control_mode)
        {
            if (is_accept)
                HLOGI(LOG_COMP, "ACCEPT on the MFSK floor%s",
                      mercury_mode_is_mfsk_sc(mode) ? " (a short frame)" : "");
            else if (mercury_mode_is_mfsk_sc(mode))
                HLOGI(LOG_COMP, "CALL on the %s MFSK, a short frame (the fast CALLs went unanswered)",
                      mode == MERCURY_MODE_MFSK_N32_SC ? "500 Hz" : "1 kHz");
            else if (mode == MERCURY_MODE_MFSK_N32 && arq_floor_mode(arq_get_bw()) != mode)
                HLOGI(LOG_COMP, "CALL on the 500 Hz MFSK (deep floor: the wider CALLs went unanswered)");
            else
                HLOGI(LOG_COMP, "CALL on the MFSK floor (the fast CALLs went unanswered)");
        }
        send_frame(PACKET_TYPE_ARQ_CALL2, mode, (size_t)n, frame, 0);
    }
    else
        /* Almost always an over-long callsign: the 10-byte SRC slot holds ~14
         * characters at ~5.25 bits each.  The encoder refuses rather than
         * truncating (a truncated arithmetic code decodes to a DIFFERENT
         * callsign), so say why — otherwise this is a CALL that never goes out
         * and a session that retries against silence. */
        HLOGW(LOG_COMP, "%s not sent: cannot encode callsign '%s' (too long?)",
              is_accept ? "ACCEPT" : "CALL", my_call);
}

/* The mode for the session's own control frames (DISCONNECT and the rest):
 * MFSK to a peer the carousel says hears us below the control mode.  On air
 * (car20, gateway at 2 %) the gateway's DISCONNECTs went on DATAC16 to an
 * estacao2 that could not hear them; estacao2 polled a closed session until
 * its uucico was killed. */
static int session_ctl_mode(const arq_session_t *sess)
{
    /* The watchdog's DISCONNECT goes where the peer is sure to be listening:
     * its control decoder always runs, and it reaches the floor only after 90 s
     * of silence of its own.  On the floor, a peer still hearing our polls
     * never decoded it (one-way link, real engines).  A station that
     * transmits MFSK only keeps to its floor. */
    if (arq_td_lost(sess) && !ARQ_TX_MFSK_ONLY)
        return sess->control_mode;

    if (!sess->car)
        return ARQ_TX_MFSK_ONLY ? sess->floor_mode : sess->control_mode;
    bool deaf = sess->car_active ? car_peer_ctl_deaf(sess->car) : sess->ctl_floor_at_stop;
    return (deaf || ARQ_TX_MFSK_ONLY) ? sess->floor_mode : sess->control_mode;
}

/* The session's DISCONNECT: the one control frame a session sends outside
 * the carousel (plain CRC, so a peer that has dropped the seed still hears
 * it).  copies: that many back to back, in one keydown. */
static void send_disconnect_on(arq_session_t *sess, int mode, int copies, bool for_session)
{
    uint8_t frame[INT_BUFFER_SIZE];
    uint8_t snr_raw = 0;
    /* The event loop can run again before the TX worker keys. Keep the
     * scanner held across that gap, including on a later retry. */
    if (sess->conn_state == ARQ_CONN_DISCONNECTING)
        sess->teardown = arq_td_lost(sess) ? ARQ_TD_LOST_QUEUED : ARQ_TD_QUEUED;
    if (sess->local_snr_x10 != ARQ_SNR_X10_UNKNOWN)
        snr_raw = arq_protocol_encode_snr((float)sess->local_snr_x10 / 10.0f);
    int n = arq_protocol_build_disconnect(frame, sizeof(frame), sess->session_id, snr_raw);
    if (n <= 0)
        return;
    _Static_assert(ARQ_FRAME_HDR_SIZE + CAR_RECEIPT_BYTES == ARQ_CONTROL_FRAME_SIZE,
                   "the receipt must fit a control frame");
    if (for_session && sess->disc_receipt[0] && !arq_td_lost(sess) &&
        !car_failed(sess->car) && g_cbs.allow_disc_receipt && g_cbs.allow_disc_receipt()) {
        memcpy(frame + n, sess->disc_receipt, CAR_RECEIPT_BYTES);
        n += CAR_RECEIPT_BYTES;
    }
    for (int i = copies - 1; i >= 0; i--)
        send_frame(PACKET_TYPE_ARQ_CONTROL, mode, (size_t)n, frame, i);
}

static void send_disconnect_frames(arq_session_t *sess, int copies)
{
    send_disconnect_on(sess, session_ctl_mode(sess), copies, sess->car_session);
}

static void send_disconnect_frame(arq_session_t *sess)
{
    send_disconnect_frames(sess, 1);
}

/* How many copies a DISCONNECT that is never retried goes in: ABORT's, and
 * the one a quiet peer gets (tx_retries_left 0 at its first send).
 *
 * Two, back to back in its one keydown, on the control mode to a peer that
 * hears it only marginally (car_peer_hears_ctl_marginal: below -3 dB as it
 * last reported).  On air (2026-11-15) an ABORT's one DISCONNECT on DATAC16
 * was lost twice, and the peer sat out its 240 s watchdog each time: K7EK's
 * to KG9NI, which heard K7EK's DATAC16 at -8 to -9 dB, and VE4KLM's to K7EK,
 * heard at -3 to -9 dB.  Neither peer was below the control mode as the
 * carousel reckons it (session_ctl_mode), so the floor was not used.  A
 * second copy is 3.7 s more on the air; the peer's control decoder, which
 * always runs, takes whichever arrives.  Not the floor instead: in a session
 * the peer's payload decoder is bound to the rung it expects, and hears a
 * floor frame only when that is the floor.
 *
 * One otherwise.  To a peer that hears us well the first copy arrives, and
 * the peer's answer to it would key over the second (sim: 650 ms both
 * keyed), losing a caller the answer it waits for.  On the floor it is
 * already about 10 dB deeper, and a second MFSK frame would hold the channel
 * 13.5 s more (26 s at 500 Hz).
 *
 * Two as well from a caller ending over encryption (ARQ_TD_TELL_TWICE), off the
 * floor: no linger tells a callee that missed it, which holds its host on
 * PENDING, or sits in the session to its watchdog.  Not retried instead: a
 * callee still in ACCEPTING does not answer a DISCONNECT, so every retry
 * would go out, 40 s of keying on the floor and 81 s at 500 Hz (#893
 * review). */
static int unretried_disconnect_copies(const arq_session_t *sess)
{
    /* The link has just failed: how well the peer hears us is not known. */
    if (arq_td_lost(sess))
        return 2;
    if (session_ctl_mode(sess) != sess->control_mode || !sess->car)
        return 1;
    if (sess->teardown == ARQ_TD_TELL_TWICE)
        return 2;
    /* Until the carousel starts, its storage still belongs to the last
     * session. Its peer's report cannot justify repeating this refusal. */
    return sess->car_session && car_peer_hears_ctl_marginal(sess->car) ? 2 : 1;
}

/* The air time of a DISCONNECT that is never retried, all its copies. */
static uint64_t unretried_disconnect_air_ms(const arq_session_t *sess)
{
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(session_ctl_mode(sess));
    uint64_t air = tm ? (uint64_t)(tm->frame_duration_s * 1000.0f) : 4400;
    return air * (uint64_t)unretried_disconnect_copies(sess);
}


/* ======================================================================
 * Level 1 FSM per-state handlers
 * ====================================================================== */


/* Is the peer transmitting right now, as far as this station can tell?
 *
 * Two independent signals, because neither is sufficient alone:
 *
 *  - A decoder holding sync on an incoming burst.  Precise when available --
 *    it means a frame in a waveform we are listening for is actually arriving.
 *  - Energy on the channel, via the busy detector.  Coarser, but it sees
 *    transmissions sync cannot: the acquisition window before sync is
 *    established, a mode neither decoder happens to be bound to, and a burst
 *    too weak to sync on at all.  Optional -- the detector is off unless the
 *    station enables it, so this is an improvement when present, not a
 *    dependency.
 *
 * What neither covers: if the peer's signal cannot be heard at all -- a deep
 * fade, or simply too little SNR to detect -- then no amount of
 * listen-before-talk helps, and the collision happens.  That is the hidden
 * transmitter problem and it is not solvable by listening; the carousel's
 * answer is turns the caller times and the callee answers in slots
 * (docs/CAROUSEL-ARQ.md).  So this check reduces the collision rate; it does
 * not eliminate it. */
static int decoder_hears_frame(const arq_session_t *sess);
/* By what sign (CAR_KEYED_*), 0: none. */
static int peer_is_transmitting(const arq_session_t *sess)
{
    if (g_cbs.channel_busy && g_cbs.channel_busy())
        return CAR_KEYED_BUSY;
    return decoder_hears_frame(sess);
}

int arq_fsm_channel_keyed(const arq_session_t *sess) { return peer_is_transmitting(sess); }

/* The keydown on the air now, if any, is the one that tells the peer the
 * session is over: our DISCONNECT, its teardown having keyed it (a retry of
 * the caller's is one too), or our reply to the peer's.  ABORT leaves it to
 * finish (arq.c): cut, it was the session's last word lost.  On air, K7EK
 * 2026-11-24 20:30:34Z, BPQ32's ABORT came 3.7 s into a 26.5 s MFSK500
 * DISCONNECT, the cut left nothing KG9NI could decode, and KG9NI, which had
 * heard K7EK's application hang up, sat out its 240 s watchdog.  A
 * lingering callee's DISCONNECT, keyed again for a caller still polling, is
 * one too. */
bool arq_fsm_keydown_tells_peer(const arq_session_t *sess)
{
    return (sess->conn_state == ARQ_CONN_DISCONNECTING &&
            (sess->teardown == ARQ_TD_QUEUED || sess->teardown == ARQ_TD_SENT)) ||
           sess->teardown == ARQ_TD_NOTIFYING ||
           (sess->teardown == ARQ_TD_LINGER && sess->tx_retries_left < ARQ_LINGER_REPLIES);
}

/* An idle caller uses TIMER_RETRY for its queued DISCONNECT; a
 * callee uses it to hear another DISCONNECT. Taking a CALL clears
 * call_sends_done before installing any callee timer. */
static bool late_reply_queued(const arq_session_t *sess)
{
    return (sess->conn_state == ARQ_CONN_LISTENING || sess->conn_state == ARQ_CONN_DISCONNECTED) &&
           sess->teardown == ARQ_TD_NONE && sess->call_sends_done > 0 &&
           sess->deadline_ms != UINT64_MAX && sess->deadline_event == ARQ_EV_TIMER_RETRY;
}

bool arq_fsm_finished(const arq_session_t *sess)
{
    return (sess->conn_state == ARQ_CONN_LISTENING ||
            sess->conn_state == ARQ_CONN_DISCONNECTED) &&
           sess->teardown == ARQ_TD_NONE && sess->crc_seed == 0 &&
           /* the DISCONNECT due for a stale ACCEPT (fsm_listening); a
            * TIMER_RETRY left by an ACCEPT fallback already ended is not */
           !(sess->deadline_ms != UINT64_MAX && sess->deadline_event == ARQ_EV_TIMER_ACK) &&
           (!late_reply_queued(sess) || time_now_ms() >= sess->deadline_ms) &&
           !call_queued(sess);
}

bool arq_fsm_notice_owed(const arq_session_t *sess)
{
    switch (sess->conn_state)
    {
    case ARQ_CONN_CALLING:
    case ARQ_CONN_ACCEPTING:
    case ARQ_CONN_CONNECTED:
    case ARQ_CONN_DISCONNECTING:
        return true;
    default:
        /* DISCONNECTED, answering the peer's DISCONNECT: the notice goes once
         * the reply is out (TX_COMPLETE in fsm_disconnected). */
        return answering_peer_end(sess);
    }
}

/* The first signal alone: one of our decoders is on a frame. */
static int decoder_hears_frame(const arq_session_t *sess)
{
    uint64_t now = time_now_ms();
    /* A decoder in sync now first: it is a frame on the air, where a caught
     * preamble or a NAV header only reserves the airtime one announced, and
     * the carousel ends a reservation nothing live renews (defer_if_busy). */
    if (sess->last_rx_sync_ms != 0 &&
        (now < sess->last_rx_sync_ms ||          /* clock went backwards; treat as busy */
         now - sess->last_rx_sync_ms < (uint64_t)ARQ_CHANNEL_SYNC_HOLD_MS))
        return CAR_KEYED_SYNC;
    if (now < sess->rx_frame_busy_until_ms)
        return CAR_KEYED_PREAMBLE;   /* a frame whose preamble was caught: see arq_note_rx_preamble */
    if (now < sess->nav_busy_until_ms)
        return CAR_KEYED_NAV;        /* its NAV header was heard: see arq_note_rx_nav */
    return 0;
}


/* Return to the pre-call idle status after an ARQ call ends: LISTENING if the
 * app has listen mode enabled, otherwise DISCONNECTED.  The connection status
 * is torn down only by the end of a call (or a TCP-client disconnect) and
 * always returns to where it was before the call rather than getting stuck. */
static void enter_idle_after_call(arq_session_t *sess)
{
    sess->disc_req_ms = 0;
    sess_enter(sess,
               sess->listen_enabled ? ARQ_CONN_LISTENING : ARQ_CONN_DISCONNECTED,
               UINT64_MAX, ARQ_EV_TIMER_RETRY);
}

/* Tell the host a session ended -- unless it has already asked for the next
 * call.  Every end-of-session notice goes through here, on every path (peer
 * ack, timeout, drain deadline, retry exhaustion, peer-initiated disconnect),
 * because a CONNECT deferred behind the teardown must not be followed by the
 * OLD session's DISCONNECTED: arriving after the host's new CONNECT, it reads
 * as "your call failed".  The call's own outcome is the next status the host
 * sees.  Skipping the callback also leaves the new call's addresses and TX
 * queue alone (arq.c's disconnect callback clears both). */
static void notify_session_ended(arq_session_t *sess)
{
    if (call_queued(sess))
        return;
    /* arq.c drops what is queued just before it says DISCONNECTED, and the
     * host may still write until then: whatever the queue holds now.  The
     * caller goes idle next, which sets the count to 0. */
    buffer_not_zero();
    if (g_cbs.notify_disconnected)
        g_cbs.notify_disconnected(false);
}

/* The reply to the peer's DISCONNECT, if it is still owed: an ACK pattern.
 * 0.64 s on the air where a DISCONNECT frame is 3.7 s (13.5 s at the floor),
 * and heard ~10 dB deeper; the peer, its DISCONNECT out, expects one
 * (arq_fsm_expect_pattern).  The session id it lacks is not needed: only
 * an end that has already sent its DISCONNECT takes one as the answer. */
static void send_disconnect_reply(arq_session_t *sess)
{
    if (sess->teardown != ARQ_TD_REPLYING)
        return;
    sess->teardown = ARQ_TD_NOTIFYING;
    if (g_cbs.send_pattern)
        g_cbs.send_pattern(CAR_PATTERN_ACK);
    else
        send_disconnect_frame(sess);
    /* A queued CONNECT can follow directly, without another idle state. */
    sess->local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
}

/* ======================================================================
 * Carousel data plane
 *
 * CONNECTED runs datalink_arq/carousel.c.  The ACCEPT is the carousel's first
 * poll.  Its frames carry the session in their CRC (crc_seed). Check the
 * matched seed again at dispatch: the session can change while queued.
 * ====================================================================== */


/* Lingering, our DISCONNECT has gone again (linger_heard): a caller that
 * heard it answers with an ACK pattern keyed by the seed we keep, and leaves. */
static bool linger_answered(const arq_session_t *sess)
{
    return sess->teardown == ARQ_TD_LINGER && sess->tx_retries_left < ARQ_LINGER_REPLIES;
}

bool arq_fsm_expect_pattern(const arq_session_t *sess, uint64_t now)
{
    (void)now;
    /* My DISCONNECT is out: the answer is an ACK pattern (send_disconnect_reply). */
    if (sess->conn_state == ARQ_CONN_DISCONNECTING && arq_td_out(sess))
        return true;
    /* ...or, lingering, it has gone again: a caller that heard it answers so. */
    if (linger_answered(sess) && !sess->tx_active)
        return true;
    return sess->car_active && sess->car && car_expect_pattern(sess->car);
}

/* The peer answered my DISCONNECT. */
static void disconnect_answered(arq_session_t *sess)
{
    HLOGI(LOG_COMP, "Disconnect finalized (peer ack)");
    notify_session_ended(sess);   /* silent if a call is queued behind it */
    if (g_timing) arq_timing_record_disconnect(g_timing, "peer_ack");
    enter_idle_after_call(sess);
}

/* Silence after which the peer is gone -- idle or not.  An idle caller polls
 * about once a minute (the 60 s backoff and the exchange), and when a poll
 * goes unanswered it asks again 3 s after it gives up on the answer
 * (carousel.c, m_decide_recv): a try every 15 s above the floor, 24-35 s at
 * the floor with DATAC16 control, 37 s with MFSK control (sim, frames lost).
 * So 240 s is a run of polls lost, not two or three at the backoff.  It used
 * to apply only with data in flight, and an idle session whose peer had left
 * polled it for ever (#384: 10 min, until the operator aborted). */
#define ARQ_CAR_PEER_LOST_MS 240000
/* Silence after which a DISCONNECT is not worth repeating: the peer misses
 * one, and its own lost-peer watchdog ends the session (#384: three tries,
 * 61 s, for a peer gone 10 min). */
#define ARQ_CAR_PEER_QUIET_MS 120000

/* When the lost-peer watchdog ends the session: ARQ_CAR_PEER_LOST_MS after
 * the last thing heard, or on the caller not before car_recover_by_ms (#623:
 * my silence has to have moved my control to the floor, even past 240 s
 * with a long silence_fallback_s; the callee may listen at the floor only
 * S_FALLBACK_MS after my last frame before the move, and my next floor
 * poll has to have reached it), and on the callee
 * not before its own car_recover_by_ms (the caller's silence counts from my
 * last keydown, which may end a 27 s MFSK keydown after the last frame I
 * heard, and its floor poll has to have reached me) -- and then, if the
 * callee's answer to a keydown of mine already on the air by that mark is
 * still due, once that answer's slot is over.
 * So a caller that heard only the ACCEPT may outlast the callee's
 * 240 s decoder fallback: the callee never joined the carousel.
 * At the floor an answer is a 27 s keydown, and the 240 s fell inside it: on
 * NW8L's IONOS MPD at -10 dB (1.9.23, BW500) the caller polled at the floor,
 * the callee keyed its answer at once, and the session ended 6 s before the
 * frame was through, the file never sent.  Only a keydown that ended by the
 * mark: one keyed after it is not waited for, so a caller asking again and
 * again does not hold the session open. */
static uint64_t car_lost_at(const arq_session_t *sess)
{
    uint64_t at = sess->car_last_rx_ms + ARQ_CAR_PEER_LOST_MS;
    /* ...and not before my control, moved to the floor by my silence, has
     * had a poll there that the callee listens for (car_recover_by_ms, #623). */
    uint64_t rec = car_recover_by_ms(sess->car);
    if (rec > at) at = rec;
    uint64_t due = car_answer_due_ms(sess->car, at);
    return due > at ? due : at;
}

static bool car_peer_quiet(const arq_session_t *sess, uint64_t now)
{
    return sess->car_session && now - sess->car_last_rx_ms >= ARQ_CAR_PEER_QUIET_MS;
}

/* Silence after which a callee that has said its application hung up (M_END)
 * is gone.  Its last bytes, still to come, get what the callee itself gives
 * them: a callee hanging up with data held drains it for the configured drain
 * timeout or the carousel's budget for its rung, whichever is longer (the
 * APP_DISCONNECT case in fsm_connected_carousel).  Waiting less, the caller
 * would end while the callee still delivers, and a fade shorter than the
 * callee's drain would drop a frame that was coming.  The budget (78-131 s by
 * rung today) is past the 45 s default, so the timeout decides only when it
 * is configured longer (disconnect_drain_timeout_s), or if the budget
 * shrinks.  Counted from the last frame heard, which comes after the callee's
 * hang-up, so the caller never ends first; at most ARQ_CAR_PEER_QUIET_MS,
 * past which a DISCONNECT is not worth repeating either.  It used to be the
 * lost-peer watchdog, 240 s, on a session both applications had left (on
 * air, N3JXB -> KG9NI-1, 1.9.22: the M_END at 14:36:03, nine polls
 * unanswered, dropped at 14:40:03). */
static uint64_t car_peer_end_wait_ms(const arq_session_t *sess)
{
    uint64_t w = (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000ULL;
    uint64_t car_budget = car_drain_budget_ms(sess->car);
    if (car_budget > w) w = car_budget;
    return w < ARQ_CAR_PEER_QUIET_MS ? w : ARQ_CAR_PEER_QUIET_MS;
}

static void car_io_keydown(void *ctx, const car_frame_t *fr, int n)
{
    arq_session_t *sess = ctx;
    static arq_keydown_t kd;          /* event-loop thread; the callee copies */
    kd.n = n > ARQ_KEYDOWN_FRAMES ? ARQ_KEYDOWN_FRAMES : n;
    kd.crc_seed = sess->crc_seed;
    kd.nav = car_wants_nav(sess->car);
    for (int i = 0; i < kd.n; i++)
    {
        kd.f[i].mode   = fr[i].mode;
        kd.f[i].gap_ms = fr[i].gap_ms;
        kd.f[i].len    = fr[i].len <= ARQ_KEYDOWN_FRAME_MAX ? fr[i].len : ARQ_KEYDOWN_FRAME_MAX;
        memcpy(kd.f[i].bytes, fr[i].bytes, kd.f[i].len);
    }
    if (g_cbs.send_keydown)
        g_cbs.send_keydown(&kd);
    if (g_timing)
    {
        uint64_t now = time_now_ms();
        g_timing->frames_tx += (uint64_t)kd.n;
        arq_timing_record_turn(kd.n,
                               sess->car_last_rx_ms ? (int64_t)(now - sess->car_last_rx_ms) : -1,
                               sess->last_tx_end_ms ? (int64_t)(now - sess->last_tx_end_ms) : -1);
    }
}

static void car_io_bind_rx(void *ctx, int mode) { ((arq_session_t *)ctx)->peer_tx_mode = mode; }

static void car_io_pattern(void *ctx, int kind)
{
    (void)ctx;
    if (g_cbs.send_pattern)
        g_cbs.send_pattern(kind == CAR_PATTERN_BREAK ? ARQ_PATTERN_BREAK : ARQ_PATTERN_ACK);
}
static int peer_is_transmitting(const arq_session_t *sess);
static int car_io_peer_keyed(void *ctx) { return peer_is_transmitting((arq_session_t *)ctx); }

static size_t car_io_tx_read(void *ctx, uint8_t *buf, size_t max)
{
    int n = session_tx_read((arq_session_t *)ctx, buf, max);
    if (n > 0 && g_timing) arq_timing_record_car_tx(g_timing, n);
    return n > 0 ? (size_t)n : 0;
}

static size_t car_io_tx_read_app(void *ctx)
{
    (void)ctx;
    int n = g_cbs.tx_read_app ? g_cbs.tx_read_app() : 0;
    return n > 0 ? (size_t)n : 0;
}

static size_t car_io_tx_pending(void *ctx)
{
    int n = session_tx_backlog((arq_session_t *)ctx);
    return n > 0 ? (size_t)n : 0;
}

static void car_io_deliver(void *ctx, const uint8_t *buf, size_t len)
{
    arq_session_t *sess = ctx;
    /* Nothing reaches an application that has already ended the session (see
     * deliver_rx_checked). */
    if (!sess->host_released && g_cbs.deliver_rx_data)
    {
        g_cbs.deliver_rx_data(buf, len);
        if (g_timing) arq_timing_record_car_rx(g_timing, (int)len);
    }
}

/* BUFFER is what the peer has not confirmed: the application's queue plus
 * the carousel's open blocks as BUFFER shows them (car_inflight_shown, which
 * the runtime adds to the backlog the same way in its own periodic BUFFER
 * report). */
static void car_io_tx_confirmed(void *ctx, size_t len)
{
    arq_session_t *sess = ctx;
    (void)len;
    set_tx_inflight(sess, sess->car);
    if (g_cbs.send_buffer_status)
        g_cbs.send_buffer_status(session_tx_backlog(sess) + car_inflight_shown(sess->car));
}

/* The callee's session nonce: unique, not secret -- a session's frames must
 * not pass as the next one's between the same two stations.  The clock and a
 * counter, mixed (splitmix64). */
static uint16_t session_nonce(void)
{
    static uint64_t count;
    uint64_t z = time_now_ms() + 0x9E3779B97F4A7C15ULL * ++count;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return (uint16_t)(z ^ (z >> 31));
}

/* The session's CRC seed: both ends know the session id, the callee's nonce
 * and start rung for the caller (in the ACCEPT) and both callsigns once the
 * ACCEPT has been heard.  Never
 * 0, which means "plain CRC". */
static uint16_t car_seed(const arq_session_t *sess, bool is_caller)
{
    char me[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(me, NULL, NULL, sizeof(me));
    /* The callee may have been dialed on a secondary callsign: the one the
     * caller wrote in its CALL is what both ends hash. */
    const char *callee_me = sess->local_call[0] ? sess->local_call : me;
    const char *caller = is_caller ? me : sess->remote_call;
    const char *callee = is_caller ? sess->remote_call : callee_me;
    unsigned char buf[4 + 2 * CALLSIGN_MAX_SIZE];
    int n = 0;
    buf[n++] = sess->session_id;
    buf[n++] = (unsigned char)sess->car_nonce;
    buf[n++] = (unsigned char)(sess->car_nonce >> 8);
    /* The piece size the carousel will cut this session into: two ends
     * that would read each other's pieces at another size get different
     * seeds, and hear nothing (car_piece_for_start). */
    buf[n++] = (unsigned char)car_piece_for_start(is_caller ? sess->car_tx_level : sess->car_rx_level);
    for (const char *p = caller; *p && n < (int)sizeof(buf) - 1; p++)
        buf[n++] = (unsigned char)((*p >= 'a' && *p <= 'z') ? *p - 32 : *p);
    buf[n++] = '/';
    for (const char *p = callee; *p && n < (int)sizeof(buf); p++)
        buf[n++] = (unsigned char)((*p >= 'a' && *p <= 'z') ? *p - 32 : *p);
    uint16_t seed = freedv_gen_crc16(buf, n);
    return seed ? seed : 0x5A5A;
}

/* The session's floor: its bandwidth's, or the 500 Hz MFSK when the ACCEPT
 * went on it (call_rx_mode, both ends): a wider caller's CALL there reached
 * the fringe its own floor did not (arq_call_carrier).
 * The 1 kHz short frame also gets through where the 1 kHz floor's does not: a
 * session that took that floor connected and carried nothing.  So after one,
 * the 500 Hz floor where the callee read the CALL at ARQ_SC_DEEP_FLOOR_DB or
 * below.  The ACCEPT carries that reading to the caller in whole dB: both
 * ends round it the same way and take the same floor. */
static bool narrow_floor(int carrier, float report)
{
    return mercury_mode_mfsk_geom(carrier) == MERCURY_MODE_MFSK_N32 ||
           (carrier == MERCURY_MODE_MFSK_SC && isfinite(report) && lrintf(report) <= ARQ_SC_DEEP_FLOOR_DB);
}

static int session_floor_mode(const arq_session_t *sess)
{
    return narrow_floor(sess->call_rx_mode, sess->car_call_snr) ? MERCURY_MODE_MFSK_N32
                                                                : arq_floor_mode(arq_reported_bandwidth_hz());
}

/* Only the 1 kHz short ACCEPT selects its floor by this report. For a
 * repeat keep the original rung, deafness and nonce (R25), but report
 * the CALL that selected this carrier. A wide-only callee must not
 * advertise the 500 Hz floor. */
static float short_call_report(float db)
{
    if (!atomic_load(&arq_answer_bw500) && db < ARQ_SC_DEEP_FLOOR_DB + 1)
        return ARQ_SC_DEEP_FLOOR_DB + 1;
    return db;
}

/* A session's seed comes once both ends know its bandwidth (the callee from
 * the CALL, the caller from the ACCEPT), and with it the session's floor:
 * its patterns, too, go at that geometry. */
static void car_set_seed(arq_session_t *sess, uint16_t seed)
{
    sess->crc_seed = seed;
    if (seed) {
        sess->floor_mode = session_floor_mode(sess);
        if (g_cbs.set_floor_mode)
            g_cbs.set_floor_mode(sess->floor_mode);
    }
    if (g_cbs.set_crc_seed)
        g_cbs.set_crc_seed(seed);
}

static void abort_fallback(arq_session_t *sess, uint64_t now);

/* The callee's DISCONNECT, in the slot the carousel was given (car_request_end). */
static void car_io_end(void *ctx)
{
    arq_session_t *sess = ctx;
    /* ABORT's one DISCONNECT, keyed outside the slots, is out already. */
    if (sess->tx_retries_left == 0 && arq_td_sent(sess))
        return;
    HLOGI(LOG_COMP, "carousel: DISCONNECT in my slot");
    if (sess->tx_retries_left == 0)
        send_disconnect_frames(sess, unretried_disconnect_copies(sess));
    else
        send_disconnect_frame(sess);
    /* ABORT's: it ends at its TX_COMPLETE, not at the key-by time left in
     * teardown_deadline_ms (abort_teardown); this is the fallback. */
    if (sess->tx_retries_left == 0)
        abort_fallback(sess, time_now_ms());
}

static void car_io_trace(void *ctx, const char *line)
{
    (void)ctx;
    HLOGD("carousel", "%s", line);
}

/* The top rung this session's negotiated bandwidth allows (BW500 stops at
 * DATAC3).  Both ends hold the same bandwidth once the ACCEPT is through:
 * the callee answers with min(its own, the CALL's), the caller takes it. */
static int session_max_level(void)
{
    return car_max_level_for_bw(arq_reported_bandwidth_hz());
}

static int session_start_level(float snr_db)
{
    int lv = car_start_level(snr_db), top = session_max_level();
    return lv > top ? top : lv;
}

/* Below what SNR this connect frame puts my control on MFSK
 * (arq_protocol_connect_deaf_db): one line in the log per connect, the
 * reading, the line and whether MERCURY_CONNECT_DEAF_DB set it. */
static bool connect_deaf(const arq_event_t *ev)
{
    bool over = false;
    float line = arq_protocol_connect_deaf_db(ev->mode, &over);
    bool deaf = ev->rx_snr < line;
    HLOGI(LOG_COMP, "connect frame read %.1f dB on mode %d, %s the deafness line %.1f dB%s",
          ev->rx_snr, ev->mode, deaf ? "below" : "at or above", line,
          over ? " (MERCURY_CONNECT_DEAF_DB)" : "");
    return deaf;
}

int arq_fsm_accept_floor(const arq_session_t *sess)
{
    /* The host hold says nothing about the caller's silence timer.
     * Keep the opening decoder and use the listener already on the
     * session's floor. Never attach a seed to the other bandwidth. */
    return sess->conn_state == ARQ_CONN_LISTENING && sess->accept_fallback &&
           sess->crc_seed && sess->floor_mode != sess->peer_tx_mode ? sess->floor_mode : -1;
}

static void car_start(arq_session_t *sess, const arq_event_t *first, uint64_t now)
{
    bool is_caller = first == NULL;
    car_io_t io = {
        .keydown = car_io_keydown, .bind_rx = car_io_bind_rx, .peer_keyed = car_io_peer_keyed,
        .tx_read = car_io_tx_read, .tx_read_app = car_io_tx_read_app, .tx_pending = car_io_tx_pending, .deliver = car_io_deliver,
        .tx_confirmed = car_io_tx_confirmed, .ctx = sess,
        .pattern = g_cbs.send_pattern ? car_io_pattern : NULL,
        .burst_ms = g_cbs.burst_ms,
        .trace = car_io_trace,
        .end = car_io_end,
        .block_key = sess->crc_seed,
    };
    /* NAV headers below 0 dB (as this end hears the peer: the path is
     * reciprocal), where the peer's decoders may not sync on my keydowns.
     * MERCURY_NAV=0 turns them off (A/B on air). */
    const char *nav_env = getenv("MERCURY_NAV");
    bool nav_on = !(nav_env && !strcmp(nav_env, "0"));
    car_set_nav_ms(nav_on ? ARQ_NAV_LEAD_MS : 0);
    HLOGI(LOG_COMP, "carousel: NAV headers %s", nav_on ? "below 0 dB" : "off (MERCURY_NAV=0)");
    car_set_nav_below_db(0.0f);
    /* Small backlogs on the shortest rung (#384); MERCURY_SHORT_RUNG=0 turns
     * it off (A/B on air).  Off, the hint bits stay zero: the peer sees an
     * older station. */
    const char *sr_env = getenv("MERCURY_SHORT_RUNG");
    car_set_short_rung(!(sr_env && !strcmp(sr_env, "0")));
    car_set_nav_loss(2.0);
    sess->nav_busy_until_ms = 0;
    car_init(sess->car, &io, sess->car_rx_level, sess->car_tx_level);
    car_set_max_level(sess->car, session_max_level());
    car_set_bandwidth(sess->car, arq_reported_bandwidth_hz(), sess->floor_mode);
    car_seed_ctl_deaf(sess->car, sess->car_ctl_deaf,
                      ARQ_TX_MFSK_ONLY ? CAR_DEAF_MFSK_TX : sess->car_peer_ctl_deaf);
    car_seed_snr(sess->car, sess->car_my_snr, is_caller ? sess->car_call_snr : NAN);
    /* The session's compression decision reaches the car only now, after
     * car_init (which would wipe it), on both ends: what was offered and
     * answered is the same at both (#506). */
    if (g_cbs.compression_negotiate &&
        g_cbs.compression_negotiate(ARQ_NEG_SESSION_UP, sess->remote_call, sess->session_id, false))
    {
        if (car_set_comp(sess->car, true))
            HLOGI(LOG_COMP, "carousel: payload compression on (PPMd7, both ends took it)");
        else
            HLOGE(LOG_COMP, "carousel: payload compression: no memory for the models; "
                  "the peer took it, so this session cannot run plain and will close");
    }
    sess->ctl_floor_at_stop = false;
    sess->car_active = true;
    sess->car_session = true;
    memset(sess->disc_receipt, 0, sizeof(sess->disc_receipt));
    sess->car_last_rx_ms = now;
    if (is_caller)
        car_start_sender(sess->car, now);
    else
        car_start_receiver(sess->car, now, !first->from_control && first->mode == sess->floor_mode);
}

static void car_stop(arq_session_t *sess)
{
    sess->car_active = false;
    sess->car_session = false;
    /* The reply to the peer's DISCONNECT is an ACK pattern, and patterns are
     * the session's (the seed keys them: modem_apply_crc_seed): the seed
     * stays until it has gone out.  Cleared first, the reply went out on the
     * station-wide patterns and the peer, still in the session, never
     * detected it (harness, a callee ending at the floor: 3 runs of 3). */
    if (sess->crc_seed && sess->teardown != ARQ_TD_REPLYING && sess->teardown != ARQ_TD_LINGER)
        car_set_seed(sess, 0);
}

/* The linger is over (ARQ_LINGER_MS, its replies spent, the caller's ACK of
 * one or its own DISCONNECT, or the station moved on): the seed goes, and
 * plain frames on the payload modes -- broadcast -- decode again. */
static void end_linger(arq_session_t *sess, const char *why)
{
    if (sess->teardown != ARQ_TD_LINGER)
        return;
    sess->teardown = ARQ_TD_NONE;
    sess->local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
    HLOGI(LOG_COMP, "No longer listening for %s's polls (%s)", sess->remote_call, why);
    if (sess->crc_seed)
        car_set_seed(sess, 0);
}

/* The linger's end: ARQ_LINGER_MS after it began. */
static uint64_t linger_end_ms(const arq_session_t *sess)
{
    return sess->state_enter_ms + ARQ_LINGER_MS;
}

/* A session ending with its DISCONNECT unanswered (end_unanswered) lingers:
 * a callee's, listening, and not ended by the watchdog or on a quiet caller
 * (arq_td_lost).  A caller that ended has nobody to poll it, as the callee
 * keys only in its slots: in the sim a caller-side linger keyed 0 replies in
 * 23 runs of 23, yet held a scanning host and kept broadcast out for 60 s.
 * An arq_td_lost() end follows 120-240 s of silence, or a caller already
 * quiet. */
static bool lingers(const arq_session_t *sess)
{
    return sess->crc_seed && sess->listen_enabled && sess->car && !car_is_master(sess->car) &&
           !arq_td_lost(sess);
}

/* For arq.c: the session about to end is ending into a linger, which holds
 * a scanning host on from where the ABORT's hold leaves it. */
bool arq_fsm_lingers_next(const arq_session_t *sess)
{
    return sess->conn_state == ARQ_CONN_DISCONNECTING && lingers(sess);
}

/* The session is over and the peer never answered our DISCONNECT (ABORT's
 * one, the channel never clear for it, or its retries spent): back to idle,
 * but a callee (lingers) keeps the session's seed for ARQ_LINGER_MS
 * (ARQ_TD_LINGER).  A caller that missed our DISCONNECT is still in the
 * session, polling; its polls carry the seed, and without it they never
 * decode.  Each one heard is answered with our DISCONNECT again, in its
 * response slot (linger_heard), so the caller ends now instead of at its
 * 240 s watchdog or its operator's Stop. */
static void end_unanswered(arq_session_t *sess)
{
    if (!lingers(sess))
    {
        enter_idle_after_call(sess);
        return;
    }
    sess->disc_req_ms = 0;
    sess_enter_td(sess, ARQ_CONN_LISTENING, ARQ_TD_LINGER, time_now_ms() + ARQ_LINGER_MS, ARQ_EV_TIMER_RETRY);
    sess->tx_retries_left = ARQ_LINGER_REPLIES;
    HLOGI(LOG_COMP, "Listening %d s more for %s's polls: it may not have heard our DISCONNECT",
          ARQ_LINGER_MS / 1000, sess->remote_call);
}

/* A frame of the session we ended, heard while lingering: the caller never
 * heard our DISCONNECT.  Answered as the session's callee would answer it,
 * in the response slot of a keydown whose end we decoded, and only where our
 * DISCONNECT fits the slot the caller keeps (car_linger_slot): answered a
 * reply guard after any frame instead, it keyed a 13.5 s DISCONNECT over the
 * second frame of a two-frame floor round (sim, 8 runs of 20 at -9 and at
 * -12 dB; specs/turns, Mut_lingerdecode).  One answer in flight at a time. */
static void linger_heard(arq_session_t *sess, const arq_event_t *ev)
{
    if (!sess->crc_seed || sess->tx_active || sess->deadline_event == ARQ_EV_TIMER_ACK ||
        sess->tx_retries_left == 0)
        return;
    uint64_t open = 0;
    uint32_t room = 0;
    bool deaf = false;
    if (!car_linger_slot(sess->car, time_now_ms(), ev->payload, ev->payload_len, ev->mode,
                         ev->from_control, ev->rx_age_ms, &open, &room, &deaf))
    {
        HLOGD(LOG_COMP, "linger: a frame of %s's that leaves us no slot (its keydown goes on, or it decoded late)",
              sess->remote_call);
        return;
    }
    /* The reply goes on the mode the caller's frame sized the slot for: the
     * floor when it says it hears us below the control mode. */
    sess->ctl_floor_at_stop = deaf;
    uint32_t need = car_keydown_ms(session_ctl_mode(sess));
    if (need > room)
    {
        HLOGI(LOG_COMP, "%s is still polling the session we ended, but our DISCONNECT (%u ms) does not fit its slot (%u ms)",
              sess->remote_call, need, room);
        return;
    }
    HLOGI(LOG_COMP, "%s is still polling the session we ended: our DISCONNECT again, in its slot (%d of %d)",
          sess->remote_call, ARQ_LINGER_REPLIES - sess->tx_retries_left + 1, ARQ_LINGER_REPLIES);
    sess->deadline_ms    = open;
    sess->deadline_event = ARQ_EV_TIMER_ACK;
}

/* The session is over because the peer has gone, and the host is about to be
 * told: what is on the air stops with it.  A floor keydown is up to 27 s, and
 * the host goes back to scanning at DISCONNECTED and may retune under it: on
 * air, KG9NI 22 Nov 2026, the watchdog fired 2.8 s into a 13.5 s poll and PTT
 * stayed on for 10.8 s after DISCONNECTED, with the scanner already running. */
static void cut_keydown(const char *why)
{
    if (g_cbs.cut_tx)
        g_cbs.cut_tx(why);
}

/* The carousel can no longer trust the session (car_failed): a block failed
 * its check or did not decode.  Part of it may already be with the
 * application, so end the session -- as ABORT does, dropping what is not
 * delivered -- and let the application see the link go rather than carry on
 * with wrong data.  True when it did. */
static bool car_fail_closed(arq_session_t *sess, uint64_t now)
{
    const char *why = car_failed(sess->car);
    if (!why) return false;
    HLOGE(LOG_COMP, "carousel: %s -- ending the session", why);
    car_begin_disconnect(sess, now, false);
    return true;
}


/* A carousel session ends (docs/CAROUSEL-TURNS.md).  The caller keys its
 * DISCONNECT clear of every slot the callee could be using (see
 * fsm_disconnecting); the callee keys nothing on timers of its own: its
 * DISCONNECT goes in its next slot, again in the slots after any keydown of
 * the caller's that did not hear it, and it gives up silently at the end. */
#define ARQ_CAR_END_WAIT_MS 180000
/* lost: the lost-peer watchdog fired (car_end_lost), and the teardown is
 * ARQ_TD_LOST, not ARQ_TD_NONE. */
static void car_begin_disconnect(arq_session_t *sess, uint64_t now, bool lost)
{
    /* disc_req_ms is 0 when the host has not hung up: the peer's
     * application did, a drain gave up, the link failed.  The line then
     * claimed "0 ms after the host's DISCONNECT" for a DISCONNECT that came
     * later or never (N3JXB -> VE4KLM, 2026-11-10 18:23:51: the host's came
     * 30 s later, during the teardown). */
    if (sess->disc_req_ms)
        HLOGI(LOG_COMP, "Teardown starts (%s), %llu ms after the host's DISCONNECT",
              car_is_master(sess->car) ? "caller" : "callee",
              (unsigned long long)(now - sess->disc_req_ms));
    else
        HLOGI(LOG_COMP, "Teardown starts (%s)",
              car_is_master(sess->car) ? "caller" : "callee");
    sess->teardown_deadline_ms = 0;
    sess->abort_key_by_ms = 0;
    bool quiet = car_peer_quiet(sess, now);
    sess->tx_retries_left = quiet ? 0 : ARQ_DISCONNECT_RETRY_SLOTS;
    if (car_is_master(sess->car))
    {
        if (quiet)
            HLOGI(LOG_COMP, "nothing from the peer in %llu s: one DISCONNECT, no retries",
                  (unsigned long long)((now - sess->car_last_rx_ms) / 1000));
        sess_enter_td(sess, ARQ_CONN_DISCONNECTING, lost ? ARQ_TD_LOST : ARQ_TD_NONE,
                      now + ARQ_CHANNEL_GUARD_MS, ARQ_EV_TIMER_ACK);
        return;
    }
    /* The callee keys only in slots of the caller's keydowns: with none heard
     * in this long there is no slot to wait for.  It still tells the caller,
     * as the watchdog's end does (car_end_lost): I hear nothing, but the path
     * can be one way.  On air (K7EK -> VE4KLM, 2026-11-24 21:58): JNOS hung
     * up VE4KLM 130 s into K7EK's silence, VE4KLM ended without a word, and
     * K7EK, which had decoded VE4KLM's ACKs 2 min before, kept sending until
     * its own watchdog 128 s later.  So it is the watchdog's teardown: one
     * DISCONNECT on the control mode, out of turn on a clear channel, or in
     * a slot of the caller's if one comes first, and the host told as it
     * goes off the air. */
    if (quiet && !lost)
    {
        HLOGI(LOG_COMP, "nothing from the caller in %llu s: one DISCONNECT, out of turn, no retries",
              (unsigned long long)((now - sess->car_last_rx_ms) / 1000));
        cut_keydown("caller silent");
        lost = true;
    }
    sess->teardown_deadline_ms = now + ARQ_CAR_END_WAIT_MS;
    car_request_end(sess->car);
    sess_enter_td(sess, ARQ_CONN_DISCONNECTING, lost ? ARQ_TD_LOST : ARQ_TD_NONE,
                  sess->teardown_deadline_ms, ARQ_EV_TIMER_CAROUSEL);
    if (quiet)
    {
        /* No slot of the caller's is coming: key out of turn from now. */
        sess->teardown_deadline_ms = now;
        sess->defer_count = 0;
    }
}

/* The log's words for an ARQ_TD_LOST teardown: the watchdog's, or a
 * callee's on a caller gone quiet -- at the host's hang-up
 * (car_begin_disconnect) or in the teardown after it (callee_quiet_end_at). */
static const char *lost_why(const arq_session_t *sess)
{
    /* The host's hang-up started it only if the caller was already quiet
     * then: a hang-up still draining when the link died is the watchdog's. */
    bool quiet_at_hangup = sess->disc_req_ms && sess->disc_req_ms >= sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS;
    /* The callee's quiet exit (callee_quiet_end_at) goes lost 120 s into
     * the caller's silence; the watchdog not before 240 s (car_lost_at). */
    bool quiet_exit = !car_is_master(sess->car) &&
                      time_now_ms() - sess->car_last_rx_ms < ARQ_CAR_PEER_LOST_MS;
    return quiet_at_hangup || quiet_exit ? "caller silent" : "link lost";
}

/* When the callee's retried teardown gives up on a caller gone quiet.  The
 * callee keys its DISCONNECT only in the caller's slots, so a caller silent
 * for ARQ_CAR_PEER_QUIET_MS gives it none: the rule that ends the drain
 * (fsm_connected) and starts a teardown with one DISCONNECT, no retries
 * (car_begin_disconnect).  A caller still there and unheard has its own
 * watchdog.  On air (K7EK -> VE4KLM, 5 Dec 2026, 10:11-10:17 VE4KLM local):
 * the drain gave up 53 s after K7EK's last frame, so the teardown waited for
 * slots, the DISCONNECT went in one at 10:14:01, and then the whole end
 * wait (180 s) ran out for a caller gone since 15:13:57Z -- the host heard
 * DISCONNECTED 5.5 min after its own DISCONNECT.  0: no such wait (the
 * ABORT's and the watchdog's teardowns, no retries, end on their own). */
static uint64_t callee_quiet_end_at(const arq_session_t *sess)
{
    if (!callee_ending(sess) || sess->tx_retries_left == 0 || !sess->car_session)
        return 0;
    return sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS;
}

/* The lost-peer watchdog has fired.  I hear nothing, but the path can be one
 * way: on air, KG9NI -> K7EK 22 Nov 2026, K7EK was still decoding KG9NI's polls
 * 54 s before KG9NI gave up, KG9NI left without a word, and K7EK sat in the
 * session for 186 s more.  So what is on the air stops, one DISCONNECT goes
 * (never retried, nothing waited for past it), and the host hears
 * DISCONNECTED only after it, so a scanner does not retune under it: the
 * callee as it goes off the air (TX_COMPLETE), the caller one retry interval
 * later, when its retries are found spent (TIMER_RETRY: "Disconnect finalized
 * (timeout)", about 5 s on air, #648 review). */
static void car_end_lost(arq_session_t *sess, uint64_t now)
{
    bool master = car_is_master(sess->car);
    cut_keydown("link lost");
    car_begin_disconnect(sess, now, true);
    sess->tx_retries_left = 0;
    if (!master)
    {
        /* No slot of the caller's is coming: out of turn, on a clear channel. */
        sess->teardown_deadline_ms = now;
        sess->defer_count = 0;
    }
}

/* ABORT: VARA's "disconnect the link immediately".  The peer is still told
 * (#218), but once: one DISCONNECT, no retries, and nothing waited for past
 * it.  Going through the retries kept the rig keying for a peer that had
 * gone quiet (on air, N3JXB -> KG9NI-1, 1.9.23: ABORT 80 s into the
 * silence, under ARQ_CAR_PEER_QUIET_MS, so three DISCONNECTs over 53 s; the
 * CONNECT to K7EK typed meanwhile waited 34 s of them).  An ABORT during a
 * teardown already running did nothing at all, and hosts send exactly that
 * when the DISCONNECTED is slow to come: BPQ32 30 s after its DISCONNECT,
 * Pat 60 s.
 *
 * The caller: its DISCONNECT goes once, clear of the peer's slots as ever,
 * and the session ends when its answer comes or one retry interval passes.
 * With one already out it is the same: no more retries, and the interval
 * running is waited out.  Ending at once there, a redial keyed its CALL
 * over the peer's reply, to a peer still replying that takes no CALL (sim:
 * both keyed 640 ms, connected after 24.0 s against 13.8 s; specs/teardown,
 * Mut_abortnow).
 * The callee: its DISCONNECT goes in its next slot only, not again in the
 * slots after.  One already out and off the air has told the caller: the
 * session ends now.  tx_retries_left at 0 marks it: the callee's DISCONNECT
 * is not retried on the FSM's timers, and its 0 otherwise means a quiet
 * caller, which ends the session at once (car_begin_disconnect).
 *
 * If no slot comes by abort_key_by(), the callee's goes out of turn, on a
 * clear channel only: the host takes the radio soon after its ABORT.  BPQ32
 * does so as it sends it: CheckForDetach (linbpq CommonCode.c) sends the
 * ABORT through ForcedClose and goes straight on to CloseComplete, whose
 * VARAReleaseTNC sends LISTEN ON and SCANSTART 15, whatever our DISCONNECTED
 * says.  On air (K7EK, 2026-11-10) LISTEN ON came in the ABORT's millisecond
 * and the first hop's LISTEN OFF 16.6 s later.  The callee's slot wait ran to
 * 30 s, and the peer was never told.  teardown_deadline_ms holds the key-by
 * time.
 *
 * The ABORT's one DISCONNECT is never keyed over a peer we hear or know to be
 * keyed: a half-duplex peer can't hear it, and it is not retried (#531
 * review).  So the caller's keeps to the peer's slots as ever (keyed before
 * them, it told no peer the wait did not), and its channel deferral waits
 * out a keydown it hears past the usual cap (ARQ_ABORT_HEARD_MAX); the
 * callee's out-of-turn one is held while the channel is busy, and the slot
 * after the caller's keydown carries it.  True when the session has ended
 * here. */
#define ARQ_CAR_ABORT_WAIT_MS 30000   /* the callee's DISCONNECT on the air at the ABORT: its end at most */
#define ARQ_ABORT_RELEASE_MS  15000   /* BPQ32: the scan's first hop after an ABORT (SCANSTART 15) */
#define ARQ_ABORT_MARGIN_MS    1000

/* When ABORT's DISCONNECT keys at the latest: off the air a margin before
 * the host's scan takes the radio.  A frame too long for that (the MFSK
 * floor at 500 Hz: 26 s) keys at once. */
static uint64_t abort_key_by(const arq_session_t *sess, uint64_t now)
{
    uint64_t air = unretried_disconnect_air_ms(sess);
    return air + ARQ_ABORT_MARGIN_MS < ARQ_ABORT_RELEASE_MS
         ? now + ARQ_ABORT_RELEASE_MS - air - ARQ_ABORT_MARGIN_MS : now;
}

/* The callee's ABORTed DISCONNECT is keyed: the session ends at its
 * TX_COMPLETE; this deadline is the fallback. */
static void abort_fallback(arq_session_t *sess, uint64_t now)
{
    sess->teardown_deadline_ms = now + unretried_disconnect_air_ms(sess) + ARQ_CAR_ABORT_WAIT_MS;
}

/* The callee's ABORTed DISCONNECT, not yet out, has reached its key-by time. */
static bool abort_must_key(const arq_session_t *sess, uint64_t now)
{
    return callee_ending(sess) && sess->tx_retries_left == 0 &&
           !arq_td_sent(sess) && sess->teardown_deadline_ms != 0 &&
           now >= sess->teardown_deadline_ms;
}

/* When the channel is ours to key on, as far as we can tell: our last
 * keydown's reply window over (a frame we invited has started by then and a
 * decoder holds sync on it), and the peer quiet for one reply guard.  With
 * peer_is_transmitting() false, as disconnect_must_wait() uses it. */
static uint64_t channel_clear_at(const arq_session_t *sess)
{
    uint64_t guard  = (uint64_t)ARQ_CHANNEL_GUARD_MS;
    uint64_t window = (uint64_t)(ARQ_ISS_POST_ACK_GUARD_MS > ARQ_CHANNEL_GUARD_MS
                                     ? ARQ_ISS_POST_ACK_GUARD_MS : ARQ_CHANNEL_GUARD_MS) +
                      ARQ_REPLY_WINDOW_MARGIN_MS;
    uint64_t clear_at = 0;
    if (sess->last_tx_end_ms)
        clear_at = sess->last_tx_end_ms + window;
    if (sess->last_rx_sync_ms && sess->last_rx_sync_ms + guard > clear_at)
        clear_at = sess->last_rx_sync_ms + guard;
    /* ...and a round on a PSK rung, asked for by that keydown, raises no
     * sync: the callee's ABORT keyed 2.8 s into one (sim, -1 dB, #628
     * review).  The channel is the caller's until the round could be over. */
    uint32_t unsensed = sess->car_session ? car_unsensed_round_ms(sess->car) : 0;
    if (unsensed && sess->last_tx_end_ms && sess->last_tx_end_ms + window + unsensed > clear_at)
        clear_at = sess->last_tx_end_ms + window + unsensed;
    /* ...and a keydown of the caller's whose frame I decoded said more of
     * it follows: the channel is the caller's to that keydown's end and the
     * opening of my slot after it, sensed or not.  On air (2026-12-17,
     * PU2UIT-7 -> PU2UIT-4, the floor) the callee decoded the first of two
     * MFSK frames, sensed neither, and the blind bound keyed
     * its ABORT DISCONNECT 5.9 s into it: lost, the caller to its watchdog.
     * Held to the slot's opening (the carousel's TG_MS,
     * ARQ_ISS_POST_ACK_GUARD_MS), the slot carries the DISCONNECT. */
    uint64_t peer_until = sess->car_session ? car_peer_keydown_until(sess->car) : 0;
    uint64_t slot_tg = ARQ_ISS_POST_ACK_GUARD_MS > ARQ_CHANNEL_GUARD_MS ? ARQ_ISS_POST_ACK_GUARD_MS
                                                                        : ARQ_CHANNEL_GUARD_MS;
    if (peer_until && peer_until + slot_tg > clear_at)
        clear_at = peer_until + slot_tg;
    return clear_at;
}

/* One keydown of the caller's, with its guard: the caller's rounds go to
 * 30 s (the carousel's MAX_KEYDOWN_MS, whatever arq:max_keydown_s), and
 * one may start as the holds do: the caller keys a round once my own
 * keydown is off the air, and holds are counted only while it is not.
 * Bounded at 30 s from the ABORT, the wait ended up to ~5 s before such a
 * round did, and the caller was never told: 9 of 60 ABORT moments in
 * test_car_callee_abort_disconnect_before_the_hop's sweep (the callee's
 * host held all along: abort_hold's PENDING, 60 s backstop).  The ABORT
 * hold's give-up is a count of defers that measures two keydowns of the
 * peer's from our own keydown's end; the caller's deferral still counts
 * defers (ARQ_ABORT_HEARD_MAX). */
#define ARQ_PEER_KEYDOWN_MAX_MS 30000
/* ...and how many the caller's waits while it hears the peer on the air. */
#define ARQ_ABORT_HEARD_MAX (ARQ_CAR_ABORT_WAIT_MS / ARQ_CHANNEL_DEFER_MS)

/* When the ABORT's out-of-turn DISCONNECT may key: the channel provably
 * clear -- provable, because nothing retries it; keyed over the caller's
 * keydown it is lost for sure, a half-duplex caller cannot hear it (#662).
 * Clear is, all at once:
 *  - channel_clear_at: my last keydown's reply window over; the peer quiet
 *    for one reply guard past its last sync; and the openings nothing
 *    senses held to the end of the round my keydown asked for -- a PSK
 *    round (#628), and the short control frame in front of it (#629);
 *  - the blind bound: one whole keydown of the peer's, and a guard, gone
 *    by since my own ended -- what it invited may key anywhere in the
 *    peer's own cycle (#662's caller keyed 24.5 s after mine, on its idle
 *    timer, and its next round again 6.9 s after that one ended).
 *
 * The rule this replaces cleared once the sync lock went
 * ARQ_CHANNEL_SYNC_HOLD_MS (250 ms) stale, and keyed #662: the lock was
 * the *previous* round's, and the next round had already begun.  Two
 * drafts of this one came out in its review.  One waited a whole rung cap
 * past every unsync: the cap ran longer than the caller's polling cycle,
 * so each sensed keydown pushed the bound out again, and a caller that is
 * heard but not decoded starved the DISCONNECT for good (22 of 40 never
 * keyed).  The other keyed in the reply window past a heard round's
 * unsync, when the DISCONNECT fits it: it never fits -- the shortest
 * frame is 2.70 s against a 1.9 s window -- so that release fired 0 of
 * 607 times, and with it gone nothing here reads an unsync. */
static bool channel_provably_clear(const arq_session_t *sess, uint64_t now)
{
    /* The blind bound: one whole keydown of the peer's past my own, and
     * nothing sensed or scheduled in between -- the peer's reply guard past
     * its last sync, the round my keydown invited, the reply window.
     * (#700 review: without the guard the out-of-turn DISCONNECT keyed
     * 500 ms past the caller's last sync, 5 of 40 -- a single unretried
     * frame into a radio's PTT tail and relay switch.) */
    if (now < channel_clear_at(sess))
        return false;
    if (!sess->last_tx_end_ms)
        return true;
    return now >= sess->last_tx_end_ms + car_peer_keydown_max_ms(sess->car) +
                  ARQ_CHANNEL_GUARD_MS;
}

/* The callee's out-of-turn DISCONNECT held by a reservation alone (a caught
 * preamble, a NAV header; no decoder in sync, no busy detector) for longer
 * than any keydown of the caller's: not the caller.  The carousel's rule for
 * its own keydowns (defer_if_busy, #607), which the teardown did not have:
 * each false preamble renews the reservation, and the DISCONNECT was given up
 * unsent.  On air (KG9NI, 2026-12-20 23:06:28Z, MFSK500) the channel read
 * busy for 64 s with the caller gone.  The hold counts from the blind bound's
 * end (channel_provably_clear), not from before it: until then the bound is
 * what waits, and the caller may still be answering my keydown.
 *
 * A live signal during the hold counts towards it: a keydown whose preamble
 * is caught just after one, and which no decoder then holds, is waited for
 * less.  Never keyed over while a decoder is in sync, as defer_if_busy.
 * Restarting the hold there needs state of its own (#846 review). */
static bool reservation_outlasted(const arq_session_t *sess, uint64_t now)
{
    int k = peer_is_transmitting(sess);
    if (k != CAR_KEYED_PREAMBLE && k != CAR_KEYED_NAV)
        return false;
    uint64_t longest = (uint64_t)car_peer_keydown_max_ms(sess->car) + ARQ_CHANNEL_GUARD_MS;
    /* the first defer is at the hold's start: n of them are n - 1 steps */
    return (uint64_t)sess->defer_count * ARQ_CHANNEL_DEFER_MS >= longest + ARQ_CHANNEL_DEFER_MS &&
           (!sess->last_tx_end_ms || now >= sess->last_tx_end_ms + 2 * longest);
}

static bool abort_teardown(arq_session_t *sess, uint64_t now)
{
    if (sess->conn_state != ARQ_CONN_DISCONNECTING)
        return false;
    sess->tx_retries_left = 0;
    if (callee_ending(sess) && arq_td_out(sess))
    {
        HLOGI(LOG_COMP, "ABORT: our DISCONNECT is out -- ending now, the peer's answer not awaited");
        notify_session_ended(sess);
        if (g_timing) arq_timing_record_disconnect(g_timing, "abort");
        end_unanswered(sess);
        return true;
    }
    if (arq_td_sent(sess))
    {
        /* On the air now (the callee), or waiting out its answer (the
         * caller): nothing more to key. */
        if (callee_ending(sess) && sess->teardown_deadline_ms > now + ARQ_CAR_ABORT_WAIT_MS)
            sess->teardown_deadline_ms = now + ARQ_CAR_ABORT_WAIT_MS;
        HLOGI(LOG_COMP, "ABORT: our DISCONNECT is out -- no more retries");
        return false;
    }
    if (!callee_ending(sess))
    {
        HLOGI(LOG_COMP, "ABORT: one DISCONNECT, no retries");
        return false;
    }
    sess->teardown_deadline_ms = sess->abort_key_by_ms = abort_key_by(sess, now);
    sess->defer_count = 0;
    HLOGI(LOG_COMP, "ABORT: one DISCONNECT, no retries: in my next slot, or out of turn in %llu ms "
          "on a clear channel", (unsigned long long)(sess->teardown_deadline_ms - now));
    return false;
}

/* The caller's DISCONNECT, not queued yet, goes in two copies, or not. */
static void tell_twice(arq_session_t *sess, bool twice)
{
    if (sess->conn_state == ARQ_CONN_DISCONNECTING && sess->car && car_is_master(sess->car) &&
        (sess->teardown == ARQ_TD_NONE || sess->teardown == ARQ_TD_TELL_TWICE))
        sess->teardown = twice ? ARQ_TD_TELL_TWICE : ARQ_TD_NONE;
}

/* The caller's DISCONNECT: when it would run into a slot of the callee's,
 * later.  True when it waits. */
static bool car_disconnect_must_wait(arq_session_t *sess, const arq_event_t *ev, uint64_t now)
{
    if (!sess->car_session || !car_is_master(sess->car))
        return false;
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(session_ctl_mode(sess));
    uint64_t len = 110 + (tm ? (uint64_t)(tm->frame_duration_s * 1000.0f) : 4400) + 200;
    /* A peer silent ARQ_CAR_PEER_QUIET_MS gets no wait for its continuation
     * slots: waiting for all of them held a DISCONNECT 17 s after the host's
     * at the floor, for a peer silent 128 s (on air, N3JXB -> VE4KLM,
     * 1.9.22).  But silent is only what I hear: on a one-way path it still
     * answers every keydown of mine, and its one DISCONNECT, unretried
     * (car_begin_disconnect), is lost if it goes over that answer.  So it
     * still waits out the answer slot of a keydown of mine, as the lost-peer
     * watchdog does (car_answer_due_ms).  On air, VE4KLM -> K7EK,
     * 2026-11-28 19:01Z: VE4KLM, deaf to K7EK for 4 min, keyed its one
     * DISCONNECT 0.8 s before K7EK's answer to its poll ended; K7EK never
     * heard it and held the session to its own watchdog, 3 min 45 s on. */
    uint64_t at = car_peer_quiet(sess, now) ? car_answer_due_ms(sess->car, now)
                                            : car_free_at(sess->car, now, len);
    if (at <= now)
        return false;
    HLOGD(LOG_COMP, "DISCONNECT waits %llu ms for the peer's slots", (unsigned long long)(at - now));
    sess->deadline_ms    = at;
    sess->deadline_event = ev->id;
    return true;
}

/* Once the carousel has nothing in flight either way, a deferred DISCONNECT
 * can go. */
static bool car_drained(const arq_session_t *sess)
{
    /* ...but for bytes queued to a peer whose application has gone. */
    return car_is_drained(sess->car) &&
           (session_tx_backlog(sess) == 0 || car_peer_ending(sess->car));
}

/* The callee's one ACK pattern in answer to the caller's DISCONNECT can be
 * lost: the caller sends its DISCONNECT again (ARQ_DISCONNECT_RETRY_SLOTS),
 * and unanswered it ends on its timeout, every byte delivered.  So a callee
 * back in LISTENING answers a repeat with the same pattern, keyed by the
 * session's seed: only that caller takes it, and an idle station answers no
 * pattern (answered with a DISCONNECT frame instead, two stations whose last
 * sessions had the same id would answer each other for ever:
 * specs/teardown/RepeatEnd.tla).
 *
 * A callee's TIMER_RETRY with no ACCEPT fallback or teardown waits
 * for a repeat. A caller's queued answer uses the same timer but
 * cannot invite a repeat. */
static void await_repeat(arq_session_t *sess)
{
    sess->deadline_ms    = time_now_ms() + ARQ_LINGER_MS;
    sess->deadline_event = ARQ_EV_TIMER_RETRY;
}

static bool awaiting_repeat(const arq_session_t *sess)
{
    /* Queued frames are dispatched before a due timer in the same pass. */
    return !sess->call_sends_done && sess->deadline_ms != UINT64_MAX &&
           sess->deadline_event == ARQ_EV_TIMER_RETRY &&
           sess->teardown == ARQ_TD_NONE && !sess->accept_fallback &&
           time_now_ms() < sess->deadline_ms;
}

/* A repeat heard: the seed is back, from the guard until the pattern is off
 * the air. */
static bool answering_repeat(const arq_session_t *sess)
{
    return sess->crc_seed && sess->teardown == ARQ_TD_NONE && !sess->accept_fallback;
}

void arq_disconnect_event(arq_event_t *ev, const arq_frame_hdr_t *hdr,
                          const uint8_t *frame, size_t bytes)
{
    ev->id = ARQ_EV_RX_DISCONNECT;
    ev->session_id = hdr->session_id;
    ev->payload_len = 0;
    if (bytes < ARQ_CONTROL_FRAME_SIZE || bytes > sizeof(ev->payload))
        return;
    /* Leave padding out of the event. A C/D tag and nonzero ordinal
     * are only a candidate; car_accept_receipt checks the open block. */
    const uint8_t *p = frame + ARQ_FRAME_HDR_SIZE;
    if ((p[0] & 0xE0) != 0xC0 || (!(p[0] & 15) && !p[1]))
        return;
    memcpy(ev->payload, p, CAR_RECEIPT_BYTES);
    ev->payload_len = CAR_RECEIPT_BYTES;
}

static void fsm_disconnected(arq_session_t *sess, const arq_event_t *ev)
{
    switch (ev->id)
    {
    case ARQ_EV_TIMER_ACK:
        send_disconnect_reply(sess);    /* the reply guard has expired */
        break;

    case ARQ_EV_TX_COMPLETE:
        /* Deferred from RX_DISCONNECT: fire now that DISCONNECT ACK is sent,
         * giving the TCP data thread time to drain data_rx_buffer_arq. */
        if (sess->teardown == ARQ_TD_NOTIFYING)
        {
            notify_session_ended(sess);
            bool repeats = sess->crc_seed && !car_is_master(sess->car);
            /* Call fully torn down — restore the pre-call idle status. */
            enter_idle_after_call(sess);
            if (repeats && sess->conn_state == ARQ_CONN_LISTENING)
                await_repeat(sess);
        }
        break;

    case ARQ_EV_APP_STOP_LISTEN:
    case ARQ_EV_APP_DISCONNECT:
        /* The host may take the radio during the reply guard. Cancel
         * a redial too, but let a reply already queued finish. A graceful
         * DISCONNECT still wants the exchange to complete. */
        if (answering_peer_end(sess))
        {
            sess->pending_connect_call[0] = '\0';
            if (sess->teardown == ARQ_TD_REPLYING &&
                (ev->id == ARQ_EV_APP_STOP_LISTEN || ev->abort))
            {
                HLOGI(LOG_COMP, "%s: dropping the pending DISCONNECT reply",
                      ev->abort ? "ABORT" : "LISTEN OFF");
                notify_session_ended(sess);
                enter_idle_after_call(sess);
            }
        }
        break;

    case ARQ_EV_APP_LISTEN:
        /* Still finishing the peer's teardown: the listen intent is recorded
         * (listen_enabled) and enter_idle_after_call() restores LISTENING once
         * our reply is out.  Entering it now would drop the reply's timer. */
        if (answering_peer_end(sess))
            break;
        sess_enter(sess, ARQ_CONN_LISTENING,
                   late_reply_queued(sess) ? sess->deadline_ms : UINT64_MAX, ARQ_EV_TIMER_RETRY);
        break;

    case ARQ_EV_APP_CONNECT:
        send_disconnect_reply(sess);    /* owed first; the CALL queues behind it */
        snprintf(sess->remote_call, CALLSIGN_MAX_SIZE, "%s", ev->remote_call);
        /* Our call goes out from the primary: drop the callsign the last
         * incoming CALL dialed, which retry_deadline_from_s would otherwise
         * rank this call with. */
        sess->local_call[0] = '\0';
        /* 2..126 even: six random bits above the encryption offer (the low
         * bit).  Both offers are decided here once, so every CALL of the
         * session offers the same; the compression one, which is not in the
         * id, is kept under the final id and put in each CALL
         * (ARQ_NEG_CALL_TX). */
        sess->session_id      = (uint8_t)((time_now_ms() % 63 + 1) << 1);
        if (g_cbs.crypto_negotiate &&
            g_cbs.crypto_negotiate(ARQ_NEG_CALL_OUT, ev->remote_call, sess->session_id, false))
            sess->session_id |= ARQ_CALL_CRYPTO_OFFER;
        if (g_cbs.compression_negotiate)
            g_cbs.compression_negotiate(ARQ_NEG_CALL_OUT, ev->remote_call, sess->session_id, false);
        /* The first CALL is TIMER_RETRY's, as every other: it counts it, so
         * one slot more, and it waits as they do (call_held_for_rival: the
         * station we call was just heard taking another caller;
         * call_must_wait).  Its interval is then the floor's from a station
         * that transmits only MFSK (call_interval_s), or its next CALL keys
         * behind this one. */
        sess->tx_retries_left = ARQ_CALL_RETRY_SLOTS + 1;
        if (atomic_load(&arq_call_scanning) && sess->tx_retries_left < ARQ_CALL_SCAN_RETRY_SLOTS + 1)
            sess->tx_retries_left = ARQ_CALL_SCAN_RETRY_SLOTS + 1;
        sess->call_sends_done = 0;
        sess->call_carrier    = 0;
        sess->payload_mode       = FREEDV_MODE_DATAC15;
        sess->peer_tx_mode       = FREEDV_MODE_DATAC15;
        sess_enter(sess, ARQ_CONN_CALLING, time_now_ms(), ARQ_EV_TIMER_RETRY);
        log_rival_hold(sess, false);
        {
            arq_event_t due = {0};
            due.id = ARQ_EV_TIMER_RETRY;
            fsm_calling(sess, &due);
        }
        break;

    default:
        break;
    }
}


/* Stop hearing a caller we answered until our ACCEPTs ran out (fsm_accepting,
 * TIMER_RETRY): its seed drops every plain frame, broadcast included. */
static void end_accept_fallback(arq_session_t *sess)
{
    if (!sess->accept_fallback || !sess->crc_seed)
        return;
    sess->accept_fallback = false;
    car_set_seed(sess, 0);
    sess->peer_tx_mode = sess->initial_payload_mode;   /* back to broadcast */
    arq_clear_session_bw();   /* kept for a late connect until now */
}

/* The fallback's hold of the host ends without a connect: the CANCELPENDING
 * the ACCEPTs' end deferred (fsm_accepting, TIMER_RETRY). */
static void release_fallback_hold(arq_session_t *sess)
{
    if (sess->teardown != ARQ_TD_HOLDING)
        return;
    sess->teardown = ARQ_TD_NONE;
    if (g_cbs.notify_cancelpending)
        g_cbs.notify_cancelpending();
}

/* arq:answer_bw500 off: a CALL on the 500 Hz MFSK, short frame or long, is
 * not answered, whatever bandwidth it advertises.  The ACCEPT would go on that
 * carrier and make it the session's floor (session_floor_mode).  A wider caller also CALLs on
 * DATAC16 and the 1 kHz MFSK, and those are answered. */
static bool refuses_narrow_carrier(const arq_event_t *ev)
{
    return (ev->mode == MERCURY_MODE_MFSK_N32 || ev->mode == MERCURY_MODE_MFSK_N32_SC) &&
           !atomic_load(&arq_answer_bw500);
}

/* arq:answer_bw500 off: a CALL for a new session that advertises 500 Hz, or
 * comes on the 500 Hz MFSK, is not answered (fsm_listening, and
 * fsm_accepting's switch to a redial). */
static bool refuses_narrow(const arq_event_t *ev)
{
    return (ev->bw_hz == ARQ_BANDWIDTH_NARROW_HZ && !atomic_load(&arq_answer_bw500)) ||
           refuses_narrow_carrier(ev);
}

/* The log's words for a CALL refuses_narrow() refuses. */
static const char *narrow_words(const arq_event_t *ev)
{
    return ev->bw_hz == ARQ_BANDWIDTH_NARROW_HZ ? "at 500 Hz" : "on the 500 Hz MFSK";
}

/* Both callsigns contribute to the carousel's seed (car_seed). A
 * redial on another one of our callsigns is not a repeat either. */
static bool same_call(const arq_session_t *sess, const arq_event_t *ev)
{
    return ev->session_id == sess->session_id &&
           strcasecmp(ev->remote_call, sess->remote_call) == 0 &&
           strcasecmp(ev->local_call, sess->local_call) == 0;
}

static void fsm_listening(arq_session_t *sess, const arq_event_t *ev)
{
    switch (ev->id)
    {
    case ARQ_EV_RX_CALL:
    {
        /* The same caller calling again in the same session (back here after
         * our ACCEPTs ran out): it may have decoded one of them, so it gets
         * the same ACCEPT -- the rung, the deafness and the nonce it named.
         * Ends that read different ACCEPTs would cut different pieces and
         * seed different CRCs (docs/CAROUSEL-ARQ.md, "Wire formats"). */
        bool same_session = sess->accept_fallback && same_call(sess, ev);
        /* arq:answer_bw500 off: a new session at 500 Hz is not answered, and
         * the CALL leaves no trace on the session -- an ACCEPT fallback for
         * another caller goes on as before.  Silence, as for a CALL that
         * required mode cannot encrypt: the protocol has no refusal.  Here,
         * not in arq.c: a narrow peer's redial still ends the session it
         * left (fsm_connected, fsm_disconnecting), and reaches this
         * (specs/connect/ConnectHandshake.tla, ENarrowOff; Mut_narrowinarq).
         * Not a repeat of a session we answered (but see below): with the setting ini-only
         * that cannot happen today (a restart drops the fallback), and the
         * guard keeps the rule the model checks, ~(EHolds /\ eSid = cSid),
         * should the setting ever change at run time -- that caller may hold
         * our ACCEPT. */
        if (!same_session && refuses_narrow(ev))
        {
            HLOGI(LOG_COMP, "CALL from %s %s: not answered (arq:answer_bw500 is off)",
                  ev->remote_call, narrow_words(ev));
            break;
        }
        /* A repeat on the 500 Hz MFSK: the fallback goes on, and its CALLs on
         * the other carriers get the ACCEPT again. */
        if (same_session && refuses_narrow_carrier(ev))
        {
            HLOGI(LOG_COMP, "CALL from %s again on the 500 Hz MFSK: not answered there "
                  "(arq:answer_bw500 is off)", ev->remote_call);
            break;
        }
        /* A CALL too late to answer cannot replace a live fallback:
         * keep listening for the first round on the carrier we named. */
        bool late = call_too_late(sess, ev);
        if (late && sess->accept_fallback)
            break;
        /* A new CALL can replace a pending repeat answer or a fallback.
         * A frame already decoded on the old seed must not complete the
         * new call before we have even sent its ACCEPT. */
        if (answering_repeat(sess) || (sess->accept_fallback && !same_session))
            car_set_seed(sess, 0);
        snprintf(sess->remote_call, CALLSIGN_MAX_SIZE, "%s", ev->remote_call);
        snprintf(sess->local_call, CALLSIGN_MAX_SIZE, "%s", ev->local_call);
        sess->session_id      = ev->session_id;
        sess->call_sends_done = 0;     /* the id now belongs to an incoming CALL */
        /* a repeat after our ACCEPTs ran out: answered as in ACCEPTING */
        sess->call_rx_mode    = same_session ? accept_carrier(sess, ev) : ev->mode;
        log_accept_carrier(sess, ev);
        if (!same_session)
        {
            /* The answer to its encryption offer, once for the session: a
             * repeat gets the same, like the nonce (specs/connect, Agree:
             * answered anew, a re-CONNECT now offering decoded the old
             * answer's ACCEPT still in the air). */
            if (g_cbs.crypto_negotiate)
                g_cbs.crypto_negotiate(ARQ_NEG_CALL_IN, ev->remote_call, ev->session_id, ev->crypto);
            if (g_cbs.compression_negotiate)
                g_cbs.compression_negotiate(ARQ_NEG_CALL_IN, ev->remote_call, ev->session_id, ev->compress);
            /* A new session takes the CALL's bandwidth; a repeat keeps the
             * session's, like its nonce and rung: the caller adopts whatever
             * an ACCEPT of it says (specs/connect/ConnectHandshake.tla). */
            arq_set_session_bw(ev->bw_hz, true);
            sess->car_nonce    = session_nonce();
            sess->car_rx_level = session_start_level(ev->rx_snr);   /* the ACCEPT names it */
            /* How the caller hears us it reports in its first frame, which
             * comes before we send any control.  (Not "an MFSK CALL means it
             * cannot hear us": the caller escalates just the same when it is
             * we who cannot hear its control-mode CALLs.)  But we may not
             * hear them: a CALL that reached us only on MFSK says so whatever
             * its SNR -- under a Doppler spread no OFDM mode decodes, and a
             * session started on DATAC1 by the SNR sent its first round into
             * a callee that never heard it (Go harness, ccir-flutter, itur-ld,
             * -hm, -hd: 0 bytes at every SNR).  The floor then, until an OFDM
             * frame proves otherwise (carousel.c, CAR_DEAF_HARD).  For good
             * from a caller that transmits only MFSK (CAR_DEAF_MFSK_TX). */
            sess->car_ctl_deaf = ev->tx_mfsk ? CAR_DEAF_MFSK_TX
                               : connect_deaf(ev) || mercury_mode_is_mfsk(ev->mode);
            if (sess->car_ctl_deaf) sess->car_rx_level = 0;
            sess->car_my_snr = ev->rx_snr;
            sess->car_call_snr = ev->rx_snr;
        }
        if (sess->call_rx_mode == MERCURY_MODE_MFSK_SC)
            sess->car_call_snr = short_call_report(ev->rx_snr);
        sess->car_peer_ctl_deaf = false;
        sess->tx_retries_left = ARQ_ACCEPT_RETRY_SLOTS;
        /* A late first CALL holds the scanner but waits for a new CALL. */
        sess->accept_tx_pending = !late && accept_keys(sess);
        /* Off the listen mode: here, not in sess_enter, because LISTENING
         * keeps peer_tx_mode on the broadcast mode.  The carousel binds the
         * decoder to the peer's rung once it runs. */
        sess->payload_mode       = FREEDV_MODE_DATAC15;
        sess->peer_tx_mode       = FREEDV_MODE_DATAC15;
        /* Do NOT send ACCEPT immediately: the caller's PTT-OFF may not have
         * happened yet when we decode the last samples of their CALL frame.
         * Wait ARQ_CHANNEL_GUARD_MS so their relay is in RX before we TX. */
        sess_enter(sess, ARQ_CONN_ACCEPTING,
                   time_now_ms() + ARQ_CHANNEL_GUARD_MS,
                   ARQ_EV_TIMER_RETRY);
        if (g_cbs.notify_pending)
            g_cbs.notify_pending(ev->remote_call, ev->local_call);
        break;
    }

    case ARQ_EV_RX_ACCEPT:
        /* We gave up CALLING (retries exhausted) and returned to LISTENING,
         * but the callee is still retrying ACCEPT from our earlier CALL.
         * We already told the TNC "DISCONNECTED", so we can't reconnect.
         * Send a DISCONNECT to tell the peer to stop retrying.
         *
         * One reply guard later, like every other answer: the ACCEPT decodes
         * before its tail has played out, and the callee's radio is still
         * keyed then.  Keyed at once, the DISCONNECT went out 10 ms after the
         * decode, over the callee's PTT-OFF, and was lost; the callee sat in
         * ACCEPTING, holding its scanning host, until the caller's next CALL
         * (on air, VE4KLM -> K7EK, 2026-11-25 10:36:59Z: JNOS had given up
         * the CONNECT at 60 s, 11 s before K7EK's MFSK ACCEPT decoded).
         *
         * Only for a CALL we sent, and the station we called. A callee
         * owns no such reply slot, even when its linger timer expired
         * under a keyed answer. A second decode during a reply guard
         * must not key an immediate DISCONNECT either. */
        if (sess->call_sends_done > 0 && !sess->tx_active && sess->deadline_ms == UINT64_MAX &&
            ev->session_id == sess->session_id &&
            ev->car_called_crc == arq_protocol_callsign_crc16(sess->remote_call))
        {
            HLOGI(LOG_COMP, "Stale ACCEPT in LISTENING — sending DISCONNECT to peer after the reply guard");
            sess->deadline_ms    = time_now_ms() + ARQ_CHANNEL_GUARD_MS;
            sess->deadline_event = ARQ_EV_TIMER_ACK;
        }
        break;

    case ARQ_EV_TIMER_ACK:
        /* The reply guard after a stale ACCEPT (RX_ACCEPT above) is over, or
         * the slot a lingering caller's keydown left us has opened
         * (linger_heard). */
        if (answering_repeat(sess))
        {
            await_repeat(sess);
            g_cbs.send_pattern(CAR_PATTERN_ACK);
            break;
        }
        sess->deadline_event = ARQ_EV_TIMER_RETRY;
        /* car_stop has cleared car_session. Only the lingering poll
         * slot belongs to that session, not a stale ACCEPT. */
        send_disconnect_on(sess, session_ctl_mode(sess), 1, sess->teardown == ARQ_TD_LINGER);
        /* Cover the gap before TX_STARTED. Neither a duplicate ACCEPT
         * nor a station ID may queue on top of this answer. As for the
         * linger, bound the wait in case no TX event comes. */
        uint64_t aired = time_now_ms() + car_keydown_ms(session_ctl_mode(sess)) + ARQ_CHANNEL_GUARD_MS;
        if (sess->teardown == ARQ_TD_LINGER)
        {
            /* Its time may be up before TX_STARTED: not before the
             * DISCONNECT has had its air (TIMER_RETRY), so the linger, and
             * the host it holds, outlast it (TX_COMPLETE ends it then). */
            sess->tx_retries_left--;
            sess->deadline_ms = linger_end_ms(sess) > aired ? linger_end_ms(sess) : aired;
        }
        else
            sess->deadline_ms = aired;
        break;

    case ARQ_EV_TX_COMPLETE:
        /* Our answer to a lingering caller is off the air: the last of them
         * ends the linger, as does its end coming while one was keyed (the
         * host stays held meanwhile: arq.c, linger_hold). */
        if (sess->teardown == ARQ_TD_LINGER)
        {
            if (sess->tx_retries_left == 0)
                end_linger(sess, "our DISCONNECT sent again");
            else if (time_now_ms() >= linger_end_ms(sess))
                end_linger(sess, "nothing more from it");
            if (sess->teardown != ARQ_TD_LINGER)
                sess->deadline_ms = UINT64_MAX;
        }
        /* Our answer to a repeat is off the air: plain frames only again. */
        else if (answering_repeat(sess) && sess->deadline_event == ARQ_EV_TIMER_RETRY)
        {
            car_set_seed(sess, 0);
            await_repeat(sess);
        }
        break;

    case ARQ_EV_APP_CONNECT:
        release_fallback_hold(sess);   /* the host calls out: the call it held is gone */
        sess_enter(sess, ARQ_CONN_DISCONNECTED, UINT64_MAX, ARQ_EV_TIMER_RETRY);
        fsm_disconnected(sess, ev);
        break;

    case ARQ_EV_APP_STOP_LISTEN:
        release_fallback_hold(sess);   /* as in ACCEPTING: the pending call is gone */
        if (sess->accept_fallback && sess->crc_seed)
            arq_clear_session_bw();    /* ...and its bandwidth with it */
        /* LISTEN OFF can cancel a guard, not a frame already queued. */
        sess_enter(sess, ARQ_CONN_DISCONNECTED,
                   late_reply_queued(sess) ? sess->deadline_ms : UINT64_MAX, ARQ_EV_TIMER_RETRY);
        break;

    case ARQ_EV_RX_CAROUSEL:
        if (sess->accept_fallback && sess->crc_seed)
        {
            /* A diversity receiver can hear both MFSK listeners. Only
             * the session's floor or its original rung can start it. */
            if (mercury_mode_is_mfsk(ev->mode) && ev->mode != sess->peer_tx_mode &&
                ev->mode != sess->floor_mode)
                break;
            car_connect_callee(sess, ev);
        }
        else if (sess->teardown == ARQ_TD_LINGER)
            linger_heard(sess, ev);
        break;

    case ARQ_EV_TIMER_RETRY:
        if (sess->teardown == ARQ_TD_LINGER)
        {
            /* A DISCONNECT of ours still on the air ends it (TX_COMPLETE). */
            if (!sess->tx_active)
                end_linger(sess, "nothing more from it");
            sess->deadline_ms = UINT64_MAX;
            break;
        }
        if (sess->teardown == ARQ_TD_HOLDING)
        {
            /* The host may hop now. A late timer must not extend the
             * decoder's fallback: both deadlines count from the ACCEPT,
             * not from the dispatch that releases the host. */
            HLOGI(LOG_COMP, "Nothing from %s in the %d s after our last ACCEPT: the host is released",
                  sess->remote_call, ARQ_ACCEPT_FALLBACK_HOLD_MS / 1000);
            uint64_t fallback_end = sess->teardown_deadline_ms;
            release_fallback_hold(sess);
            if (time_now_ms() < fallback_end)
            {
                sess->deadline_ms = fallback_end;
                break;
            }
            sess->deadline_ms = UINT64_MAX;
        }
        if (!sess->accept_fallback)
        {
            /* The wait for a repeat is over; the seed is there only if the
             * TX_COMPLETE of our answer never came. */
            sess->deadline_ms = UINT64_MAX;
            if (sess->crc_seed)
                car_set_seed(sess, 0);
            break;
        }
        /* The ACCEPT-exhaustion fallback ran out: the caller never came. */
        end_accept_fallback(sess);
        break;

    case ARQ_EV_RX_PATTERN:
        /* The caller heard our DISCONNECT again and answered it: it has left,
         * so the linger need not run to its end (in the sim, a caller gone
         * at 46.5 s held the host to 93 s). */
        if (linger_answered(sess) && !sess->tx_active && !ev->pattern_break)
        {
            end_linger(sess, "it heard our DISCONNECT");
            sess->deadline_ms = UINT64_MAX;
        }
        break;

    case ARQ_EV_RX_DISCONNECT:
        /* A lingering caller has ended the session itself. */
        if (sess->teardown == ARQ_TD_LINGER && ev->session_id == sess->session_id)
        {
            end_linger(sess, "it hung up too");
            sess->deadline_ms = UINT64_MAX;
            break;
        }
        /* The caller we stopped answering has given up: no frame of that
         * session is coming, so stop waiting for one (see fsm_accepting). */
        if (sess->accept_fallback && sess->crc_seed && ev->session_id == sess->session_id)
        {
            HLOGI(LOG_COMP, "DISCONNECT from the caller we answered: no longer waiting for it");
            release_fallback_hold(sess);
            end_accept_fallback(sess);
            sess->deadline_ms = UINT64_MAX;
        }
        /* The caller did not hear our answer (await_repeat). */
        else if (awaiting_repeat(sess) && ev->session_id == sess->session_id &&
                 !sess->crc_seed && !sess->tx_active && g_cbs.send_pattern)
        {
            HLOGI(LOG_COMP, "%s's DISCONNECT again: it did not hear our answer, sent again",
                  sess->remote_call);
            /* Not car_set_seed: the session's bandwidth is cleared by now,
             * and the pattern goes at the geometry the session had. */
            sess->crc_seed = car_seed(sess, false);
            if (g_cbs.set_crc_seed)
                g_cbs.set_crc_seed(sess->crc_seed);
            sess->deadline_ms    = time_now_ms() + ARQ_CHANNEL_GUARD_MS;
            sess->deadline_event = ARQ_EV_TIMER_ACK;
        }
        break;

    case ARQ_EV_APP_DISCONNECT:
        /* The host's DISCONNECT or ABORT ends the call we answered, as it does
         * in ACCEPTING: no CONNECTED is to follow it, and a host still held
         * on PENDING is told it is gone (its DISCONNECTED came from arq.c). */
        if (sess->accept_fallback && sess->crc_seed)
        {
            HLOGI(LOG_COMP, "The host hung up: no longer waiting for %s", sess->remote_call);
            release_fallback_hold(sess);
            end_accept_fallback(sess);
            sess->deadline_ms = UINT64_MAX;
        }
        break;

    default:
        break;
    }
}

/* Has this call gone on past arq:call_max_s (0: no cap)?  From entering
 * CALLING, which happens once per call (APP_CONNECT). */
static bool call_over_time(const arq_session_t *sess)
{
    int cap_s = atomic_load(&arq_call_max_s);
    return cap_s > 0 && time_now_ms() - sess->state_enter_ms >= (uint64_t)cap_s * 1000;
}

/* A CALL waits while a frame we caught is arriving (decoder_hears_frame; not
 * the energy busy detector, off by default and not to hold CALLs): an ACCEPT
 * that came late, or another station's frame, is no place for a CALL.  (The
 * ACCEPT to a repeat, on the floor, no longer outlasts the interval:
 * call_interval_s.)  Once held, also until that frame could have decoded: a CALL keyed
 * as the ACCEPT ended went out from a caller connected a moment later, and the
 * callee answered it over the caller's first round (sim, asym:-4:-9).  At most
 * one floor frame's airtime and its decode, then we key regardless. */
static bool call_must_wait(arq_session_t *sess)
{
    /* the floor's frame, or the 500 Hz MFSK's after a CALL there */
    int longest = mercury_mode_mfsk_geom(call_answer_carrier(sess)) == MERCURY_MODE_MFSK_N32
                ? MERCURY_MODE_MFSK_N32
                                                                    : arq_floor_mode(arq_get_bw());
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(longest);
    float frame_ms = (tm ? tm->frame_duration_s : 13.5f) * 1000.0f;
    unsigned cap = (unsigned)((frame_ms + ARQ_CALL_DECODE_WAIT_MS) / ARQ_CHANNEL_DEFER_MS) + 1;
    uint64_t now = time_now_ms();
    bool busy = decoder_hears_frame(sess) ||
                (sess->defer_count > 0 && sess->last_rx_sync_ms &&
                 now < sess->last_rx_sync_ms + ARQ_CALL_DECODE_WAIT_MS);
    if (!busy || sess->defer_count >= cap)
    {
        sess->defer_count = 0;
        return false;
    }
    if (sess->defer_count++ == 0)
        HLOGD(LOG_COMP, "CALL held: a frame is arriving");
    sess->deadline_ms = now + ARQ_CHANNEL_DEFER_MS;
    return true;
}

/* This call's share of the spread after a hold (ARQ_CALL_RIVAL_SPREAD_MS):
 * from our callsign and the call's start, so two callers released by the
 * same exchange draw apart, and it is the same at every look. */
static uint64_t rival_spread_ms(const arq_session_t *sess)
{
    char my_call[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, NULL, NULL, sizeof(my_call));
    uint64_t x = sess->state_enter_ms ^
                 ((uint64_t)arq_protocol_callsign_crc16(my_call) << 40) ^
                 0x9E3779B97F4A7C15ULL;
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x % (ARQ_CALL_RIVAL_SPREAD_MS + 1);
}

/* In CALLING: until when the station we call (sess->remote_call) holds our
 * CALLs, taking another caller (0: never heard so).  At most
 * ARQ_CALL_RIVAL_MAX_MS into the call, arq:call_max_s or not; the spread
 * comes after either bound, so two callers held to their ceilings do not
 * release together either. */
static uint64_t rival_hold_until(const arq_session_t *sess, arq_rival_seen_t *seen)
{
    arq_rival_seen_t s;
    if (!sess->remote_call[0] ||
        !arq_protocol_rival_seen(arq_protocol_callsign_crc16(sess->remote_call), &s))
        return 0;
    if (seen)
        *seen = s;
    uint64_t base = s.at_ms + ARQ_CALL_RIVAL_HOLD_MS;
    uint64_t cap = sess->state_enter_ms + ARQ_CALL_RIVAL_MAX_MS;
    return (base < cap ? base : cap) + rival_spread_ms(sess);
}

/* The hold, said where it starts or grows: at our CONNECT, or at the RX_RIVAL
 * that proves it.  Nothing when it does not hold now. */
static void log_rival_hold(const arq_session_t *sess, bool extended)
{
    arq_rival_seen_t s;
    uint64_t now = time_now_ms();
    uint64_t until = rival_hold_until(sess, &s);
    if (until <= now)
        return;
    unsigned long long ago = (now - s.at_ms) / 1000, left = (until - now + 999) / 1000;
    if (extended)
        HLOGD(LOG_COMP, "CALL hold: more of %s's other connect heard, %llu s more",
              sess->remote_call, left);
    else if (s.own)
        HLOGI(LOG_COMP, "CALL held: %s is connecting with another station (heard %llu s ago) "
              "-- not calling over it, %llu s more", sess->remote_call, ago, left);
    else
        HLOGI(LOG_COMP, "CALL held: %s is being called by %s (first heard %llu s ago) "
              "-- not calling over it, %llu s more", sess->remote_call,
              s.other[0] ? s.other : "another station", ago, left);
}

/* A CALL waits while the station we call is taking another caller
 * (ARQ_CALL_RIVAL_HOLD_MS, arq_protocol_rival_heard): its own ACCEPT, CALL,
 * or an ACCEPT to it, or a third station's first CALL to it.  It is about to
 * be in a session we cannot join, and mostly cannot hear: the escalation to
 * the floor that follows unanswered CALLs keyed 13.5 s and 27 s CALLs over
 * it (on air, KG9NI calling K7EK while K7EK answered N3JXB, 1.9.26,
 * 2026-11-26 22:21Z: three floor CALLs over the session, 3 minutes).  No
 * frame of ours renews it: a sync says nothing of whose frame it is, and a
 * callee waiting for us keys ACCEPTs we may not decode.  No retry slot is
 * spent while held; arq:call_max_s keeps running (call_over_time is checked
 * first, and the hold's timer stops at it), and ARQ_CALL_RIVAL_MAX_MS ends
 * the hold with call_max_s = 0 too.
 *
 * Sets the deadline to the hold's end when it holds. */
static bool call_held_for_rival(arq_session_t *sess)
{
    uint64_t now = time_now_ms();
    uint64_t until = rival_hold_until(sess, NULL);
    if (now >= until)
    {
        if (until && sess->deadline_ms == until)      /* this hold's timer */
        {
            if (until == sess->state_enter_ms + ARQ_CALL_RIVAL_MAX_MS + rival_spread_ms(sess))
                HLOGI(LOG_COMP, "CALL resumes: held %d s, the most one call waits",
                      ARQ_CALL_RIVAL_MAX_MS / 1000);
            else
                HLOGI(LOG_COMP, "CALL resumes: nothing more of %s's other connect heard",
                      sess->remote_call);
        }
        return false;
    }
    sess->deadline_ms = until;
    int cap_s = atomic_load(&arq_call_max_s);
    if (cap_s > 0 && sess->state_enter_ms + (uint64_t)cap_s * 1000 < until)
        sess->deadline_ms = sess->state_enter_ms + (uint64_t)cap_s * 1000;
    return true;
}

static void fsm_calling(arq_session_t *sess, const arq_event_t *ev)
{
    switch (ev->id)
    {
    case ARQ_EV_RX_ACCEPT:
        /* Ours only if it answers this session and comes from the station we
         * called: the session id, our own CRC (checked on arrival) and the
         * called station's CRC -- the callee's callsign is not on the air. */
        if (ev->session_id != sess->session_id ||
            ev->car_called_crc != arq_protocol_callsign_crc16(sess->remote_call))
            break;
        /* arq:answer_bw500 off, and we called wide: the station we called
         * listens at BW500, so its ACCEPT would make this a 500 Hz session.
         * The call ends: it answers every CALL of this session the same way.
         * On air, K7EK (BW2300, off) -> KG9NI, 2026-12-19 16:35Z: the CALL
         * fell in a BW500 slot of KG9NI's scanner, and K7EK keyed five 27 s
         * MFSK500 polls.  A host that set BW500 itself asked for 500 Hz.
         *
         * One DISCONNECT, a reply guard later, frees the callee, as the
         * answer to a stale ACCEPT does (fsm_accepting, RX_DISCONNECT): it
         * would hold its scanner in that slot until its ACCEPTs ran out
         * (90 s, #843 review).  From DISCONNECTING, not from idle: BPQ32
         * calls with LISTEN OFF, and the host, told once the DISCONNECT is
         * out, does not retune under it. */
        if ((ev->bw_hz == ARQ_BANDWIDTH_NARROW_HZ || narrow_floor(ev->mode, ev->car_call_snr)) &&
            arq_get_bw() != ARQ_BANDWIDTH_NARROW_HZ && !atomic_load(&arq_answer_bw500))
        {
            HLOGI(LOG_COMP, "CALL: %s answered at 500 Hz -- giving up, not connecting "
                  "(arq:answer_bw500 is off)", sess->remote_call);
            sess->tx_retries_left = 0;
            /* On the control mode: an earlier session's floor, which may be
             * the 500 Hz MFSK, is not this call's (session_ctl_mode). */
            sess->ctl_floor_at_stop = false;
            sess->floor_mode = arq_floor_mode(arq_get_bw());
            sess_enter(sess, ARQ_CONN_DISCONNECTING,
                       time_now_ms() + ARQ_CHANNEL_GUARD_MS, ARQ_EV_TIMER_ACK);
            break;
        }
        arq_set_session_bw(ev->bw_hz, false);
        sess->car_peer_ctl_deaf = ev->car_ctl_deaf;
        sess->car_tx_level = sess->car_peer_ctl_deaf ? 0 : ev->car_level;
        sess->car_call_snr = ev->car_call_snr;
        if (sess->car_tx_level > session_max_level())
            sess->car_tx_level = session_max_level();
        sess->car_rx_level = session_start_level(ev->rx_snr);
        /* An ACCEPT heard only on MFSK, to an MFSK CALL: as the callee's MFSK
         * CALL above.  One to a repeat on the control mode (accept_carrier)
         * says only that an ACCEPT there was lost -- the callee decoded our
         * control-mode CALLs -- so the SNR decides: taken as deafness, a lost
         * frame's worth of bad luck put a good link's control on the floor
         * (sim, nvis: a callee's DISCONNECT 12.4 -> 17.1 s).  For good from a
         * callee that transmits only MFSK (CAR_DEAF_MFSK_TX). */
        sess->car_ctl_deaf = ev->tx_mfsk ? CAR_DEAF_MFSK_TX
                           : connect_deaf(ev) ||
                             (mercury_mode_is_mfsk(ev->mode) && mercury_mode_is_mfsk(sess->call_carrier));
        if (sess->car_ctl_deaf) sess->car_rx_level = 0;
        sess->car_my_snr   = ev->rx_snr;
        if (g_cbs.crypto_negotiate)
            g_cbs.crypto_negotiate(ARQ_NEG_ACCEPT_IN, sess->remote_call, sess->session_id, ev->crypto);
        if (g_cbs.compression_negotiate)
            g_cbs.compression_negotiate(ARQ_NEG_ACCEPT_IN, sess->remote_call, sess->session_id, ev->compress);
        if (g_cbs.notify_connected)
            g_cbs.notify_connected(sess->remote_call, sess->local_call, true);
        sess_enter(sess, ARQ_CONN_CONNECTED, UINT64_MAX, ARQ_EV_TIMER_CAROUSEL);
        sess->car_nonce = ev->car_nonce;
        sess->call_rx_mode = ev->mode;   /* the ACCEPT's carrier: the session's floor */
        /* That carrier, which a weak link's is not the control mode: the log
         * said DATAC16 for a connect made on MFSK. */
        if (g_timing)
            arq_timing_record_connect(g_timing, sess->call_rx_mode > 0 ? sess->call_rx_mode : sess->control_mode);
        car_set_seed(sess, car_seed(sess, true));
        car_start(sess, NULL, time_now_ms());
        /* A car that could not start (the compression models did not allocate,
         * and the peer took the offer) ends the session now, before the first
         * round is keyed: that round would be plain blocks at a peer that reads
         * them as compressed (#803 review). */
        car_fail_closed(sess, time_now_ms());
        break;

    case ARQ_EV_RX_ACCEPT_OLD:
        /* The station we called answered, from a protocol minor we do not
         * connect to (arq.c, ARQ_CONNECT_MINOR_MIN): no CALL of ours will
         * ever connect to it.  Calling on, every CALL kept it answering, and
         * a scanning gateway answering holds its scanner on the channel: on
         * air, KG9NI (minor 3) -> K7EK (1.9.26, minor 2), 2026-11-29, three
         * calls of 300 s, 18 ACCEPTs decoded and ignored, K7EK held 427, 304
         * and 246 s.  Ours by the same checks as a connecting ACCEPT. */
        if (ev->session_id != sess->session_id ||
            ev->car_called_crc != arq_protocol_callsign_crc16(sess->remote_call))
            break;
        HLOGI(LOG_COMP, "CALL: %s answered on a protocol minor this build does not connect to "
              "-- giving up, not calling on", sess->remote_call);
        sess->tx_retries_left = 0;
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        break;

    case ARQ_EV_TX_COMPLETE:
        /* CALL frame just finished transmitting: re-anchor the retry deadline
         * to PTT-OFF rather than to whenever the frame was queued.
         *
         * fsm_accepting already does this for ACCEPT; CALLING never got the
         * same treatment, and the arithmetic is unforgiving.  The retry
         * interval is measured from the TIMER_RETRY that *queued* the CALL,
         * but the CALL itself occupies ~3.7 s of DATAC16 airtime, and the peer
         * cannot even begin its ACCEPT until our PTT drops.  With the default
         * interval that leaves the retransmission firing at roughly the same
         * moment the ACCEPT is arriving -- so the retry keys the transmitter on
         * top of the reply it was waiting for, on essentially every connect.
         * Measuring the interval from here gives the peer a full turnaround. */
        sess->deadline_ms = retry_deadline_from_s(sess, call_interval_s(sess));
        break;

    case ARQ_EV_TIMER_RETRY:
        /* No new CALL past arq:call_max_s, whatever RETRIES left: BPQ32's
         * RETRIES 20 kept a station calling an unanswering path for ~8 min
         * (K7EK, 18 times in two days).  Checked when a CALL comes due, so
         * the last one keyed still has its full wait for the ACCEPT. */
        if (sess->tx_retries_left > 0 && call_over_time(sess))
        {
            HLOGI(LOG_COMP, "CALL: %d s of calling (arq:call_max_s), %d CALLs not sent -- giving up",
                  (int)((time_now_ms() - sess->state_enter_ms) / 1000), sess->tx_retries_left);
            sess->tx_retries_left = 0;
        }
        if (sess->tx_retries_left > 0 && call_held_for_rival(sess))
            break;
        if (sess->tx_retries_left > 0 && call_must_wait(sess))
            break;
        if (sess->tx_retries_left > 0)
        {
            sess->tx_retries_left--;
            send_call_accept(sess, false);
            /* Deadline is re-anchored on TX_COMPLETE above; this is the
             * fallback if that event is ever missed. */
            sess->deadline_ms = retry_deadline_from_s(sess, call_interval_s(sess));
        }
        else
        {
            notify_session_ended(sess);
            enter_idle_after_call(sess);
        }
        break;

    /* VARA-compatible: LISTEN OFF drops the link, it does not merely stop
     * accepting new ones.  A host asserting a transmitter interlock (BPQ32
     * INTERLOCK, frequency scanners) sends LISTEN OFF to mean "release the
     * radio now" — honouring it only in LISTENING left us retrying CALL/ACCEPT
     * over another port that had already taken the channel.
     *
     * Acted on immediately here, with no grace period.  The grace in ACCEPTING
     * exists for one specific race: a scanning host can send LISTEN OFF just
     * before it processes the PENDING we sent it.  PENDING announces an INCOMING
     * call, so it is never sent while we are CALLING — there is nothing for the
     * host to be racing against, and delaying its channel release would only
     * keep a radio it asked for. */
    case ARQ_EV_APP_STOP_LISTEN:
    case ARQ_EV_APP_DISCONNECT:
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        break;

    default:
        break;
    }
}

/* The callee hears its caller's first carousel frame: the session is up.
 * From ACCEPTING, or from LISTENING after the ACCEPT-exhaustion fallback. */
static void car_connect_callee(arq_session_t *sess, const arq_event_t *ev)
{
    sess->accept_fallback = false;
    sess->car_tx_level = -1;          /* the caller's frames will say */
    if (g_cbs.notify_connected)
        g_cbs.notify_connected(sess->remote_call, sess->local_call, false);
    if (g_timing)   /* the carrier our ACCEPT went on */
        arq_timing_record_connect(g_timing, sess->call_rx_mode > 0 ? sess->call_rx_mode : sess->control_mode);
    /* A LISTEN OFF deferred by the grace period is honoured here, read before
     * entering CONNECTED resets it: dropped on the way, the successful
     * handshake silently swallowed the host's channel release. */
    bool release = sess->teardown == ARQ_TD_LISTEN_OFF;
    sess_enter(sess, ARQ_CONN_CONNECTED, UINT64_MAX, ARQ_EV_TIMER_CAROUSEL);
    if (release)
    {
        HLOGI(LOG_COMP, "connected with a deferred LISTEN OFF — releasing the radio");
        if (g_timing) arq_timing_record_disconnect(g_timing, "listen_off");
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        return;
    }
    uint64_t now = time_now_ms();
    car_start(sess, ev, now);
    if (g_timing) g_timing->frames_rx++;
    car_note_fade(sess->car, ev->mode, ev->from_control, ev->rx_fade_db);
    car_on_frame(sess->car, now, ev->payload, ev->payload_len, ev->mode, ev->from_control, ev->rx_snr,
                     ev->rx_age_ms);
    car_fail_closed(sess, now);
}

static void fsm_accepting(arq_session_t *sess, const arq_event_t *ev)
{
    switch (ev->id)
    {
    case ARQ_EV_RX_CAROUSEL:
        if (sess->crc_seed)
            car_connect_callee(sess, ev);
        break;

    case ARQ_EV_RX_CALL:
        /* Another station's CALL: we are answering this one, so it goes
         * unanswered. */
        if (strcasecmp(ev->remote_call, sess->remote_call) != 0)
        {
            HLOGI(LOG_COMP, "CALL from %s while answering %s: ignored", ev->remote_call, sess->remote_call);
            break;
        }
        /* Too old to answer (call_too_late): the caller is there, so the
         * window stays open and the scanner held, but no ACCEPT, and the
         * carrier the next one goes on is left as it was.  Checked before
         * the another-session switch below: a CALL of an earlier session
         * decoded late is a stale frame, not a redial, and is never taken
         * as "the caller CONNECTed again" (on air, KG9NI <- K7EK,
         * 2026-11-17 21:19: an old session's CALL surfaced after the new
         * CONNECT; answering it cost the attempt).  A late CALL of another
         * session re-arms this answer's budget like a repeat does: harmless,
         * the caller is evidently there, and its next CALL, decoded on
         * time, gets the switch. */
        if (call_too_late(sess, ev))
        {
            sess->tx_retries_left = ARQ_ACCEPT_RETRY_SLOTS;
            if (g_cbs.notify_pending_again)
                g_cbs.notify_pending_again(sess->remote_call);
            break;
        }
        /* Our caller in another session: its application has CONNECTed again
         * (a session id is picked per CONNECT), so it has left the one we
         * answer, and only the new one can complete.  Answer it, fresh, as
         * fsm_connected does a peer that calls again.  Ignored, the callee
         * answered the dead session until its ACCEPTs ran out and never the
         * live one (on air: K7EK <- N3JXB, 2026-11-18 06:06, three CALLs
         * ignored, 3 min).  Not while the host's LISTEN OFF waits out the
         * grace period: it wants the radio back.  Nor while the ACCEPT we
         * keyed for the session we answer could still be answered: the
         * caller may have taken it, and its first frames could be on their
         * way -- a CALL of another session then is a stale frame, and
         * dropping the seed would drop those frames too (the caller's next
         * CALL, outside the window, still gets the switch). */
        if (!same_call(sess, ev))
        {
            if (sess->teardown == ARQ_TD_LISTEN_OFF)
            {
                HLOGI(LOG_COMP, "CALL from %s in another session while the host's LISTEN OFF waits: ignored",
                      ev->remote_call);
                break;
            }
            if (sess->crc_seed != 0 && !sess->accept_tx_pending &&
                sess->tx_retries_left == ARQ_ACCEPT_RETRY_SLOTS - 1)
            {
                HLOGI(LOG_COMP, "CALL from %s in another session while our ACCEPT could still be answered: ignored",
                      ev->remote_call);
                break;
            }
            /* ...but not at 500 Hz, or on the 500 Hz MFSK, with
             * arq:answer_bw500 off: the call we
             * answer ends without a session, as when its ACCEPTs run out with
             * no fallback -- the host's PENDING cancelled and the session
             * bandwidth it set cleared -- and the redial is not answered. */
            if (refuses_narrow(ev))
            {
                HLOGI(LOG_COMP, "CALL from %s in another session %s: it left the one we answer, "
                      "and this one is not answered (arq:answer_bw500 is off)",
                      ev->remote_call, narrow_words(ev));
                car_set_seed(sess, 0);
                sess->accept_fallback = false;
                arq_clear_session_bw();
                if (g_cbs.notify_cancelpending)
                    g_cbs.notify_cancelpending();
                sess_enter(sess, ARQ_CONN_LISTENING, UINT64_MAX, ARQ_EV_TIMER_RETRY);
                break;
            }
            HLOGI(LOG_COMP, "CALL from %s in another session: it left the one we answer -- answering this one",
                  ev->remote_call);
            car_set_seed(sess, 0);
            sess_enter(sess, ARQ_CONN_LISTENING, UINT64_MAX, ARQ_EV_TIMER_RETRY);
            sess->accept_fallback = false;
            arq_fsm_dispatch(sess, ev);   /* the CALL, now in LISTENING */
            return;
        }
        /* A repeat on the 500 Hz MFSK with arq:answer_bw500 off: the caller is
         * there, so the window stays open and the scanner held, but no ACCEPT
         * goes on that carrier.  Its next CALL on another one gets it.  An
         * ACCEPT still owed to an earlier CALL waits for that one too: this
         * CALL shows the caller has moved on. */
        if (refuses_narrow_carrier(ev))
        {
            HLOGI(LOG_COMP, "CALL from %s again on the 500 Hz MFSK: not answered there "
                  "(arq:answer_bw500 is off)", ev->remote_call);
            sess->tx_retries_left   = ARQ_ACCEPT_RETRY_SLOTS;
            sess->accept_tx_pending = false;
            if (g_cbs.notify_pending_again)
                g_cbs.notify_pending_again(sess->remote_call);
            break;
        }
        /* Caller is still retrying CALL (our previous ACCEPT was lost). Reset
         * the retry counter so the ACCEPTING window stays open long enough for
         * the caller to decode the next ACCEPT and start sending data.
         *
         * ...and re-anchor the retry to NOW, rather than letting the deadline
         * set at TX_COMPLETE run its full course.  That deadline is sized to
         * hold the RX window open for the caller's first DATA burst, so it is
         * many seconds long.  Waiting it out here is wrong twice over:
         *
         *   - It is the wrong question.  A CALL just arrived, which is proof
         *     the caller is still in CALLING and has NOT begun a data burst,
         *     so there is nothing for the long window to protect.
         *   - It desynchronises us from the caller.  The caller retries CALL
         *     every arq_protocol_call_interval_s(), so a retransmitted ACCEPT
         *     drifts into the middle of a CALL, and the caller is deaf over
         *     its own transmission.
         *
         * Answering one channel guard after the CALL puts the ACCEPT in the
         * gap the caller has just opened by dropping PTT -- the same schedule
         * fsm_listening uses for the first ACCEPT, and for the same reason. */
        sess->tx_retries_left   = ARQ_ACCEPT_RETRY_SLOTS;
        sess->deadline_ms       = time_now_ms() + ARQ_CHANNEL_GUARD_MS;
        /* The same ACCEPT again -- the rung, the deafness and the nonce of the
         * first: the caller may decode any of them, and ends that read
         * different ones would cut different pieces and seed different CRCs.
         * (It re-measured here once, and the ends could disagree: spec R25.)
         * Answer on the carrier THIS CALL came on: a caller escalates when it
         * hears none of our ACCEPTs -- a weak return path -- and an answer
         * kept on DATAC16 kept failing the same way (#235).  A repeat on
         * DATAC16 says the same thing, sooner: the floor (accept_carrier). */
        sess->call_rx_mode = accept_carrier(sess, ev);
        if (sess->call_rx_mode == MERCURY_MODE_MFSK_SC)
            sess->car_call_snr = short_call_report(ev->rx_snr);
        log_accept_carrier(sess, ev);
        sess->accept_tx_pending = accept_keys(sess);   /* answering a CALL we just heard */
        /* And PENDING again.  A scanning host holds its channel for a fixed
         * time per PENDING -- BPQ32 six scan intervals (VARA.c: "Time out
         * after 6 Scanintervals"), then hops, and the hop's LISTEN OFF
         * cancels us.  On air (K7EK <- KG9NI-7, 30 m, 2026-11-05) BPQ hopped
         * 84 s after the first PENDING, 17 s after we had answered a repeat
         * of the CALL: the caller was still there.  A CALL we hear is the
         * proof it is, so it holds the channel for another stretch. */
        HLOGI(LOG_COMP, "CALL from %s again: PENDING again (holds a scanning host's channel)",
              sess->remote_call);
        if (g_cbs.notify_pending_again)
            g_cbs.notify_pending_again(sess->remote_call);
        break;

    case ARQ_EV_TX_COMPLETE:
        /* ACCEPT frame just finished transmitting.  The peer (caller) will
         * start its first DATA frame (DATAC15, ~4400 ms) almost immediately
         * after our PTT drops.  The deadline that was set in TIMER_RETRY was
         * relative to when TIMER_RETRY fired — not to TX_COMPLETE — so it
         * only left ~4400 ms of RX window after PTT-OFF, which is barely
         * one DATAC15 frame.  Reset the deadline here so we always have
         * a full ARQ_ACCEPT_RX_WINDOW_MS window (guard + DATAC15 frame +
         * margin) measured from the moment our TX actually ends. */
        sess->deadline_ms = time_now_ms() + accept_rx_window_ms(sess);
        /* This deadline is a LISTENING window, not a retransmission timer.  An
         * ACCEPT is only ever correct one channel guard after a CALL we heard,
         * because that is the only moment we know the caller has dropped PTT
         * and is listening.  Firing one when this window expires has no phase
         * relationship to the caller at all, and lands in the middle of its
         * next CALL, where a half-duplex radio is deaf.
         *
         * This is a protocol invariant, not a reliability fix: the caller is
         * deaf over its own transmission, so a blind ACCEPT is wrong whether
         * or not it happens to collide in any given run.
         *
         * So mark the pending timer as "window", not "ACCEPT".  If the caller
         * is still calling we will hear it and answer that; if we cannot hear
         * it, transmitting blind only destroys someone else's burst. */
        sess->accept_tx_pending = false;
        break;

    case ARQ_EV_TIMER_RETRY:
        if (sess->teardown == ARQ_TD_LISTEN_OFF &&
            time_now_ms() - sess->state_enter_ms >= ARQ_LISTEN_OFF_GRACE_MS)
        {
            if (g_cbs.notify_cancelpending)
                g_cbs.notify_cancelpending();
            notify_session_ended(sess);
            enter_idle_after_call(sess);
            break;
        }
        if (sess->tx_retries_left > 0)
        {
            sess->tx_retries_left--;
            if (!sess->accept_tx_pending)
            {
                /* The RX window closed without the caller coming back.  Stay
                 * off the air -- see the TX_COMPLETE comment above -- and wait
                 * again, so the budget still bounds how long we hold the
                 * pending call open. */
                sess->deadline_ms = retry_deadline_from_s(sess, arq_protocol_call_interval_s());
                break;
            }
            /* Answering a CALL we heard: the caller dropped PTT one channel
             * guard ago and is listening now. */
            sess->accept_tx_pending = false;
            send_call_accept(sess, true);
            /* deadline is now managed via TX_COMPLETE above; set a generous
             * fallback here in case TX_COMPLETE is missed for any reason */
            sess->deadline_ms = retry_deadline_from_s(sess, arq_protocol_call_interval_s());
        }
        else
        {
            uint16_t seed = sess->crc_seed;
            int rx_mode = sess->peer_tx_mode;
            uint64_t now = time_now_ms();
            /* Our last ACCEPT: in ACCEPTING our last transmission is one
             * (last_tx_end_ms), and the hold and the fallback count from it,
             * as a caller that took it counts its silence from it.  A call
             * whose retries ran out with no ACCEPT keyed (no seed) has an
             * older one, or none: no hold, and no fallback to speak of. */
            bool keyed = sess->last_tx_end_ms != 0;
            uint64_t last_accept = keyed ? sess->last_tx_end_ms : now;
            /* The host stays held while a caller that took that ACCEPT may
             * still be on its way (ARQ_ACCEPT_FALLBACK_HOLD_MS): a
             * CANCELPENDING now lets a scanner hop before the connect. */
            uint64_t hold_until = last_accept + ARQ_ACCEPT_FALLBACK_HOLD_MS;
            bool hold = seed && keyed && hold_until > now;
            if (!hold && g_cbs.notify_cancelpending)
                g_cbs.notify_cancelpending();
            sess_enter_td(sess, ARQ_CONN_LISTENING, hold ? ARQ_TD_HOLDING : ARQ_TD_NONE,
                          UINT64_MAX, ARQ_EV_TIMER_RETRY);
            /* No ACCEPT went out (no seed): nothing can connect from here.
             * Release the bandwidth, and don't mark a fallback: even the
             * same CALL must negotiate the bandwidth again. */
            if (!seed)
                arq_clear_session_bw();
            /* Keep hearing the caller's carousel frames: it may be connected
             * already, and its first round is what completes the session. */
            if (seed)
            {
                sess->accept_fallback = true;
                car_set_seed(sess, seed);
                sess->peer_tx_mode = rx_mode;
                /* Bound the time off the broadcast decoder. The caller's
                 * own recovery and answer deadlines can run longer. */
                uint64_t fallback_end = last_accept + ARQ_CAR_PEER_LOST_MS;
                sess->deadline_ms = fallback_end > now ? fallback_end : now;
            }
            if (hold)
            {
                /* PENDING goes on every 20 s meanwhile (arq.c, pending_hold);
                 * the TIMER_RETRY at the hold's end releases the host. */
                sess->teardown_deadline_ms = sess->deadline_ms;
                sess->deadline_ms = hold_until;
                HLOGI(LOG_COMP, "ACCEPT retries spent: still holding the host for %s, %d s more",
                      sess->remote_call, (int)((hold_until - now + 999) / 1000));
            }
        }
        break;

    case ARQ_EV_RX_DISCONNECT:
        /* The caller has given up on this call.  Its host hung up while it was
         * still CALLING, and our ACCEPT reached it afterwards: it answers that
         * stale ACCEPT with a DISCONNECT (fsm_listening, RX_ACCEPT).  Nothing
         * more is coming, so release the channel now, as a host DISCONNECT
         * would.  On air (K7EK <- KG9NI-7, 2026-11-07 06:06 and 2026-11-08
         * 10:43) the DISCONNECT was decoded and ignored, and the callee held a
         * scanning host's channel 47 s and 104 s more, until BPQ32's PENDING
         * hold ran out.  No reply: the caller is back in LISTENING, expecting
         * none.  Only for this session: another station's DISCONNECT, or an
         * older session's, says nothing about this call. */
        if (ev->session_id != sess->session_id)
            break;
        HLOGI(LOG_COMP, "DISCONNECT from %s while answering its CALL: the caller gave up",
              sess->remote_call);
        if (g_cbs.notify_cancelpending)
            g_cbs.notify_cancelpending();
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        break;

    case ARQ_EV_APP_CONNECT:
        /* UUCP retried CONNECT while we're still accepting a previous call.
         * Abort the accept cycle and start calling.  The remote has likely
         * given up its CALLING attempt already (its retries exhausted), so
         * continuing to send ACCEPTs is pointless.  Transition through
         * DISCONNECTED → CALLING so the new session gets a fresh ID. */
        if (g_cbs.notify_cancelpending)
            g_cbs.notify_cancelpending();
        sess_enter(sess, ARQ_CONN_DISCONNECTED, UINT64_MAX, ARQ_EV_TIMER_RETRY);
        fsm_disconnected(sess, ev);
        break;

    /* See fsm_calling: LISTEN OFF releases the radio.  This is the state the
     * BPQ32 interlock report lands in — an inbound CALL we are answering with
     * ACCEPT retries. */
    case ARQ_EV_APP_STOP_LISTEN:
        if (time_now_ms() - sess->state_enter_ms < ARQ_LISTEN_OFF_GRACE_MS)
        {
            sess->teardown = ARQ_TD_LISTEN_OFF;
            sess->deadline_ms = sess->state_enter_ms + ARQ_LISTEN_OFF_GRACE_MS;
            break;
        }
        /* fall through */
    case ARQ_EV_APP_DISCONNECT:
        if (g_cbs.notify_cancelpending)
            g_cbs.notify_cancelpending();
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        break;

    default:
        break;
    }
}

/* A CONNECT that arrived during teardown: place it now that the station is idle.
 * Called from arq_fsm_dispatch() once the station is DISCONNECTED or LISTENING,
 * both of which handle APP_CONNECT as a fresh call -- one place, so every way a
 * session can end places the call, not only the ones that were thought of. */
static void fire_deferred_connect(arq_session_t *sess)
{
    if (!call_queued(sess))
        return;
    arq_event_t ev = { .id = ARQ_EV_APP_CONNECT };
    snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", sess->pending_connect_call);
    sess->pending_connect_call[0] = '\0';
    HLOGI(LOG_COMP, "Teardown complete: placing deferred call to %s", ev.remote_call);
    arq_fsm_dispatch(sess, &ev);
}

/* Hold a DISCONNECT back until it cannot land on a frame we invited.
 *
 * On air (bench run 12) the host hung up while a frame handing the peer the
 * turn was on the air.  The DISCONNECT keyed 42 ms after it ended -- and the
 * peer keyed its reply 0.9 s later; both were lost, and the DISCONNECT retry
 * clipped the reply's tail.  Listening alone cannot fix that: the invited
 * frame starts after the guard, so at the moment we would key there is
 * nothing yet to hear.
 *
 * So: never while we are still keyed; not before our last transmission's
 * reply window has passed, by which time an invited frame has started and a
 * decoder holds sync on it; and not until the peer has been quiet for one
 * reply guard, so its radio is back on receive.  Bounded like the other
 * deferrals: after ARQ_CHANNEL_DEFER_MAX steps we key regardless -- counted
 * from the end of our own keydown (ARQ_CHANNEL_DEFER_KEYED_MAX). */
static bool disconnect_must_wait(arq_session_t *sess)
{
    uint64_t now = time_now_ms();
    unsigned cap = sess->tx_active ? ARQ_CHANNEL_DEFER_KEYED_MAX : ARQ_CHANNEL_DEFER_MAX;
    /* ABORT's one DISCONNECT is not retried: keyed over a peer we can hear,
     * it is lost, and the peer sits out its watchdog.  It waits out a long
     * keydown of the peer's instead (sim, #531 review: a 19.5 s round of the
     * callee's, the cap reached 10 s into it). */
    if (sess->tx_retries_left == 0 && !sess->tx_active && peer_is_transmitting(sess))
        cap = ARQ_ABORT_HEARD_MAX;
    if (sess->defer_count >= cap)
    {
        HLOGW(LOG_COMP, "DISCONNECT deferral cap reached (%u) - keying anyway",
              (unsigned)sess->defer_count);
        sess->defer_count = 0;
        return false;
    }
    uint64_t clear_at = channel_clear_at(sess);

    if (!sess->tx_active && !peer_is_transmitting(sess) && now >= clear_at)
    {
        sess->defer_count = 0;
        return false;
    }
    sess->defer_count++;
    uint64_t next = now + ARQ_CHANNEL_DEFER_MS;
    if (!sess->tx_active && !peer_is_transmitting(sess) && clear_at > now)
        next = clear_at;           /* the only thing left is the window */
    HLOGD(LOG_COMP, "DISCONNECT deferred (%s) %u/%u",
          sess->tx_active ? "still keyed" :
          peer_is_transmitting(sess) ? "peer transmitting" : "reply window",
          (unsigned)sess->defer_count, cap);
    sess->deadline_ms = next;
    return true;
}

static void fsm_disconnecting(arq_session_t *sess, const arq_event_t *ev)
{
    const arq_mode_timing_t *tm;
    uint64_t now = time_now_ms();

    /* Our keydown is over: the DISCONNECT's deferral budget starts now
     * (ARQ_CHANNEL_DEFER_KEYED_MAX). */
    if (ev->id == ARQ_EV_TX_COMPLETE)
        sess->defer_count = 0;

    /* The callee ending a carousel session: the carousel keeps its slots, and
     * its next one carries our DISCONNECT (car_io_end). */
    if (callee_ending(sess))
    {
        switch (ev->id)
        {
        case ARQ_EV_RX_CAROUSEL:
            sess->car_last_rx_ms = now;      /* the caller is there: callee_quiet_end_at */
            car_note_fade(sess->car, ev->mode, ev->from_control, ev->rx_fade_db);
            car_on_frame(sess->car, now, ev->payload, ev->payload_len, ev->mode, ev->from_control, ev->rx_snr,
                     ev->rx_age_ms);
            return;
        case ARQ_EV_RX_PATTERN:
            sess->car_last_rx_ms = now;
            /* My DISCONNECT went in a slot instead of an answer, so the
             * caller's ACK now is its answer to it: the caller acks only
             * rounds, and I send none while ending. */
            if (arq_td_sent(sess) && !ev->pattern_break)
            {
                disconnect_answered(sess);
                return;
            }
            car_on_pattern(sess->car, now, ev->pattern_break ? CAR_PATTERN_BREAK
                                                                              : CAR_PATTERN_ACK);
            return;
        case ARQ_EV_TX_COMPLETE:
            /* ABORT's one DISCONNECT is off the air (abort_teardown). */
            if (arq_td_sent(sess) && sess->tx_retries_left == 0)
            {
                HLOGI(LOG_COMP, "Disconnect finalized (%s: my one DISCONNECT is out)",
                      arq_td_lost(sess) ? lost_why(sess) : "ABORT");
                notify_session_ended(sess);
                if (g_timing) arq_timing_record_disconnect(g_timing, arq_td_lost(sess) ? "timeout" : "abort");
                end_unanswered(sess);
                return;
            }
            car_on_tx_done(sess->car, now);
            return;
        case ARQ_EV_TIMER_CAROUSEL:
            /* The caller gone quiet (callee_quiet_end_at), not while I key:
             * my DISCONNECT out, it is over; not out yet, no slot is coming
             * for it, so it goes once, out of turn on a clear channel, as
             * the watchdog's does (car_end_lost). */
            {
                uint64_t quiet_at = callee_quiet_end_at(sess);
                if (quiet_at && now >= quiet_at && !sess->tx_active)
                {
                    if (arq_td_sent(sess))
                    {
                        HLOGI(LOG_COMP, "Disconnect finalized (timeout: nothing from the caller in %llu s, gone)",
                              (unsigned long long)((now - sess->car_last_rx_ms) / 1000));
                        notify_session_ended(sess);
                        if (g_timing) arq_timing_record_disconnect(g_timing, "timeout");
                        end_unanswered(sess);
                        return;
                    }
                    HLOGI(LOG_COMP, "nothing from the caller in %llu s: one DISCONNECT, out of turn, no retries",
                          (unsigned long long)((now - sess->car_last_rx_ms) / 1000));
                    sess->tx_retries_left = 0;
                    sess->teardown = ARQ_TD_LOST;
                    sess->teardown_deadline_ms = now;
                    sess->defer_count = 0;
                }
            }
            /* ABORT's DISCONNECT, no slot of the caller's in time: it goes
             * now, before the host's scan takes the radio (abort_key_by). */
            if (abort_must_key(sess, now))
            {
                /* Never over a keydown, ours or the caller's: a half-duplex
                 * caller can't hear it, and with no retries it would be lost.
                 * Held, the slots go on: the caller's keydown is followed by
                 * my slot, which carries it (car_io_end). */
                bool outlasted = reservation_outlasted(sess, now);
                if (!sess->tx_active && (!peer_is_transmitting(sess) || outlasted) &&
                    channel_provably_clear(sess, now))
                {
                    if (outlasted)
                        HLOGI(LOG_COMP, "DISCONNECT held %u ms, longer than any keydown, by a caught preamble "
                              "or NAV header alone: not the caller",
                              (sess->defer_count - 1u) * ARQ_CHANNEL_DEFER_MS);
                    HLOGI(LOG_COMP, "%s: DISCONNECT keyed out of turn on a clear channel",
                          arq_td_lost(sess) ? (strcmp(lost_why(sess), "link lost") ? "Caller silent" : "Link lost") : "ABORT");
                    /* Its copies were timed to be off the air a margin
                     * before the host's scan (abort_key_by); held past that
                     * for a clear channel (a deferral step or more), the
                     * second no longer fits.  Against the key-by time kept
                     * apart: each hold moves teardown_deadline_ms one step
                     * on, so measured from it the hold was never a step
                     * past, and two copies went out (on air: 14.5 s past
                     * the key-by, 6.8 s on the air).  A lost link's (no
                     * ABORT) keeps its two: nothing was timed to a scan. */
                    int copies = unretried_disconnect_copies(sess);
                    if (copies > 1 && sess->abort_key_by_ms &&
                        now >= sess->abort_key_by_ms + ARQ_CHANNEL_DEFER_MS)
                        copies = 1;
                    send_disconnect_frames(sess, copies);
                    abort_fallback(sess, now);
                    return;
                }
                /* My own keydown on the air is not the channel kept busy:
                 * the holds count from its end.  A round of 29 s keyed just
                 * before the ABORT used them all up, and the caller was
                 * never told (sim, the callee's ABORT 1.2 s into a six-frame
                 * DATAC1 round).  The give-up is a budget of defers, counted
                 * from that end -- defer_count only steps while it is off
                 * the air -- of two keydowns of the peer's, not one: the
                 * bound can clear while a *sensed* keydown of the caller's
                 * straddles it, and the hold then waits that keydown out
                 * (sim, #662 review: cases 14-18 keyed 35 of 40 with one
                 * keydown, 40 of 40 with two).  At 2500 Hz that is 132
                 * steps.  It fits the uint8_t: car_peer_keydown_max_ms is
                 * the carousel's own keydown cap plus its lead and tail, so
                 * twice it plus the guard and the margin stays far under
                 * 255 steps of ARQ_CHANNEL_DEFER_MS. */
                if (!sess->tx_active &&
                    sess->defer_count++ >= (2 * (uint64_t)car_peer_keydown_max_ms(sess->car) +
                                          ARQ_CHANNEL_GUARD_MS + ARQ_ABORT_MARGIN_MS) /
                                             ARQ_CHANNEL_DEFER_MS + 1)
                {
                    HLOGI(LOG_COMP, "Disconnect finalized (%s: the channel never came clear, the caller not told)",
                          arq_td_lost(sess) ? lost_why(sess) : "ABORT");
                    notify_session_ended(sess);
                    if (g_timing) arq_timing_record_disconnect(g_timing, arq_td_lost(sess) ? "timeout" : "abort");
                    end_unanswered(sess);
                    return;
                }
                sess->teardown_deadline_ms = now + ARQ_CHANNEL_DEFER_MS;
            }
            else if (now >= sess->teardown_deadline_ms)
            {
                HLOGI(LOG_COMP, "Disconnect finalized (timeout: the caller never answered)");
                notify_session_ended(sess);
                if (g_timing) arq_timing_record_disconnect(g_timing, "timeout");
                end_unanswered(sess);
                return;
            }
            car_on_time(sess->car, now);
            return;
        default:
            break;
        }
    }

    switch (ev->id)
    {
    case ARQ_EV_TX_COMPLETE:
        /* The caller's DISCONNECT is out: keep the callee's reply slot clear
         * of the next one.  Before it is (ARQ_TD_SENT), this is a keydown
         * the teardown found on the air, an ABORT's cut round: the callee
         * may answer that on the floor, and the DISCONNECT keeps clear of
         * it (integration TestMercuryARQAbortCutsTheFloorRound). */
        if (sess->car_session && car_is_master(sess->car)) {
            if (arq_td_sent(sess))
                car_log_disconnect(sess->car, now, ARQ_CHANNEL_GUARD_MS);
            else
                car_log_ctl(sess->car, now, ARQ_CHANNEL_GUARD_MS);
        }
        /* The DISCONNECT that refused an ACCEPT (fsm_calling): no session, so
         * no seed, and the callee does not answer it. */
        if (!sess->car_session && sess->crc_seed == 0 && arq_td_sent(sess))
        {
            notify_session_ended(sess);
            enter_idle_after_call(sess);
        }
        break;

    case ARQ_EV_APP_CONNECT:
        /* A new call while the previous one is still tearing down.
         *
         * This used to fall through to default and be DROPPED -- no call, no
         * reply -- while the control port had already answered the command
         * with OK.  A client that redials promptly (uucp does; so did the
         * loopsim driver) waited for a CONNECTED that could never come.
         *
         * Placing the call over the teardown is not an option: the DISCONNECT
         * exchange is still on the air.  So remember it and place it the
         * moment the teardown completes, which gives the client the ordinary
         * outcome of a CONNECT -- CONNECTED, or DISCONNECTED if the call itself
         * fails.  The old session's own teardown notice is suppressed then
         * (see fire_deferred_connect below): arriving after the new CONNECT,
         * it would read as "your call failed". */
        snprintf(sess->pending_connect_call, CALLSIGN_MAX_SIZE, "%s", ev->remote_call);
        HLOGI(LOG_COMP, "CONNECT to %s deferred until the teardown completes",
              sess->pending_connect_call);
        break;

    case ARQ_EV_APP_DISCONNECT:
        /* The host changed its mind about a deferred call: drop it.  A
         * DISCONNECT lets the teardown in progress carry on; an ABORT cuts
         * it short (abort_teardown). */
        if (call_queued(sess))
        {
            HLOGI(LOG_COMP, "Deferred CONNECT to %s cancelled", sess->pending_connect_call);
            sess->pending_connect_call[0] = '\0';
        }
        if (ev->abort)
        {
            tell_twice(sess, ev->tell_twice);
            if (abort_teardown(sess, now))
                return;
        }
        break;

    case ARQ_EV_APP_STOP_LISTEN:
        /* Stop retransmitting DISCONNECT frames: the host wants the radio
         * free, and the peer will time out without them.  That also rules
         * out a deferred call, so drop it and say so -- otherwise the client
         * would wait for a CONNECTED that is not coming.
         *
         * The session ends here as on every other way out of DISCONNECTING:
         * through notify_session_ended, which logs "Disconnected" and clears
         * the connection's addresses and queue.  Called only for a queued
         * call, it left an end with no "Disconnected" in the log at all (on
         * air, KG9NI -> KE8CGS, 1.9.22: the DISCONNECT keyed, LISTEN OFF 2 s
         * later, and the log just stops). */
        HLOGI(LOG_COMP, "LISTEN OFF during the DISCONNECT exchange: releasing the radio, "
              "the peer's ack not awaited");
        if (g_timing) arq_timing_record_disconnect(g_timing, "listen_off");
        sess->pending_connect_call[0] = '\0';
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        return;

    case ARQ_EV_TIMER_ACK:
        /* Initial DISCONNECT send after channel guard. */
        if (car_disconnect_must_wait(sess, ev, now) || disconnect_must_wait(sess))
            break;
        tm = arq_protocol_mode_timing(session_ctl_mode(sess));
        sess->deadline_ms    = retry_deadline_from_s(sess, tm ? tm->retry_interval_s : 7.0f);
        if (sess->tx_retries_left == 0)
        {
            /* Never retried: its copies (unretried_disconnect_copies), and
             * the wait for the answer from the end of the last. */
            int copies = unretried_disconnect_copies(sess);
            send_disconnect_frames(sess, copies);
            if (tm)
                sess->deadline_ms += (uint64_t)(copies - 1) * (uint64_t)(tm->frame_duration_s * 1000.0f);
        }
        else if (sess->teardown == ARQ_TD_NONE && sess->car_session &&
                 session_ctl_mode(sess) == ARQ_CONTROL_MODE && car_short_disconnect(sess->car, now))
            /* Keep the long mode's answer window. TIMER_RETRY still
             * sends on the regular carrier if this first try is lost. */
            send_disconnect_on(sess, ARQ_CONTROL_MODE_FAST, 1, sess->car_session);
        else
            send_disconnect_frame(sess);
        sess->deadline_event = ARQ_EV_TIMER_RETRY;
        HLOGD(LOG_COMP, "Disconnect tx (initial, after guard)");
        break;

    case ARQ_EV_RX_DISCONNECT:
        /* Both ends hung up.  If ours has gone out the peer has it, and its
         * DISCONNECT is our answer.  If not -- held back while the peer's was
         * on the air -- the peer has nothing from us: finalizing silently left
         * it retrying for 21 s, deaf to the CALL that came next (on air, car24,
         * gateway <- IC-7100: the redial failed).  Answer it as CONNECTED
         * does, one reply guard later. */
        if (!arq_td_sent(sess))
        {
            HLOGI(LOG_COMP, "Disconnect crossed the peer's before ours went out: replying");
            if (g_timing) arq_timing_record_disconnect(g_timing, "peer_ack");
            sess_enter_td(sess, ARQ_CONN_DISCONNECTED, ARQ_TD_REPLYING,
                          time_now_ms() + ARQ_CHANNEL_GUARD_MS, ARQ_EV_TIMER_ACK);
            break;
        }
        disconnect_answered(sess);
        break;

    case ARQ_EV_RX_PATTERN:
        /* The answer to my DISCONNECT (send_disconnect_reply). */
        if (arq_td_sent(sess) && !ev->pattern_break)
            disconnect_answered(sess);
        break;

    case ARQ_EV_RX_CALL:
        /* The peer we are tearing down with is calling again: it has left the
         * old session, so there is nothing left to wait for.  Retrying on, the
         * CALL was ignored, and our next DISCONNECT keyed over its retry.  A
         * callee whose DISCONNECT is out waits only for its answer, and a
         * station calls with another MYCALL per application: on air the
         * gateway's UUCP called as PU2UIT, its NNCP as PU2UIT-3, and a callee
         * whose answer was lost ignored the NNCP CALLs for the 180 s of its
         * end wait.  So that one takes a CALL for it from anyone
         * (specs/teardown, Mut_samecall).  Not with a call of our own queued:
         * that one goes out first. */
        if (!call_queued(sess) && sess->listen_enabled &&
            (strncmp(ev->remote_call, sess->remote_call, CALLSIGN_MAX_SIZE) == 0 ||
             (callee_ending(sess) && arq_td_sent(sess))))
        {
            HLOGI(LOG_COMP, "Disconnect finalized (%s is calling)", ev->remote_call);
            notify_session_ended(sess);
            if (g_timing) arq_timing_record_disconnect(g_timing, "peer_recall");
            enter_idle_after_call(sess);
            arq_fsm_dispatch(sess, ev);   /* the CALL, now in LISTENING */
            return;
        }
        break;

    case ARQ_EV_TIMER_RETRY:
        if (sess->tx_retries_left > 0)
        {
            if (car_disconnect_must_wait(sess, ev, now) || disconnect_must_wait(sess))
                break;
            sess->tx_retries_left--;
            send_disconnect_frame(sess);
            tm = arq_protocol_mode_timing(session_ctl_mode(sess));
            sess->deadline_ms = retry_deadline_from_s(sess, tm ? tm->retry_interval_s : 7.0f);
            HLOGD(LOG_COMP, "Disconnect tx retry=%d", sess->tx_retries_left);
        }
        else
        {
            HLOGI(LOG_COMP, "Disconnect finalized (timeout)");
            notify_session_ended(sess);
            if (g_timing) arq_timing_record_disconnect(g_timing, "timeout");
            end_unanswered(sess);
        }
        break;

    default:
        break;
    }
}

/* CONNECTED with the carousel.  True when the event was handled here; the
 * rest (LISTEN OFF, a redial, the peer's DISCONNECT) take the common paths
 * below, and the data-flow sub-FSM is never entered. */
static bool fsm_connected_carousel(arq_session_t *sess, const arq_event_t *ev)
{
    uint64_t now = time_now_ms();
    bool peer_end = false;            /* the callee's application has hung up (M_END) */
    switch (ev->id)
    {
    case ARQ_EV_RX_CAROUSEL:
        sess->car_last_rx_ms = now;
        if (g_timing) g_timing->frames_rx++;
        car_note_fade(sess->car, ev->mode, ev->from_control, ev->rx_fade_db);
        peer_end = car_on_frame(sess->car, now, ev->payload, ev->payload_len, ev->mode, ev->from_control,
                                ev->rx_snr, ev->rx_age_ms);
        if (car_fail_closed(sess, now)) return true;
        break;
    case ARQ_EV_TX_COMPLETE:
        car_on_tx_done(sess->car, now);
        break;
    case ARQ_EV_RX_PATTERN:
        sess->car_last_rx_ms = now;
        car_on_pattern(sess->car, now, ev->pattern_break ? CAR_PATTERN_BREAK
                                                                          : CAR_PATTERN_ACK);
        break;
    case ARQ_EV_APP_DATA_READY:
        car_on_app_data(sess->car, now);
        break;
    case ARQ_EV_TIMER_CAROUSEL:
        if (now >= car_lost_at(sess))
        {
            HLOGW(LOG_COMP, "carousel: nothing from the peer in %d s%s — link lost",
                  (int)((now - sess->car_last_rx_ms) / 1000), car_is_idle(sess->car) ? "" : " with data in flight");
            car_end_lost(sess, now);
            return true;
        }
        if (car_peer_ending(sess->car) && now - sess->car_last_rx_ms >= car_peer_end_wait_ms(sess))
        {
            /* The callee's application has hung up (M_END), so nothing of
             * ours is owed any more: what it still holds is its last word,
             * lost now as it was at the watchdog, only later.  One DISCONNECT
             * tells it, in case it still hears us; no retries to a peer this
             * quiet. */
            HLOGW(LOG_COMP, "carousel: the peer hung up and has been silent %llu s -- "
                  "ending the session, its last data not received",
                  (unsigned long long)((now - sess->car_last_rx_ms) / 1000));
            car_begin_disconnect(sess, now, false);
            sess->tx_retries_left = 0;
            return true;
        }
        if (car_caller_hung_up(sess->car) && car_peer_quiet(sess, now))
        {
            /* The caller's ack said M_END and its DISCONNECT was lost: no
             * slot of the caller's is coming, and its application has left.
             * On air (K7EK -> KG9NI, 7 Dec 2026 09:04Z) the callee held its
             * host, and a scanner, until the 240 s watchdog.  A quiet
             * caller's teardown: one DISCONNECT, out of turn
             * (car_begin_disconnect). */
            HLOGI(LOG_COMP, "carousel: the caller hung up and its DISCONNECT has not come");
            car_begin_disconnect(sess, now, false);
            return true;
        }
        car_on_time(sess->car, now);
        break;
    case ARQ_EV_APP_DISCONNECT:
    {
        /* A DISCONNECT while one is already held to drain: the operator is
         * still watching the rig key for a session they have hung up.  End it
         * now, as ABORT does.  Re-arming the drain here pushed the end out by
         * another full budget each time (on air, N3JXB at the MFSK floor:
         * three DISCONNECTs over 69 s, the last 148 s deadline still ahead). */
        bool repeat = sess->teardown == ARQ_TD_DRAINING;
        if (!repeat)
            sess->disc_req_ms = now;
        if (call_queued(sess))
        {
            HLOGI(LOG_COMP, "Deferred CONNECT to %s cancelled", sess->pending_connect_call);
            sess->pending_connect_call[0] = '\0';
        }
        /* Deliver what is queued or in flight first (bounded by the drain
         * timeout in fsm_connected).  ABORT (#218) delivers nothing: what the
         * carousel holds is dropped, and DISCONNECTING still keeps our
         * DISCONNECT off a keydown on the air (disconnect_must_wait). */
        if (ev->abort)
            HLOGI(LOG_COMP, "ABORT: dropping what the carousel has not delivered");
        else if (repeat)
            HLOGI(LOG_COMP, "DISCONNECT again while draining: ending now, %zu bytes undelivered",
                  car_tx_inflight(sess->car) + (size_t)session_tx_backlog(sess));
        else if (car_peer_quiet(sess, now) && !car_drained(sess))
            HLOGI(LOG_COMP, "DISCONNECT: the peer is silent, not waiting to deliver");
        /* A callee that owes the caller an ack (its application hung up on
         * the caller's last bytes, as B2F's FQ) answers first, its answer
         * saying it has hung up (M_END): the caller then has the ack and the
         * hang-up, and ends the session itself.  Its DISCONNECT keyed at once
         * took that answer's slot, and the caller never heard that its last
         * bytes arrived (KG9NI-K7EK, 2026-11-04: "3 bytes of ours
         * undelivered" at every end, each FQ delivered).
         *
         * The caller likewise (#585): its application hanging up on the
         * callee's last bytes, its DONE goes first, then the DISCONNECT
         * below once nothing is owed.  The DISCONNECT keyed at once took the
         * DONE's place, and the callee logged its last bytes unconfirmed
         * with all of them delivered (a P2P host and a TNC probe,
         * 2026-11-16). */
        else if (!car_drained(sess) || sess->tx_active || car_owes_ack(sess->car))
        {
            /* The configured drain is the least it gets; the carousel's
             * budget for its rung stretches it where an exchange is slow. */
            uint64_t budget = (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000ULL;
            uint64_t car_budget = car_drain_budget_ms(sess->car);
            if (car_budget > budget) budget = car_budget;
            sess->teardown = ARQ_TD_DRAINING;
            sess->teardown_deadline_ms = now + budget;
            if (car_drained(sess) && !sess->tx_active)
                HLOGI(LOG_COMP, "DISCONNECT deferred until the peer's last data is acknowledged (up to %llu s)",
                      (unsigned long long)(budget / 1000));
            else
                HLOGI(LOG_COMP, "DISCONNECT deferred until delivered (up to %llu s)",
                      (unsigned long long)(budget / 1000));
            car_wish_end(sess->car);      /* the callee's polls say so: M_END; the caller's last ack too */
            break;
        }
        if (!ev->abort && !repeat)
            HLOGI(LOG_COMP, "DISCONNECT: nothing left to deliver, ending now");
        car_begin_disconnect(sess, now, false);
        if (ev->abort)
        {
            tell_twice(sess, ev->tell_twice);
            abort_teardown(sess, now);
        }
        return true;
    }
    case ARQ_EV_RX_ACCEPT:
        return true;                  /* not part of the carousel's session */
    default:
        return false;
    }
    /* A deferred DISCONNECT goes once everything has been delivered, and
     * the last ack is off the air: keyed in this same dispatch, before the
     * radio's TX_STARTED, the teardown took the ack's TX_COMPLETE for the
     * DISCONNECT's, and held the DISCONNECT 16 s for a reply slot the ack
     * never opened (#585). */
    if (sess->teardown == ARQ_TD_DRAINING && car_drained(sess) && !sess->tx_active &&
        !car_owes_ack(sess->car) && !car_keyed(sess->car))
        car_begin_disconnect(sess, now, false);
    /* The callee's application has hung up (M_END), and all of its data
     * is here: the caller ends the session now, its DISCONNECT
     * answered by a pattern.  Left to the callee, the DISCONNECT waited for a
     * poll to give it a slot, and one to acknowledge its last data: below the
     * inline poll, two keydowns more (sim, conn_bench cliff:-5, the callee
     * hanging up: 16 s).  The M_END comes only with everything of the
     * callee's here (peer_ended); what the caller still has for it, its
     * application gone, is dropped.  Held for it, the session ran on to the
     * drain budget with every byte unread (on air: 8, 10 and 11 Dec 2026,
     * the callee's hang-up mid-transfer; peer_direction_unread). */
    else if (peer_end && !sess->tx_active)
    {
        HLOGI(LOG_COMP, "The peer's application has hung up: ending the session");
        car_begin_disconnect(sess, now, false);
    }
    return true;
}

static void fsm_connected(arq_session_t *sess, const arq_event_t *ev)
{
    /* A deferred APP_DISCONNECT whose drain deadline has passed: tear down
     * now, whatever is still undelivered, so the rig is never keyed on after
     * the host has disconnected (K7EK "Mercury kept hanging on"). */
    if (sess->teardown == ARQ_TD_DRAINING && time_now_ms() >= sess->teardown_deadline_ms)
    {
        /* the budget it had, not the configured least: the carousel's for
         * its rung may be longer (148 s at the floor) */
        uint64_t budget = sess->disc_req_ms && sess->teardown_deadline_ms > sess->disc_req_ms
                              ? sess->teardown_deadline_ms - sess->disc_req_ms
                              : (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000ULL;
        HLOGW(LOG_COMP,
              "Deferred DISCONNECT drain timeout (%llu s) — forcing teardown",
              (unsigned long long)((budget + 500) / 1000));
        car_begin_disconnect(sess, time_now_ms(), false);
        return;
    }
    /* ...nor while the peer is silent: past ARQ_CAR_PEER_QUIET_MS nothing
     * held is going to be delivered, and the rest of the budget only keeps
     * the rig keying for a session the host has hung up (on air, N3JXB ->
     * VE4KLM, 1.9.22: nothing heard after the ACCEPT, the drain up to 148 s
     * at the floor).  car_begin_disconnect sends the one DISCONNECT a quiet
     * peer gets.  Not on a frame of the peer's: it is not silent. */
    if (sess->teardown == ARQ_TD_DRAINING && car_peer_quiet(sess, time_now_ms()) &&
        ev->id != ARQ_EV_RX_CAROUSEL && ev->id != ARQ_EV_RX_PATTERN)
    {
        HLOGI(LOG_COMP, "Deferred DISCONNECT: nothing from the peer in %llu s, not draining on",
              (unsigned long long)((time_now_ms() - sess->car_last_rx_ms) / 1000));
        car_begin_disconnect(sess, time_now_ms(), false);
        return;
    }

    if (fsm_connected_carousel(sess, ev))
        return;

    switch (ev->id)
    {
    case ARQ_EV_RX_CALL:
        /* Our peer calling: it has left this session (it stops calling before
         * its first frame, the one that connects a callee), most likely on its
         * lost-peer watchdog, which fires first at the end that heard the
         * other last.  Its application's redial went unanswered until ours
         * fired too (sim, nvis: 104 s).  End ours and answer it.  Only the
         * peer's callsign: another station's CALL must not end a session
         * (specs/connect, Mut_ignorecall). */
        if (strcasecmp(ev->remote_call, sess->remote_call) != 0)
            break;
        HLOGI(LOG_COMP, "Session ended (%s is calling again)", ev->remote_call);
        if (g_timing) arq_timing_record_disconnect(g_timing, "peer_recall");
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        arq_fsm_dispatch(sess, ev);   /* the CALL, now in LISTENING */
        return;

    case ARQ_EV_APP_STOP_LISTEN:
        /* LISTEN OFF on a live link means "release the radio", so unlike
         * APP_DISCONNECT below we do NOT drain the TX backlog: the host is
         * telling us another port needs the channel, and queued bytes must not
         * buy more airtime.  No air-side DISCONNECT frame either — that is one
         * more keydown on a channel we were just told to give up, and the peer
         * times out on its own (same reasoning as a dirty ABORT).  A frame
         * already in the air finishes; truncating a keydown mid-frame only
         * leaves the peer decoding garbage, since the transmitter is keyed
         * either way.
         *
         * Said in the log, with what it costs: the session ends without a
         * word to the peer, and whatever of ours is undelivered is dropped.
         * A host whose scanner steps after its own DISCONNECT lands here
         * mid-drain (on air, KG9NI -> N3JXB, 1.9.22: 18 bytes dropped, the
         * peer left to time out, nothing in the log but "Disconnected"). */
        {
            size_t left = (sess->car_active ? car_tx_inflight(sess->car) : 0) +
                          (size_t)session_tx_backlog(sess);
            const char *when = sess->teardown == ARQ_TD_DRAINING
                             ? "while draining after the host's DISCONNECT"
                             : "on a live link";
            if (left)
                HLOGW(LOG_COMP, "LISTEN OFF %s: releasing the radio, %zu bytes of ours "
                      "dropped, no DISCONNECT sent", when, left);
            else
                HLOGI(LOG_COMP, "LISTEN OFF %s: releasing the radio, no DISCONNECT sent", when);
        }
        if (g_timing) arq_timing_record_disconnect(g_timing, "listen_off");
        sess->pending_connect_call[0] = '\0';   /* releasing the radio rules out a queued call */
        notify_session_ended(sess);
        enter_idle_after_call(sess);
        return;

    case ARQ_EV_APP_CONNECT:
        /* A redial that arrives right after DISCONNECT usually lands HERE, not
         * in DISCONNECTING: the disconnect is deferred while the last frame
         * waits for its ACK, so the station is still CONNECTED.  Found on the
         * loopback -- a fix that only handled DISCONNECTING passed every unit
         * test and still dropped a real redial.  Record the call; it is placed
         * once the session has fully ended (see arq_fsm_dispatch).
         *
         * Without a disconnect already under way this is a CONNECT on a live
         * session, which is a host error; it stays ignored. */
        if (sess->teardown == ARQ_TD_DRAINING)
        {
            snprintf(sess->pending_connect_call, CALLSIGN_MAX_SIZE, "%s", ev->remote_call);
            HLOGI(LOG_COMP, "CONNECT to %s deferred until the teardown completes",
                  sess->pending_connect_call);
            /* The host redialled without waiting for DISCONNECTED (which
             * comes when the session ends, arq.c): to it the old session is
             * over and this call is the only one.  Draining on meant the old session kept keying while
             * the new call waited unseen, for up to the whole drain budget
             * (on air, N3JXB at the MFSK floor: "it continued to send in
             * MFSK and did not understand that there was a new connection
             * being attempted").  So the redial ends the drain: the old
             * session's DISCONNECT goes now and the call follows it.  arq.c
             * has flushed the old session's TX queue already. */
            HLOGI(LOG_COMP, "Ending the old session's drain for the new call (%zu bytes undelivered)",
                  car_tx_inflight(sess->car) + (size_t)session_tx_backlog(sess));
            car_begin_disconnect(sess, time_now_ms(), false);
        }
        else
        {
            HLOGW(LOG_COMP, "CONNECT to %s ignored: a session is already up", ev->remote_call);
        }
        return;

    case ARQ_EV_RX_DISCONNECT:
        /* Reply one reply guard later, like every other answer.  A frame
         * decodes before its tail has played out -- on air (bench run 14) the
         * DISCONNECT decoded 186 ms before the peer's TX_COMPLETE -- and a
         * reply keyed at once (40 ms) clipped it. */
        if (g_timing) arq_timing_record_disconnect(g_timing, "rx_disconnect");
        if (sess->car_active && ev->payload_len == CAR_RECEIPT_BYTES &&
            g_cbs.allow_disc_receipt && g_cbs.allow_disc_receipt() &&
            car_accept_receipt(sess->car, ev->payload))
            HLOGD(LOG_COMP, "Peer's DISCONNECT confirmed our last block");
        if (sess->disc_req_ms)
            HLOGI(LOG_COMP, "Peer's DISCONNECT received %llu ms after the host's",
                  (unsigned long long)(time_now_ms() - sess->disc_req_ms));
        /* What of ours the peer never got is dropped, not drained: its
         * DISCONNECT means its application hung up (from then on its end
         * delivers nothing: host_released) or its carousel stopped trusting
         * the session (car_fail_closed).  Said here, so a log of the end that
         * did not hang up tells which one lost data (#392). */
        {
            size_t left = (sess->car_active ? car_tx_inflight(sess->car) : 0) +
                          (size_t)session_tx_backlog(sess);
            if (left)
                HLOGW(LOG_COMP, "Peer ended the session: %zu bytes of ours unconfirmed: "
                      "the peer hung up before acknowledging them", left);
        }
        /* It supersedes a DISCONNECT of ours held to drain.  The host hears
         * DISCONNECTED once the reply is out (ARQ_TD_NOTIFYING), so
         * data_rx_buffer_arq has drained to the TCP socket first. */
        sess_enter_td(sess, ARQ_CONN_DISCONNECTED, ARQ_TD_REPLYING,
                      time_now_ms() + ARQ_CHANNEL_GUARD_MS, ARQ_EV_TIMER_ACK);
        return;

    default:
        break;
    }
}

/* ======================================================================
 * Level 2 data-flow sub-FSM
 * ====================================================================== */


/* ======================================================================
 * Top-level dispatch
 * ====================================================================== */

static bool is_session_bound_rx_event(arq_event_id_t id)
{
    switch (id)
    {
    case ARQ_EV_RX_DISCONNECT:
        return true;
    default:
        return false;
    }
}

void arq_fsm_dispatch(arq_session_t *sess, const arq_event_t *ev)
{
    if (!sess || !ev)
        return;

    /* Unlike a CALL, a round carries no callsigns. A decoder may have
     * finished it under an earlier ACCEPT, before a new caller took over.
     * Drop it before changing last_rx_ms or notifying the host. */
    if (ev->id == ARQ_EV_RX_CAROUSEL &&
        (!ev->rx_frame_seed || ev->rx_frame_seed != sess->crc_seed))
        return;

    /* The application ended the session (DISCONNECT, ABORT, or its TCP client
     * went away): whatever the air side still does, nothing more is delivered
     * to it.  See deliver_rx_checked(). */
    if (ev->id == ARQ_EV_APP_DISCONNECT) {
        /* A control socket close can repeat a normal DISCONNECT. Keep
         * its original receipt: neither erase it nor acknowledge bytes
         * that arrived while draining after the host had left. */
        if (ev->abort)
            memset(sess->disc_receipt, 0, sizeof(sess->disc_receipt));
        else if (!sess->host_released && sess->conn_state == ARQ_CONN_CONNECTED &&
                 sess->car_active &&
                 g_cbs.deliver_rx_data && g_cbs.allow_disc_receipt && g_cbs.allow_disc_receipt())
            car_write_receipt(sess->car, sess->disc_receipt);
        sess->host_released = true;
    }

    HLOGD(LOG_COMP, "state=%s ev=%s",
          arq_conn_state_name(sess->conn_state),
          arq_event_name(ev->id));

    /* A CALL listener can finish decoding just before the fallback is
     * replaced or released. Never deliver its queued round to a new seed. */
    if (ev->id == ARQ_EV_RX_CAROUSEL && ev->rx_listener_seed &&
        (ev->rx_listener_seed != sess->crc_seed || ev->mode != sess->floor_mode))
        return;

    /* Once a session is established, every session-bound frame must carry
     * exactly its ID.  In particular, zero is not a wildcard: transmitters
     * never create a zero session ID, and accepting one would let a malformed
     * or stale frame affect the active link.  Validate before updating
     * last_rx_ms so foreign traffic cannot keep the session alive. */
    if ((sess->conn_state == ARQ_CONN_CONNECTED ||
         sess->conn_state == ARQ_CONN_DISCONNECTING) &&
        is_session_bound_rx_event(ev->id) &&
        ev->session_id != sess->session_id)
    {
        HLOGD(LOG_COMP, "Session ID mismatch: got %d expected %d — dropped",
              (int)ev->session_id, (int)sess->session_id);
        return;
    }

    /* A connect exchange between other stations: remembered whatever our
     * state, so a CALL placed next to the station in it waits too
     * (call_held_for_rival).  Not a frame of ours: no RX time, no state. */
    if (ev->id == ARQ_EV_RX_RIVAL)
    {
        bool calling = sess->conn_state == ARQ_CONN_CALLING;
        uint64_t now = time_now_ms();
        uint64_t was = calling ? rival_hold_until(sess, NULL) : 0;
        arq_protocol_rival_heard(ev->rival_accept, ev->car_called_crc, ev->rival_caller_crc,
                                 ev->remote_call, now);
        if (calling && rival_hold_until(sess, NULL) != was)
            log_rival_hold(sess, was > now);
        return;
    }

    /* Track last RX time from any received frame */
    switch (ev->id)
    {
    case ARQ_EV_RX_CALL:
    case ARQ_EV_RX_ACCEPT:
    case ARQ_EV_RX_DISCONNECT:
    case ARQ_EV_RX_CAROUSEL:
        sess->last_rx_ms = time_now_ms();
        break;
    default:
        break;
    }

    /* Whether we are keyed, and when we last stopped: the DISCONNECT has to
     * wait for both (see disconnect_must_wait). */
    if (ev->id == ARQ_EV_TX_STARTED || ev->id == ARQ_EV_TX_COMPLETE)
    {
        /* A completion alone is sufficient if TX_STARTED was missed. */
        if (late_reply_queued(sess))
            sess->deadline_ms = UINT64_MAX;
        if (sess->teardown == ARQ_TD_QUEUED)
            sess->teardown = ARQ_TD_SENT;
        else if (sess->teardown == ARQ_TD_LOST_QUEUED)
            sess->teardown = ARQ_TD_LOST_SENT;
    }
    if (ev->id == ARQ_EV_TX_STARTED)
        sess->tx_active = true;
    else if (ev->id == ARQ_EV_TX_COMPLETE)
    {
        sess->tx_active = false;
        sess->last_tx_end_ms = time_now_ms();
    }

    /* Track the app's listen intent before the per-state dispatch so LISTEN
     * ON/OFF is honoured in any state.  enter_idle_after_call() uses it to
     * restore the correct post-call idle status (LISTENING vs DISCONNECTED). */
    if (ev->id == ARQ_EV_APP_LISTEN)
        sess->listen_enabled = true;
    else if (ev->id == ARQ_EV_APP_STOP_LISTEN)
        sess->listen_enabled = false;

    switch (sess->conn_state)
    {
    case ARQ_CONN_DISCONNECTED:  fsm_disconnected(sess, ev);  break;
    case ARQ_CONN_LISTENING:     fsm_listening(sess, ev);     break;
    case ARQ_CONN_CALLING:       fsm_calling(sess, ev);       break;
    case ARQ_CONN_ACCEPTING:     fsm_accepting(sess, ev);     break;
    case ARQ_CONN_CONNECTED:     fsm_connected(sess, ev);     break;
    case ARQ_CONN_DISCONNECTING: fsm_disconnecting(sess, ev); break;
    default:                                                   break;
    }

    /* Place a CONNECT that was deferred behind a teardown, once the station is
     * idle -- whichever way the session ended.  Not while a peer-initiated
     * disconnect's notice is still pending: that waits for the DISCONNECT ack
     * frame to finish transmitting, and a CALL must not be queued over it. */
    if (call_queued(sess) && !answering_peer_end(sess) &&
        (sess->conn_state == ARQ_CONN_DISCONNECTED ||
         sess->conn_state == ARQ_CONN_LISTENING))
        fire_deferred_connect(sess);

    /* CONNECTED with the carousel has no deadline of its own: the runtime
     * fires the carousel's (and the lost-peer and drain watchdogs') through
     * the one deadline it knows. */
    if (callee_ending(sess))
    {
        uint64_t d = car_next_deadline(sess->car);
        if (sess->teardown_deadline_ms < d) d = sess->teardown_deadline_ms;
        /* not while I key: past already, it would fire on every pass until
         * TX_COMPLETE, which re-arms it (#745 review) */
        uint64_t quiet_at = callee_quiet_end_at(sess);
        if (quiet_at && quiet_at < d && !sess->tx_active) d = quiet_at;
        sess->deadline_ms    = d;
        sess->deadline_event = ARQ_EV_TIMER_CAROUSEL;
    }
    if (sess->car_active && sess->conn_state == ARQ_CONN_CONNECTED)
    {
        set_tx_inflight(sess, sess->car);
        uint64_t d = car_next_deadline(sess->car);
        if (car_lost_at(sess) < d)
            d = car_lost_at(sess);
        if (car_peer_ending(sess->car) && sess->car_last_rx_ms + car_peer_end_wait_ms(sess) < d)
            d = sess->car_last_rx_ms + car_peer_end_wait_ms(sess);
        if (car_caller_hung_up(sess->car) && sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS < d)
            d = sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS;
        if (sess->teardown == ARQ_TD_DRAINING && sess->teardown_deadline_ms < d)
            d = sess->teardown_deadline_ms;
        if (sess->teardown == ARQ_TD_DRAINING && sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS < d)
            d = sess->car_last_rx_ms + ARQ_CAR_PEER_QUIET_MS;
        sess->deadline_ms    = d;
        sess->deadline_event = ARQ_EV_TIMER_CAROUSEL;
    }
}

static bool listening_for_calls(arq_conn_state_t s)
{
    return s == ARQ_CONN_LISTENING || s == ARQ_CONN_ACCEPTING;
}

arq_listen_end_t arq_fsm_dispatch_ends_listening(arq_session_t *sess, const arq_event_t *ev)
{
    if (!sess)
        return ARQ_LISTEN_GOES_ON;
    bool was = listening_for_calls(sess->conn_state);
    arq_fsm_dispatch(sess, ev);
    if (!was || listening_for_calls(sess->conn_state))
        return ARQ_LISTEN_GOES_ON;
    return sess->conn_state == ARQ_CONN_DISCONNECTED ? ARQ_LISTEN_ENDS_RELEASED
                                                     : ARQ_LISTEN_ENDS_IN_SESSION;
}
