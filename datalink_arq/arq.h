/* HERMES Modem
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 */

#ifndef ARQ_H_
#define ARQ_H_

#define CALLSIGN_MAX_SIZE 16
#define CALLSIGN_MAX_SECONDARY 4

#define ARQ_BANDWIDTH_NARROW_HZ 500
#define ARQ_BANDWIDTH_FULL_HZ   2300
#define ARQ_BANDWIDTH_TACTICAL_HZ 2750

#define RX 0
#define TX 1

#define HEADER_SIZE 1

#define PACKET_ARQ_CONTROL       0x00
#define PACKET_ARQ_DATA          0x01
#define PACKET_ARQ_CALL          0x02
#define PACKET_BROADCAST_CONTROL 0x03
#define PACKET_BROADCAST_PAYLOAD 0x04

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arq_events.h"

/** @brief Runtime ARQ connection and mode state shared across modules. */
typedef struct
{
    int TRX; // RX (0) or TX (1)
    char my_call_sign[CALLSIGN_MAX_SIZE];
    char secondary_calls[CALLSIGN_MAX_SECONDARY][CALLSIGN_MAX_SIZE];
    int  secondary_call_count;
    char src_addr[CALLSIGN_MAX_SIZE], dst_addr[CALLSIGN_MAX_SIZE];
    bool encryption;
    int call_burst_size;
    bool listen;
    int bw;         // configured local bandwidth in Hz
    int session_bw; // negotiated session bandwidth in Hz (0 = not negotiated)
    int retry_slots; // 0 = use compiled default
    size_t frame_size;
    int mode;
} arq_info;

/** @brief Action types emitted by ARQ for modem worker execution. */
typedef enum
{
    ARQ_ACTION_NONE = 0,
    ARQ_ACTION_TX_CONTROL = 1,
    ARQ_ACTION_TX_PAYLOAD = 2,
    ARQ_ACTION_MODE_SWITCH = 3,
    ARQ_ACTION_TX_KEYDOWN = 4,
    ARQ_ACTION_TX_PATTERN = 5  /* emit a Welch-Costas MFSK pattern: no coded
                                * frame, pattern_kind says which; ~0.64 s   */
} arq_action_type_t;

/** @brief Pattern kind (ARQ_ACTION_TX_PATTERN). */
typedef enum
{
    ARQ_PATTERN_ACK   = 0,  /* "got it"                          */
    ARQ_PATTERN_BREAK = 1   /* "got it: the block is delivered"; reaches
                             * the FSM as RX_PATTERN with pattern_break */
} arq_pattern_kind_t;

/* A keydown of separate bursts -- each its own preamble, frame and postamble,
 * in its own mode -- with a silence before each but the first (the carousel
 * data plane's rounds).  Heap-allocated by the enqueuer; whoever dequeues the
 * action frees it. */
/* A NAV header (mfsk.h) and the silence after it, ahead of a keydown's first
 * frame: what the carousel adds to a headed keydown's lead. */
#define ARQ_NAV_GAP_MS        60
#define ARQ_NAV_LEAD_MS       (640 + ARQ_NAV_GAP_MS)
#define ARQ_KEYDOWN_FRAMES    17
#define ARQ_KEYDOWN_FRAME_MAX 1280
typedef struct
{
    int      n;
    uint16_t crc_seed;           /* XORed into every frame's CRC16 (0: plain) */
    bool     nav;                /* open with a NAV header (ARQ_NAV_LEAD_MS) */
    struct
    {
        int      mode;
        uint32_t gap_ms;
        size_t   len;
        uint8_t  bytes[ARQ_KEYDOWN_FRAME_MAX];
    } f[ARQ_KEYDOWN_FRAMES];
} arq_keydown_t;

/** @brief Single modem action item popped by modem TX worker. */
typedef struct
{
    arq_action_type_t type;
    int mode;
    size_t frame_size;   /* bytes per frame                                  */
    int frame_count;     /* frames in this PTT burst (>= 1); the modem reads
                          * frame_count * frame_size bytes and modulates them
                          * behind a single preamble                          */
    arq_keydown_t *keydown; /* ARQ_ACTION_TX_KEYDOWN only                     */
    int pattern_kind;       /* arq_pattern_kind_t, ARQ_ACTION_TX_PATTERN only */
    unsigned cut_gen;       /* cancellation count at enqueue, set by the queue */
} arq_action_t;

/** @brief Snapshot of current ARQ runtime state for telemetry/decision making. */
typedef struct
{
    bool initialized;
    bool connected;
    /* A pattern can arrive now: the RX pattern detector correlates only while
     * this is set -- running it all the time costs the decoders CPU. */
    bool expect_pattern_ack;
    /* A carousel session is up: the pattern detector runs throughout, for the
     * peer's NAV headers (expect_pattern_ack still gates ACK/BREAK). */
    bool in_carousel;
    /* Listening or accepting: a CALL can arrive on MFSK, and only the
     * modem's MFSK call listener would decode it. */
    bool listening_for_calls;
    /* How many spells of listening for calls have ended: the MFSK call
     * listeners drop what they hold when it moves.  listening_for_calls alone
     * misses a LISTEN OFF whose LISTEN ON follows 1 ms later (BPQ32's scan
     * hop): the modem reads it once per 20 ms. */
    uint32_t listen_spells_ended;
    /* How many of them ended with the radio back to the host, no session
     * after (LISTEN OFF, or a host DISCONNECT while answering): the control
     * and payload decoders drop what they hold too.  A DATAC16 CALL straddling
     * a scan hop otherwise decodes on the next channel and is answered there
     * (K7EK, 2026-11-07: decoded 1.4 and 1.9 s after the hop). */
    uint32_t listen_releases;
    /* The MFSK floor of my own bandwidth (arq_floor_mode), which callers at
     * it escalate to: the one the MFSK call listener decodes. */
    int listen_floor_mode;
    int accept_floor_mode;  /* also hear a pending session on this floor, or -1 */
    int trx;
    int tx_backlog_bytes;
    int speed_level;
    int payload_mode;    /* my TX mode (ISS direction)                     */
    int peer_tx_mode;    /* RX decoder mode = peer's TX mode (IRS direction) */
    int control_mode;
    int preferred_rx_mode;
    int preferred_tx_mode;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    /* In a carousel session (in_carousel), for the UI: the mode of my last
     * data round, of the last data frame I took, and of the rung the peer
     * last reported hearing me on (carousel.h car_ui_*).  -1: none. */
    int car_tx_mode;
    int car_rx_mode;
    int car_peer_mode;
    /* ...and how the peer last said it hears me, in dB (car_ui_peer_snr),
     * and how long ago: car_peer_snr_valid false while it has said nothing. */
    bool  car_peer_snr_valid;
    float car_peer_snr_db;
    uint64_t car_peer_snr_age_ms;
} arq_runtime_snapshot_t;

extern arq_info arq_conn;

/* Thread-safe accessors for arq_conn (see g_conn_lock in arq.c).
 * None may be called while the caller already holds the connection lock. */
void arq_set_trx(int trx);
int  arq_get_trx(void);
/* Configured (non-session) bandwidth in Hz, read under g_conn_lock. */
int  arq_get_bw(void);
/* Copy the current callsign strings out under g_conn_lock.  Each of my_call,
 * src_addr, dst_addr may be NULL to skip; each receives up to bufsz bytes,
 * always NUL-terminated. */
void arq_conn_get_calls(char *my_call, char *src_addr, char *dst_addr, size_t bufsz);

/* Set the primary callsign (the station's own), thread-safe.  Mirrors the
 * MYCALL command: clears any secondary callsigns.  Used to install the
 * configured default callsign at engine startup before any client connects. */
void arq_set_callsign(const char *callsign);

/* Wake the ARQ event loop so it re-reads time_now_ms().  Called by the
 * -x sock virtual-clock transport after advancing signal time; harmless
 * (a spurious wakeup) from any other context. */
void arq_notify_virtual_time(void);

/**
 * @brief Initialize ARQ subsystem.
 * @param frame_size Active modem frame size in bytes.
 * @param mode Initial modem mode.
 * @return 0 on success, non-zero on failure.
 */
int arq_init(size_t frame_size, int mode);

/**
 * @brief Shut down ARQ workers and release ARQ resources.
 */
void arq_shutdown();

/**
 * @brief Execute 1 Hz ARQ maintenance tick.
 */
void arq_tick_1hz(void);

/**
 * @brief Post an FSM event to ARQ.
 * @param event Event identifier from fsm.h.
 */
void arq_post_event(int event);
/* The RX pattern detector heard a pattern (is_break: the BREAK kind). */
void arq_post_pattern_ack(bool is_break);

/**
 * @brief Check whether ARQ link is connected.
 * @return true when connected; otherwise false.
 */
bool arq_is_link_connected(void);

/**
 * @brief A call is being set up, is up, or is ending: neither idle nor only
 *        listening (the states in which arq_discard_stale_tx drops bytes).
 */
bool arq_call_in_progress(void);

/**
 * @brief For the TCP reactor, which must not wait on the session lock:
 *        whether the link is connected, if the lock is free (true), else
 *        false and *connected untouched.
 */
bool arq_link_connected_now(bool *connected);

/** @brief BUFFER: the application's queue plus the carousel's unconfirmed
 *         bytes, without the session lock (the TCP reactor's figure). */
int arq_buffer_bytes_nowait(void);
/** @brief In a session the host has not ended, the peer's data is still on
 *         its way to us; without the session lock (the TCP reactor). */
bool arq_rx_open_nowait(void);
/** A session is up or starting, either way (CALLING, ACCEPTING, CONNECTED,
 *  DISCONNECTING): what stops a broadcast carousel. */
bool arq_session_active(void);
/** The link to the peer exists: CONNECTED or DISCONNECTING.  What mutes the
 *  busy detector (modem.c): the energy then is the peer, not occupancy. */
bool arq_link_has_peer(void);
/** For an exit's goodbye (mercury_engine_say_goodbye): 0 no link to the peer;
 *  1 a link, our DISCONNECT not keyed yet; 2 our DISCONNECT keyed (queued, on
 *  the air, or out, the peer's answer awaited). */
int arq_goodbye_progress(void);
/** Whether another station is keyed, by the FSM's listen-before-talk test:
 *  what a station message waits on before it keys (modem_beacon_send). */
bool arq_channel_heard(void);

/**
 * @brief Drop received bytes an ended session left in the RX buffer.
 *
 * Does nothing while a session is up.  Check and clear are one step under the
 * session lock, so they cannot straddle a session starting.
 */
void arq_discard_stale_rx(void);

/**
 * @brief Drop bytes a data client queued while no call was up (#572).
 *
 * The TX counterpart of arq_discard_stale_rx, for when the data client goes:
 * bytes it wrote while idle or listening would otherwise be the first payload
 * of the next session, with whatever station that is.  Waits for payload
 * still on the bus to land first.  Does nothing while calling, accepting or
 * with a session up.  Returns the number of bytes dropped.
 */
size_t arq_discard_stale_tx(void);

/**
 * @brief Get the configured ARQ bandwidth token to report to VARA clients.
 * @return 500, 2300, or 2750 when configured; otherwise 2300.
 */
int arq_reported_bandwidth_hz(void);
/* The FSM took a CALL (from_call: the session gets min(ours, its)) or an
 * ACCEPT (the session gets its) advertising bw_hz. */
void arq_set_session_bw(int bw_hz, bool from_call);
/* The call the FSM was answering is over without a session (the ACCEPT
 * fallback ended, or there was none): back to our own bandwidth. */
void arq_clear_session_bw(void);

/**
 * @brief Queue outbound payload bytes for ARQ transmission.
 * @param data Pointer to payload bytes.
 * @param len Number of bytes to queue.
 * @return Number of bytes queued, or negative on error.
 */
int arq_queue_data(const uint8_t *data, size_t len);

/**
 * @brief Get pending outbound payload backlog.
 * @return Backlog size in bytes.
 */
int arq_get_tx_backlog_bytes(void);

/**
 * @brief Set the absolute cap on how long an app DISCONNECT may stay deferred
 *        while draining the last TX bytes.
 * @param seconds Window in seconds.  Values <= 0 reset to the compiled
 *                default (ARQ_DISCONNECT_DRAIN_TIMEOUT_S_DEFAULT).
 */
void arq_set_disconnect_drain_timeout_s(int seconds);

/* Idle ("listen") payload mode: what the payload decoder sits on while no ARQ
 * session is up, and therefore which broadcast frames this station can hear.
 * arq_set_listen_mode() returns 0 on success, -1 if a session is up (the ARQ
 * carousel owns the mode then).  Does not affect any later session: every
 * session-start path resets the mode state to DATAC15.  Read it back through
 * modem_get_listen_mode(), which owns the operator-facing value. */
int arq_set_listen_mode(int mode);

/**
 * @brief Inform ARQ of modem mode/frame size actually active in modem.
 * @param mode Active FreeDV mode.
 * @param frame_size Active frame size in bytes.
 */
void arq_set_active_modem_mode(int mode, size_t frame_size);

/**
 * @brief Handle an incoming CALL/ACCEPT frame (protocol version 3).
 * @param data Frame bytes.
 * @param frame_size Frame length in bytes.
 * @param rx_snr SNR the frame was decoded at (dB); sets the start rung.
 * @param mode The carrier it came on (DATAC16 or MFSK); the answer goes on it.
 * @param age_ms How long ago the frame ended when it decoded (the modem's
 *        backlog): a CALL decoded too late is not answered (arq_fsm.c).
 * @return true if frame was handled by ARQ connect path.
 */
bool arq_handle_incoming_connect_frame(uint8_t *data, size_t frame_size, float rx_snr, int mode,
                                       uint32_t age_ms);
/* A decoded carousel frame, including its two-byte seeded CRC trailer.
 * Only for frames the decoder already validated as seeded.
 * from_control: the control decoder produced it; otherwise mode is the
 * payload decoder's. */
void arq_handle_carousel_frame(const uint8_t *data, size_t frame_size, int mode,
                               bool from_control, float rx_snr, uint32_t age_ms, float fade_db,
                               uint16_t listener_seed);

/**
 * @brief Handle incoming compact CQ frame and emit host-side CQFRAME notification.
 * @param data Incoming frame bytes.
 * @param frame_size Frame length in bytes.
 * @return true if frame was handled by CQ path.
 */
bool arq_handle_incoming_cq_frame(uint8_t *data, size_t frame_size);

/**
 * @brief Emit VARA-style async status for an outgoing CQFRAME transmission.
 *
 * VARA clients such as varim treat CQFRAME as a pending operation and expect
 * PENDING/CANCELPENDING around the actual send lifecycle.
 */
void arq_notify_cq_tx_started(void);
void arq_notify_cq_tx_complete(void);

/* Station ID (#754, datalink_arq/STATION-ID-PLAN.md): one before a call of
 * ours and one after a session, only from a station with no session.
 *
 * arq_station_id_configure: [arq] station_id (a station_id_mode_t).
 * arq_station_id_host: the host's CWID ON (true) or OFF.
 * arq_station_id_query: what a bare CWID answers, CWID ON or OFF: whether
 *   the ID will be sent, the setting, the host's CWID and a MYCALL that fits
 *   the frame (1-13 characters) together.
 * arq_notify_station_id_sent: from the modem's TX thread, as the ID's
 *   keydown ends (sent false: it never keyed).
 * arq_station_id_heard: another station's ID decoded (IDHEARD). */
void arq_station_id_configure(int mode);
void arq_station_id_host(bool cwid_on);
bool arq_station_id_query(void);
void arq_notify_station_id_sent(bool sent);
void arq_station_id_heard(const char *call, float snr);

/**
 * @brief Handle incoming regular ARQ control/data frame.
 * @param data Frame bytes.
 * @param frame_size Frame length in bytes.
 * @param rx_snr Local receive SNR at decode time (dB); 0.0 = unknown.
 */
void arq_handle_incoming_frame(uint8_t *data, size_t frame_size, float rx_snr);

/**
 * @brief Feed decoder/link metrics into ARQ adaptation.
 * @param sync Decoder sync flag.
 * @param snr Estimated SNR.
 * @param rx_status Decoder RX status flags.
 * @param frame_decoded True when a frame decoded this cycle.
 */
void arq_update_link_metrics(int sync, float snr, int rx_status, bool frame_decoded);

/**
 * @brief A decoder for @p mode has just caught a frame's preamble: the
 * channel is busy for that frame's airtime even if the decoder then loses
 * sync.  arq_note_rx_frame_done() ends it when a frame decodes.
 */
void arq_note_rx_preamble(int mode);
void arq_note_rx_frame_done(void);
/**
 * @brief A CALL decoder (the control plane's, or an MFSK call listener) is
 * locked onto a frame: called on every pass of the modem's RX loop while it
 * is, and not when it is not (the lock is gone once a call has not come for
 * ARQ_ARRIVAL_STALE_MS).  While LISTENING the host is told PENDING for as long
 * as it lasts, so a scanning host that caught the start of a CALL stays for
 * the rest of it (arrival_hold, #527).
 */
void arq_note_call_in_flight(void);
/**
 * @brief A NAV header that began @p age_ms ago says the peer's keydown ends
 * within @p hold_ms of its start: the channel is busy until then, whether or
 * not any of the keydown's frames can be decoded.
 */
void arq_note_rx_nav(uint32_t age_ms, uint32_t hold_ms);

/**
 * @brief Try to dequeue next modem action without blocking.
 * @param action Output action item.
 * @return true if an action was dequeued.
 */
bool arq_try_dequeue_action(arq_action_t *action);

/**
 * @brief Wait for next modem action.
 * @param action Output action item.
 * @param timeout_ms Wait timeout in milliseconds.
 * @return true if an action was dequeued.
 */
bool arq_wait_dequeue_action(arq_action_t *action, int timeout_ms);

/**
 * @brief Copy ARQ runtime snapshot.
 * @param snapshot Output snapshot pointer.
 * @return true when snapshot contains initialized state.
 */
bool arq_get_runtime_snapshot(arq_runtime_snapshot_t *snapshot);

/**
 * @brief Submit parsed control command from TCP bridge to ARQ.
 * @param cmd Command message.
 * @return 0 on success, negative on queue/error.
 */
int arq_submit_tcp_cmd(const arq_cmd_msg_t *cmd);

/**
 * @brief Wait until the ARQ command thread has handled every command put on
 *        the bus before this call.
 *
 * For a control-port reply that must not run ahead of its command's effect:
 * MYCALL's OK and REGISTERED, after which a host may ask for anything that
 * reads the callsign (#818).
 * @param timeout_ms Longest wait, in milliseconds.
 * @return true when they were all handled; false on timeout or before init.
 */
bool arq_wait_tcp_cmds_handled(int timeout_ms);

/**
 * @brief Submit payload bytes from TCP bridge to ARQ.
 * @param data Payload bytes.
 * @param len Payload length in bytes.
 * @return 0 on success, negative on queue/error.
 */
int arq_submit_tcp_payload(const uint8_t *data, size_t len);

/* For the TCP reactor: initialize *ticket to UINT64_MAX on recv, then
 * reuse it on retry. A retry belongs to the original session. On
 * success the ticket is reset; on error, retry or abandon it. */
int arq_submit_tcp_piece(const uint8_t *data, size_t len, uint64_t *ticket);
void arq_abandon_tcp_piece(uint64_t *ticket);

/**
 * @brief Clear legacy ARQ connection state and buffers.
 */
void clear_connection_data();

/**
 * @brief Reset external arq_info structure.
 * @param arq_conn Pointer to structure to reset.
 */
void reset_arq_info(arq_info *arq_conn);

/**
 * @brief Set runtime retry slot counts.
 *
 * Updates the CALL and ACCEPT retry counters used by the ARQ FSM.
 * DISCONNECT retries are left at the compiled default.
 * Pass 0 to restore all counters to compiled defaults.
 *
 * @param slots  Number of retry slots, or 0 to restore defaults.
 */
void arq_set_retry_slots(int slots);

void arq_set_retry_stagger_ms(int ms);

/* Station capability: transmit MFSK only (FSK-only radios).  When on, this
 * station's CALL/ACCEPT/control/payload all transmit on the MFSK floor rung
 * and its peers keep its transmit direction there. */
void arq_set_tx_mfsk_only(bool on);

/* The longest carousel round this station asks for or sends, in seconds (0:
 * the protocol's 30 s).  For clients that abort on a long PTT: vARIM gives up
 * after about 20 s keyed (#445). */
void arq_set_max_keydown_s(int s);

/**
 * @brief Trigger outgoing call attempt using current ARQ addresses.
 */
void call_remote();

/**
 * @brief Trigger callee-side accept flow in compatibility path.
 */
void callee_accept_connection();

/* ---- Payload compression (#506) ----
 * Configured before arq_init (the engine, next to the crypto backend's
 * configuration): on (the default) means the host's COMPRESSION command
 * decides whether this station's CALLs offer it, and that it takes a peer's
 * offer.  Off, a station sends both bits 0 and ignores them. */
void arq_compression_configure(bool on);
bool arq_compression_enabled(void);
/* The host's COMPRESSION command, from the next CONNECT on: offer it on our
 * CALLs (TEXT, FILES, ON, and before any command) or not (OFF). */
void arq_compression_set_host(bool on);
bool arq_compression_host(void);

#endif
