/* HERMES Modem — ARQ Protocol: wire format, mode timing, codec API
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ARQ_PROTOCOL_H_
#define ARQ_PROTOCOL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* ======================================================================
 * Plain session frame header (8 bytes): the DISCONNECT's.  A session's other
 * frames are the carousel's (carousel.h), CALL/ACCEPT have their own layout
 * (below).
 *
 *  Byte 0: framer byte — set/read by write_frame_header()/parse_frame_header()
 *            bits [7:5] = packet_type (PACKET_TYPE_ARQ_CONTROL)
 *            bits [4:0] = extension field (0)
 *  Byte 1: subtype      — arq_subtype_t
 *  Byte 2: flags        — 0
 *  Byte 3: session_id   — the session's id, chosen by the caller
 *  Byte 4: tx_seq       — 0
 *  Byte 5: rx_ack_seq   — 0
 *  Byte 6: snr_raw      — local RX SNR; 0=unknown, else round(dB) + 128
 *  Byte 7: ack_delay    — 0
 * ====================================================================== */

#define ARQ_HDR_SUBTYPE_IDX   1
#define ARQ_HDR_FLAGS_IDX     2
#define ARQ_HDR_SESSION_IDX   3
#define ARQ_HDR_SEQ_IDX       4
#define ARQ_HDR_ACK_IDX       5
#define ARQ_HDR_SNR_IDX       6
#define ARQ_HDR_DELAY_IDX     7
#define ARQ_FRAME_HDR_SIZE    8   /* bytes 0-7 inclusive */

/* CONNECT frames (CALL/ACCEPT) compact layout — 14 bytes, DATAC16 only.
 * Uses PACKET_TYPE_ARQ_CALL2 in the framer byte.
 *
 *  Byte 0: framer byte (PACKET_TYPE_ARQ_CALL2 | BW token, minor revision,
 *          TX-MFSK-only bit, set by write_frame_header)
 *  Byte 1: connect_meta  = (session_id & 0x7F) | (is_accept ? 0x80 : 0x00)
 *  Bytes 2-3:  CRC16-CCITT of DST callsign (little-endian) — for local validation
 *  Bytes 4-13: arithmetic_encode(SRC callsign only) — 10 bytes, fits callsigns up to ~14 chars
 */
#define ARQ_CONNECT_SESSION_IDX       1
#define ARQ_CONNECT_PAYLOAD_IDX       2
#define ARQ_CONNECT_SESSION_MASK      0x7F
#define ARQ_CONNECT_ACCEPT_FLAG       0x80
#define ARQ_CONTROL_FRAME_SIZE        14
#define ARQ_CONNECT_META_SIZE         2   /* framer byte + connect_meta byte */
#define ARQ_CONNECT_MAX_ENCODED       (ARQ_CONTROL_FRAME_SIZE - ARQ_CONNECT_META_SIZE)
#define ARQ_CONNECT_DST_CRC_SIZE      2   /* CRC16-CCITT of DST at bytes [2..3], little-endian */
#define ARQ_CONNECT_SRC_MAX_ENCODED   (ARQ_CONNECT_MAX_ENCODED - ARQ_CONNECT_DST_CRC_SIZE) /* 10 */

/* Compact CQ frame layout — 14 bytes, DATAC16 only.
 * Uses PACKET_TYPE_ARQ_CQ in the framer byte.
 *
 *  Byte 0: framer byte (PACKET_TYPE_ARQ_CQ | BW token)
 *  Bytes 1-13: arithmetic_encode(SRC callsign only)
 */
#define ARQ_CQ_PAYLOAD_IDX            1
#define ARQ_CQ_SRC_MAX_ENCODED        (ARQ_CONTROL_FRAME_SIZE - ARQ_CQ_PAYLOAD_IDX) /* 13 */

/* BW token values carried in the framer byte extension field for ARQ_CALL/ARQ_CQ. */
#define ARQ_BW_TOKEN_NONE             0
#define ARQ_BW_TOKEN_500              1
#define ARQ_BW_TOKEN_2300             2
#define ARQ_BW_TOKEN_2750             3

/* ======================================================================
 * Frame subtypes.  1.9.x sent others (DATA, ACK, KEEPALIVE, MODE and TURN
 * requests); this version reads only the DISCONNECT.
 * ====================================================================== */

typedef enum
{
    ARQ_SUBTYPE_DISCONNECT    =  4,
} arq_subtype_t;

/* ======================================================================
 * Parsed frame header (in-memory representation, not wire layout)
 * ====================================================================== */

typedef struct
{
    uint8_t  packet_type;   /* PACKET_TYPE_ARQ_CONTROL            (from framer byte) */
    uint8_t  frame_ext;     /* low 5 bits of framer byte                          */
    uint8_t  subtype;       /* arq_subtype_t                                         */
    uint8_t  flags;
    uint8_t  session_id;
    uint8_t  tx_seq;
    uint8_t  rx_ack_seq;
    uint8_t  snr_raw;       /* 0=unknown; decode via arq_protocol_decode_snr         */
    uint8_t  ack_delay_raw;
} arq_frame_hdr_t;

/* ======================================================================
 * Per-mode timing table (arq_protocol.c)
 * ====================================================================== */

/* Upper bound on frames per modem TX action. */
#define ARQ_BURST_MAX 5

typedef struct
{
    int   freedv_mode;          /* FREEDV_MODE_* constant                        */
    float frame_duration_s;     /* TX budget including scheduling margin         */
    float retry_interval_s;     /* wait before repeating a CALL/ACCEPT/DISCONNECT */
    int   payload_bytes;        /* frame payload                                 */
    int   burst_ms;             /* preamble + one frame + postamble, no margin   */
} arq_mode_timing_t;

/* The one FreeDV mode used for the ARQ control frames (CALL/ACCEPT/
 * DISCONNECT/CQ, and the carousel's control frames).  Swapping the control mode is a
 * one-line change here; everything else references this define.  The mode
 * must carry exactly ARQ_CONTROL_FRAME_SIZE payload bytes and must be the
 * only mode with that frame size in arq_mode_table, but for the short
 * control frame below, which carries the same frame. */
#define ARQ_CONTROL_MODE  FREEDV_MODE_DATAC16
/* The short control frame (modem_psk.h, MERCURY_MODE_PSKC): the same 14
 * bytes in 1.42 s, from a sender whose peer hears it at ARQ_SNR_MIN_CTL_FAST_DB
 * or more (carousel.c, ctl_mode).  The control plane's decoder hears both. */
#define ARQ_CONTROL_MODE_FAST 111
#define ARQ_MODE_IS_CONTROL(m) ((m) == ARQ_CONTROL_MODE || (m) == ARQ_CONTROL_MODE_FAST)

/* Timing constants shared across modules.  The two guards are measured, not
 * tuned, and are no longer configuration: they bundle the radio's TX->RX
 * switch with the audio backend's buffering, which nobody can tune blind. */
#define ARQ_CHANNEL_GUARD_MS              700   /* IRS response guard after frame decode.
                                                * OFDM decode fires ~200ms before sender
                                                * PTT-OFF, so effective gap at sender is
                                                * (guard - 200ms) ~= 500ms.  Radio needs
                                                * ~340ms for TX->RX switch -> 160ms margin
                                                * for preamble detection.  At 500ms the
                                                * effective gap was ~300ms, causing ~50%
                                                * ACK loss on DATAC1 (< 340ms switch).  */

#define ARQ_ISS_POST_ACK_GUARD_MS         900   /* ISS guard before resuming DATA TX
                                                * after receiving an ACK from the IRS.
                                                * Larger than ARQ_CHANNEL_GUARD_MS:
                                                * ack_rx fires ~168ms before IRS PTT-OFF,
                                                * so the effective gap at IRS is only
                                                * (guard + 100ms head) - 168ms.
                                                * At 500ms: gap=432ms, too tight for
                                                * DATAC1 re-sync after IRS ACK TX.
                                                * At 900ms: gap=832ms -- 492ms of clear
                                                * air before the DATAC1 preamble. */
#define ARQ_ACCEPT_RX_WINDOW_MS      9000  /* ACCEPTING RX window after ACCEPT TX:
                                            * ISS_guard(900)+DATAC15(4400)+margin(3700)
                                            * Old value 7000 left only ~300ms margin
                                            * and raced with TIMER_RETRY, causing
                                            * 3-4 wasted ACCEPT retries (~28s).    */
/* Grace period after entering CALLING/ACCEPTING (i.e. after PENDING is sent)
 * during which LISTEN OFF is deferred.  Scanning hosts (BPQ32) need a moment to
 * process PENDING and cancel their own dwell timers; without this grace, a
 * LISTEN OFF that crosses PENDING on the wire cancels the handshake — the host
 * moves to the next channel and the reply goes out on the wrong frequency.
 * 2 s is conservative: ~0.5 s of TCP+host processing with headroom. */
#define ARQ_LISTEN_OFF_GRACE_MS       2000
#define ARQ_CALL_RETRY_SLOTS_DEFAULT       4    /* CALL retries before giving up       */
/* CALLs on the fast control mode before the caller escalates to the MFSK
 * floor; after that it alternates MFSK and the control mode (#235: under
 * fading an MFSK CALL is no surer than a DATAC16 one at -9..-11 dB, and all-
 * MFSK lost connects DATAC16 made; MFSK is what connects at -13 dB).  A good
 * link connects exactly as quickly as before. */
#define ARQ_CALL_FAST_SLOTS_DEFAULT        2
/* ...and at most this many, whatever RETRIES says: each fast CALL puts the
 * first MFSK CALL ~12 s later, and a path only the floor carries connects
 * that much later (specs/connect: 112 s at 2, ~134 s at 4, 205 s at 10, where
 * BPQ32 gave up after ~87 s, #442). */
#define ARQ_CALL_FAST_SLOTS_MAX            4
/* Runtime value: RETRIES N above the default raises it to N/2, capped at
 * ARQ_CALL_FAST_SLOTS_MAX, so a long retry count buys more fast CALLs (what a
 * scanning BBS hears while it dwells on the channel; at any bandwidth), not
 * only more slow MFSK steps (#442). */
extern _Atomic int arq_call_fast_slots;
#define ARQ_CALL_FAST_SLOTS                atomic_load(&arq_call_fast_slots)
/* Derive the fast CALL count from a RETRIES value (<= 0: the default). */
void arq_protocol_set_call_fast_slots(int retries);
/* After an ACCEPT on MFSK the callee listens this long for the caller's first
 * round: the caller decodes the ACCEPT ~4 s after it ends, keys one ISS guard
 * later, and a floor round is a 13.5 s frame the callee decodes ~4 s after. */
#define ARQ_ACCEPT_RX_WINDOW_FLOOR_MS 26000
#define ARQ_ACCEPT_RETRY_SLOTS_DEFAULT     4    /* ACCEPT retries before returning     */
#define ARQ_DISCONNECT_RETRY_SLOTS_DEFAULT 2    /* DISCONNECT frame retries            */

/* Runtime-configurable retry counts (set via RETRIES TCP command). */
extern _Atomic int arq_call_retry_slots;
extern _Atomic int arq_accept_retry_slots;
extern _Atomic int arq_disconnect_retry_slots;

/* Station capability: transmit MFSK only (FSK-only radios — QDX, AFSK III).
 * When set, this station's CALL/ACCEPT/control/payload all transmit on the
 * MFSK floor rung, and its peers keep its transmit direction there.  Set via
 * arq:mfsk_tx_only (arq_set_tx_mfsk_only). */
extern _Atomic int arq_tx_mfsk_only;
#define ARQ_TX_MFSK_ONLY atomic_load(&arq_tx_mfsk_only)

/* Runtime-configurable CALL/ACCEPT retry interval in seconds (set via CALLINT
 * TCP command).  0.0 = use compiled default (7.0s).  Minimum enforced: 4.0s.
 * Only affects CALL/ACCEPT retry scheduling during connection setup; the
 * DISCONNECT uses the immutable table values. */
#define ARQ_CALLINT_MIN_S      4.0f
#define ARQ_CALLINT_DEFAULT_S  0.0f   /* 0 = use table default */
extern _Atomic float arq_callint_override_s;

/* Deterministic retry stagger (ms).  The two peers of a session compare the
 * same pair of exchanged callsigns, so exactly one of them defers by this
 * fixed offset on every retry — no random draw, no tail.  0 disables the
 * stagger (an explicit off-switch); tunable via arq:retry_stagger_ms. */
#define ARQ_RETRY_STAGGER_MS_DEFAULT 2000
#define ARQ_RETRY_STAGGER_MS_MAX     5000
extern _Atomic int arq_retry_stagger_ms;

/* How long a session hears nothing before its control moves to the MFSK floor
 * (the carousel's SILENT_MS), in seconds.  The receiver's own wait for the
 * floor (S_FALLBACK_MS) is 60 % of it.  Default 150 (so 90), range 110..600.
 * Shorter reacts faster to QRM but moved multipath links to a floor they did
 * not need in the sim (#442); see carousel.c.  Longer also holds both
 * ends' lost-peer watchdogs longer (car_recover_by_ms, #623): past ~230 the
 * silence would otherwise come after the 240 s watchdog.
 *
 * The minimum keeps each timer at least one exchange long, which is what
 * specs/rungs/FloorSilence.tla counts them in (specs/rungs/README.md): the
 * longest gap between two keydowns of M's that S decodes, on a working link,
 * is ~61 s (BW500 at the floor: S's 27.6 s round, M's 27.6 s MFSK control,
 * the guards and MFSK's 4.5 s decode), so S_FALLBACK_MS >= 61 s and
 * SILENT_MS >= 102 s; 110 leaves a margin.  Shorter, S fell back between the
 * exchanges of a link that was answering. */
#define ARQ_SILENCE_FALLBACK_S_DEFAULT 150
#define ARQ_SILENCE_FALLBACK_S_MIN     110
#define ARQ_SILENCE_FALLBACK_S_MAX     600
extern _Atomic int arq_silence_fallback_s;
void arq_protocol_set_silence_fallback_s(int seconds);

/* The longest a station calls, in seconds, whatever RETRIES asks for: no
 * new CALL is keyed past it.  A host's RETRIES 20 (BPQ32) is ~8 min of CALLs,
 * and on air (K7EK, Nov 3-5) 18 calls ran all of it unanswered, while of
 * the 21 that connected 20 did so within 300 s (the slowest 254 s; one at
 * 321 s).  0 = no cap: RETRIES decides, as before, and a call held for a
 * busy callee still resumes ARQ_CALL_RIVAL_MAX_MS into it at most. */
#define ARQ_CALL_MAX_S_DEFAULT 300
#define ARQ_CALL_MAX_S_MAX     3600
extern _Atomic int arq_call_max_s;
void arq_protocol_set_call_max_s(int seconds);

/* Whether a caller wider than 500 Hz also calls on the 500 Hz MFSK, the
 * deep floor (arq_call_carrier).  Off, its CALLs after the fast ones are
 * the floor and the control mode in turn, as in 1.9.24.  A scanning callee
 * never catches a 27 s CALL: no stay on a channel is that long, and its
 * lock does not hold the scanner (modem.c, rx_inflight_call). */
#define ARQ_CALL_MFSK500_DEFAULT 1
extern _Atomic int arq_call_mfsk500;
void arq_protocol_set_call_mfsk500(bool on);

/* The FSK ladder (carousel.c, car_set_ladder; arq:fsk_ladder): on BW2300 and
 * BW2750 a 16-tone MFSK rung, MERCURY_MODE_MFSK_W4, between MFSK2K and PSK3.
 * Off (the default), a CALL does not offer it and an offer is not answered:
 * nothing on the air changes.  Both ends need it on. */
#define ARQ_FSK_LADDER_DEFAULT 0
extern _Atomic int arq_fsk_ladder;
void arq_protocol_set_fsk_ladder(bool on);

/* The short connect frames (MERCURY_MODE_MFSK_SC, _N32_SC).  Off (the
 * default) neither sent nor listened for.  On, a listening station decodes
 * them, and a caller sends one CALL on the control mode, then its MFSK CALLs
 * on them first, with the normal ones after for a callee that does not hear
 * them (arq_call_carrier).  Read when the modem starts. */
#define ARQ_SHORT_CONNECT_DEFAULT 0
extern _Atomic int arq_short_connect;
void arq_protocol_set_short_connect(bool on);

/* A session connected on the 1 kHz short frame runs on the 500 Hz MFSK floor
 * when the callee read the CALL at this or below (session_floor_mode).  Through
 * the real modem under Watterson poor (40 bursts a point) the 1 kHz floor's
 * frame decoded 34 at -8 dB SNR3k, 6 at -10 and none at -11, the 500 Hz
 * floor's 38, 37 and 36.  The short frame reads about 1.1 dB low. */
#define ARQ_SC_DEEP_FLOOR_DB (-11)

/* Calling a gateway that scans (#807): a caller that expects one repeats the
 * control-mode CALL quickly, so that one starts while the gateway is on the
 * channel (its lock holds the scanner, arq.c arrival_hold).  Off (the
 * default), the wait after every repeat is the floor's 24 s, and the two
 * 27 s CALLs on the 500 Hz MFSK cannot be caught: 5 CALLs in 150 s, of which
 * 3 can stop a scanner.  On:
 *   - the CALL after one on the control mode is due ARQ_CALL_SCAN_INTERVAL_S
 *     after that ends (and the retry stagger), or ARQ_CALL_SCAN_STEP_S
 *     later in turn, so that the CALLs do not keep step with the scan: 8.7 s
 *     apart, they caught a 2 x 4.5 s one from 56 % of its phases, 100 % so
 *     (timing model).  The callee's ACCEPT is on
 *     the air by then -- its decode bound (1 s) and guard (0.7 s) after our
 *     CALL -- and a decoder of ours on it holds the CALL (call_must_wait),
 *     on either carrier.  A floor ACCEPT our decoders are not on is keyed
 *     over, which the 24 s was for;
 *   - so every ARQ_CALL_SCAN_FLOOR_EVERY-th CALL is on the bandwidth's floor
 *     (arq_call_carrier), with the full wait before it and after it: the
 *     callee is not keying when it comes, and its ACCEPT is not keyed over.
 *     A path that needs the floor connects there.  Without the wait before
 *     it, 24 of 40 calls with a weak return path and no decoder on the
 *     ACCEPT failed (conn_bench, asym:-4:-9).  A caller wider than 500 Hz
 *     keys none on the 500 Hz MFSK;
 *   - the call may make at least ARQ_CALL_SCAN_RETRY_SLOTS repeats, whatever
 *     smaller RETRIES says, unless it ends earlier (arq_call_max_s too: an
 *     MFSK-only caller, on the floor every time, gets 8 CALLs at 2300 Hz and
 *     5 at 500 Hz in the default 300 s).
 * CALLINT overrides the interval, as it does without this. */
#define ARQ_CALL_SCANNING_DEFAULT  0
#define ARQ_CALL_SCAN_INTERVAL_S   5.0f
#define ARQ_CALL_SCAN_STEP_S       2.0f
#define ARQ_CALL_SCAN_FLOOR_EVERY  8
#define ARQ_CALL_SCAN_RETRY_SLOTS  15
extern _Atomic int arq_call_scanning;
void arq_protocol_set_call_scanning(bool on);

/* Whether this station takes 500 Hz sessions.  Off, a listening station does
 * not answer a CALL for a new session that advertises 500 Hz (BW500):
 * (fsm_listening) no ACCEPT on the air, no CONNECTED to the host (a scanner held while the
 * CALL arrived is released, arrival_hold), as when encryption is required and
 * the caller cannot meet it.  For a station that takes only wide sessions:
 * one in the US ACDS segments, where wide stations must operate and narrow
 * ones may go elsewhere.  Nor does it answer a CALL on the 500 Hz MFSK
 * (arq_call_carrier) from a wider caller, whose other CALLs it answers
 * (refuses_narrow, refuses_narrow_carrier).  And a call of ours made wide ends
 * if the callee's ACCEPT says 500 Hz (fsm_calling); one made at BW500
 * connects.  Our own CALLs on the 500 Hz MFSK are arq_call_mfsk500's. */
#define ARQ_ANSWER_BW500_DEFAULT 1
extern _Atomic int arq_answer_bw500;
void arq_protocol_set_answer_bw500(bool on);

/* Deterministic per-node retry rank from the exchanged callsign pair.
 * strcmp() is antisymmetric, so the two peers always disagree: one returns 0
 * (send first) and the other 1 (defer).  Returns -1 when the pair is
 * degenerate (identical or missing callsigns) — a misconfiguration that falls
 * back to a random draw. */
int arq_protocol_retry_rank(const char *local_call, const char *remote_call);

uint64_t arq_protocol_retry_deadline_ms(float seconds, int rank);

/* The two callsigns a CONNECTED reports: src is the station that called, dst
 * the one that was called, on both peers.
 *   we_called    which side we are, as the FSM knows it
 *   remote_call  the peer
 *   local_call   callee: the callsign the caller dialed (empty: the primary)
 *   connect_src  caller: the source of the host's CONNECT (empty: the primary)
 *   my_call      our primary callsign
 * src and dst hold bufsz bytes each. */
void arq_protocol_session_calls(bool we_called, const char *remote_call,
                                const char *local_call, const char *connect_src,
                                const char *my_call,
                                char *src, char *dst, size_t bufsz);

#define ARQ_CALL_RETRY_SLOTS       atomic_load(&arq_call_retry_slots)
#define ARQ_ACCEPT_RETRY_SLOTS     atomic_load(&arq_accept_retry_slots)
#define ARQ_DISCONNECT_RETRY_SLOTS atomic_load(&arq_disconnect_retry_slots)

/* The silence between two frames of one keydown (the carousel's poll and its
 * first burst).  The peer is already receiving, so this is not a turnaround:
 * it only has to let the peer's control decoder report the first frame and
 * its payload decoder drop any sync taken off it before the next preamble
 * arrives.  Measured, not tuned: see the one-keydown bench. */
#define ARQ_ACK_DATA_GAP_MS           300

/* Listen before talk.  "Busy" is a decoder holding sync on an incoming burst
 * (arq_update_link_metrics()); HOLD_MS is how stale a sync observation may be
 * and still count as busy.  The modem updates it once per RX chunk, so this
 * only covers scheduling jitter, not a whole frame: sync keeps being
 * re-observed for as long as the burst lasts.
 *
 * A deferred transmission (the DISCONNECT) waits in DEFER_MS steps, at most
 * DEFER_MAX of them: false sync is real (a payload decoder can latch onto a
 * control burst), and a decoder stuck in sync must not block a transmission
 * forever, so after that we key anyway and take the collision. */
#define ARQ_CHANNEL_SYNC_HOLD_MS      250
#define ARQ_CHANNEL_DEFER_MS          500
#define ARQ_CHANNEL_DEFER_MAX         20   /* ~10 s, then key regardless */
/* Our own keydown is no false sync: its end is TX_COMPLETE, and a DISCONNECT
 * keyed then goes out behind it with no reply window (a frame queued while
 * keyed plays right after).  So steps while we are keyed have a cap of their
 * own, the longest keydown (the carousel's 30 s) and a margin, only for a
 * TX_COMPLETE that never comes; the end of the keydown starts the budget
 * above afresh.  With the shared 10 s, an MFSK floor round (27 s) used it up
 * and the DISCONNECT keyed 22 ms after it, over the peer's ACK: both lost,
 * the teardown 46 s and two retries (NW8L-KA8RYU, IONOS MPD -5 dB, 1.9.22). */
#define ARQ_CHANNEL_DEFER_KEYED_MAX   64   /* 32 s */
/* A CALL held for a frame (arq_fsm.c, call_must_wait) waits this long past
 * the frame's end, so that the frame can decode first: an ACCEPT does, and a
 * CALL keyed just before it went out from a caller already connected.  The
 * floor's decode allowance (carousel.c D_MFSK_MS 4500; ~3.7 s on air) and one
 * deferral step: a decode at the allowance's very end otherwise ties with the
 * CALL (specs/connect/ConnectCarrier.tla, DW). */
#define ARQ_CALL_DECODE_WAIT_MS       (4500 + ARQ_CHANNEL_DEFER_MS)
/* After a session we ended with a DISCONNECT the peer never answered
 * (ABORT's one, or retries spent): how long LISTENING keeps its seed, so
 * that a poll of the peer's -- it never heard us hang up -- still decodes
 * and is answered with the DISCONNECT again, at most LINGER_REPLIES times.
 * The peer polls every 11-15 s above the floor, so 60 s is four or five of
 * them.  On air (K7EK, callee, N3JXB caller, 2026-11-26 19:30:41Z): the
 * host's ABORT came 0.3 s before the end of K7EK's DISCONNECT, N3JXB never
 * decoded it, and polled for 70 s until its operator pressed Stop; K7EK's
 * decoders locked on three of those polls in 30 s and could not read them
 * (the seed was gone). */
#define ARQ_LINGER_MS                 60000
#define ARQ_LINGER_REPLIES            2
/* A station we are calling is taking another caller (arq_fsm.c,
 * call_held_for_rival): our CALLs wait until RIVAL_HOLD_MS after the last
 * proof of it, or RIVAL_MAX_MS into the call if sooner, plus a spread of
 * 0..RIVAL_SPREAD_MS.  The proof (arq_protocol_rival_heard) is the callee's own
 * ACCEPT or CALL, or an ACCEPT to it: each renews the hold.  A third
 * station's CALL to it holds from the first of that caller's run of CALLs,
 * and its repeats do not extend the hold: a station that calls and is never
 * answered says the callee is idle, not busy.  Mostly the session that
 * follows is out of our hearing, and its frames are seeded, not connect
 * frames: 180 s past the exchange covers the BBS forwards on air,
 * 1.5-4 min.  On air (KG9NI calling K7EK, 1.9.26, 2026-11-26 22:21Z):
 * KG9NI decoded N3JXB's two CALLs to K7EK, went to the MFSK floor 6 s later
 * and keyed 13.5 s and two 27 s CALLs over the K7EK-N3JXB session for
 * 3 minutes.
 *
 * The spread: every caller that heard the same exchange would release at
 * the same moment, and a CALL that started less than a sync time ago is not
 * yet heard (call_must_wait), so two waiting callers keyed together, retry
 * for retry (review of #677).  Drawn per call, from our callsign and the
 * call's start: about four control-mode CALL intervals, so two callers
 * start within a sync time (~1.5 s) of each other about one time in ten;
 * apart, the later one hears the first's CALL and holds on it.
 * (specs/connect/CallHold.tla, NoOverlap; Mut_samerelease.)
 *
 * The ceiling holds with arq:call_max_s = 0 too, where RETRIES alone would
 * end the call and no slot is spent while held: twice the default
 * call_max_s.  (CallHold.tla, Bounded; Mut_anyframe.) */
#define ARQ_CALL_RIVAL_HOLD_MS        180000
#define ARQ_CALL_RIVAL_SPREAD_MS      30000
#define ARQ_CALL_RIVAL_MAX_MS         600000

/* The connect exchanges between other stations we decoded, kept for
 * call_held_for_rival: channel observations, not a session's (one station
 * per process; the sim, which runs several, decodes no other pair's
 * exchange).  Written and read on the FSM's thread (RX_RIVAL).
 *
 * accept: an ACCEPT from called_crc to caller_crc; else a CALL to
 * called_crc from caller_crc (0 with the caller unknown: another protocol
 * version), caller its callsign ("" unknown). */
void arq_protocol_rival_heard(bool accept, uint16_t called_crc, uint16_t caller_crc,
                              const char *caller, uint64_t now_ms);
/* The latest proof that the station with this CRC is taking another caller:
 * when (0: none), whether it is its own exchange (it ACCEPTs, CALLs, or is
 * ACCEPTed) or a third station's CALL to it, and the other station's
 * callsign where known ("" else). */
typedef struct {
    uint64_t at_ms;
    bool     own;
    char     other[16];
} arq_rival_seen_t;
bool arq_protocol_rival_seen(uint16_t station_crc, arq_rival_seen_t *out);
void arq_protocol_rivals_clear(void);
/* Before a DISCONNECT: how long past the longer reply guard to leave for a
 * frame our last transmission invited to start and be heard, before keying
 * over the gap. */
#define ARQ_REPLY_WINDOW_MARGIN_MS    1000

/* Decode thresholds (dB) of the rungs, which set the carousel's start rung
 * (carousel.c, car_start_level) and MFSK's place below DATAC15. */
#define ARQ_SNR_HYST_DB               5.0f
/* The 2 kHz MFSK rung (BW2300/BW2750 rung 1): 90 % at -8 dB on white noise
 * (MFSK reads the burst's SNR3k, constant-envelope: the carrier axis), plus
 * the ~1.5 dB the OFDM rungs keep; -5 under CCIR Moderate/Poor. */
#define ARQ_SNR_MIN_MFSK_W2_DB       -6.5f
/* The FSK ladder's 16-tone rung (MERCURY_MODE_MFSK_W4), by DATAC3's rule
 * below: what the modem reads where 90 % of its frames decode on white noise,
 * plus 1.5 dB.  That is -6.2 dB SNR3k (300 bursts a point: 99 % at -5, 96 % at
 * -6, 40 % at -6.5, under 1 % at -7), read 1.1 dB lower; on air (IONOS WGN
 * -6 to +3 dB, 500 MFSK frames) the reading ran 1.2 dB under the burst's S/N
 * too.  At WGN -3 dB it read -5.3 to -5.6 at the first try and decoded 47
 * frames of 48.  Fading: FADE_MARGIN_W4_DB (carousel.c). */
#define ARQ_SNR_MIN_MFSK_W4_DB       -5.8f
/* The PSK rung (BW2300/BW2750 rung 2), by the rule below: 90 % reads at
 * -4.5 dB on white noise (utils/psk_sweep, 80 frames a point; the reading
 * is the burst's S/N), plus 1.5 dB.  Faded it needs ~5 dB more (CCIR
 * Moderate/Poor 90 % at +1.6/+1.8 dB carrier, 0.2/0.4 dB burst). */
#define ARQ_SNR_MIN_PSK3_DB          -3.0f
/* The short control frame: 90 % at -2 dB carrier on white noise, +1/+2 dB
 * under CCIR Poor/Moderate (24 markers, 80 bursts a point), against the
 * control mode's -6 and +2/+1.  Used only where the peer reads my frames
 * this far above it (a reading is the burst's S/N, ~3 dB under the
 * carrier's): in the sim matrix a gate at 0 dB gave 0.926 of the session
 * time, at 3 dB 0.939, at 6 dB 0.953, and none of them lost anything at the
 * weak end; a burst 4 dB less robust than measured, gated at 3 dB, 0.943. */
#define ARQ_SNR_MIN_CTL_FAST_DB       3.0f
#define ARQ_SNR_MIN_DATAC15_DB       -7.0f  /* its cliff (sim, bench): below
                                             * it the carousel's MFSK rung wins */
/* The control-deafness hysteresis (carousel.c, car_on_frame): a session
 * whose smoothed reading of the peer falls below ON puts its control on
 * MFSK, and takes it back above OFF.  A connect frame decoded on the control
 * mode decides at ON too (arq_protocol_connect_deaf_db), so the connect and
 * the carousel's first reading agree. */
#define ARQ_SNR_CTL_DEAF_ON_DB       (ARQ_SNR_MIN_DATAC15_DB - 0.5f)
#define ARQ_SNR_CTL_DEAF_OFF_DB      (ARQ_SNR_MIN_DATAC15_DB + 1.0f)
#define ARQ_SNR_MIN_DATAC4_DB        -6.0f  /* bench (docs/MODES.md):
                                             * DATAC15/DATAC4 goodput crossover
                                             * ~-7.5 dB MPP / -8.5 dB AWGN     */
/* From DATAC3 up, each rung's threshold is the S/N the modem reports where
 * 90 % of its frames decode on white noise (utils/rung_sweep, 40 bursts a
 * 0.5 dB point; the reading equals the burst S/N since the maps were refit)
 * plus about 1.5 dB, the margin DATAC3 (-3.0) and DATAC1 (1.7) keep.
 * Each lands ~2 dB over its goodput crossover with the rung below on the
 * same sweep (DATAC1->DATAC17 3.8, DATAC17->QAM16C2 9.6; DATAC3->DATAC1
 * 0.8 against its 3.0), so a first probe, allowed SNR_GATE_DB/2 under the
 * threshold, comes just above the crossover.  The
 * old DATAC17 (7) and QAM16C2 (13) values were set on readings ~2 dB high:
 * on air the refit maps read ~11 dB where the old read 12.9, and QAM16C2
 * was never reached (QAM16C2's moved with its map, #575).                                    90 % reads at   */
#define ARQ_SNR_MIN_DATAC3_DB        -1.0f  /* -3.0 */
#define ARQ_SNR_MIN_DATAC1_DB         3.0f  /*  1.7 */
#define ARQ_SNR_MIN_DATAC17_DB        5.5f  /*  3.9 */
#define ARQ_SNR_MIN_QAM16C2_DB       11.5f  /* 10.2 */
/* The 2.0 bandwidth ladders' rungs (car_set_bandwidth), by the same rule. */
#define ARQ_SNR_MIN_DATAC17W_DB       6.5f  /*  4.8 */
#define ARQ_SNR_MIN_QAM16C2W_DB      13.5f  /* 11.9 */
#define ARQ_SNR_MIN_DATAN1_DB         0.0f  /* -1.7 */
#define ARQ_SNR_MIN_QAM16N1_DB        6.0f  /*  4.4 */
#define ARQ_SNR_MIN_QAM16N2_DB        7.5f  /*  5.9 */
/* Rung 7, 64-QAM (BW2300 and BW2750).  White noise delivers 90 % from
 * ~14 dB burst S/N on both (utils/rung_sweep, 60 bursts), and the rule above
 * would put the threshold at 16.  It sits 2 dB higher: under CCIR Poor the
 * reading is 4-6 dB under CCIR Good's at the same channel S/N, and a 64-QAM
 * probe from a Poor reading of ~15 dB was lost and cost ~13 s, an exchange
 * for one rung-6 frame (Go harness, Watterson, 32 kB: Poor at 17 dB took
 * 1.17 of the rung-6 cap's time at 16, 1.01 at 18; white noise and Good
 * ~0.75 / ~0.78 at either). */
#define ARQ_SNR_MIN_QAM64C2_DB       18.0f  /* 14.0 */
#define ARQ_SNR_MIN_QAM64C2W_DB      18.5f  /* 14.2 */

/* Absolute cap on how long an APP_DISCONNECT may stay deferred while the FSM
 * tries to drain the last app bytes.  Once the application has asked to
 * disconnect, the deferral must always resolve into a clean air-side
 * DISCONNECT handshake within this window — otherwise a stuck session keeps
 * keying the rig forever (the K7EK "Mercury kept hanging on" report).  On a
 * healthy link the drain completes in seconds, so this only bites when the
 * link is failing. */
#define ARQ_DISCONNECT_DRAIN_TIMEOUT_S_DEFAULT 45
extern _Atomic int arq_disconnect_drain_timeout_s;
#define ARQ_DISCONNECT_DRAIN_TIMEOUT_S atomic_load(&arq_disconnect_drain_timeout_s)

/* Mode table (defined in arq_protocol.c) */
extern const arq_mode_timing_t arq_mode_table[];
extern const int                arq_mode_table_count;

/* ======================================================================
 * Frame codec API
 * ====================================================================== */

/**
 * @brief Encode a parsed header into the first ARQ_FRAME_HDR_SIZE bytes of buf.
 * @return 0 on success, -1 if buf_len < ARQ_FRAME_HDR_SIZE.
 */
int arq_protocol_encode_hdr(uint8_t *buf, size_t buf_len, const arq_frame_hdr_t *hdr);

/**
 * @brief Decode the ARQ header from the first bytes of buf.
 * @return 0 on success, -1 if buf too short.
 */
int arq_protocol_decode_hdr(const uint8_t *buf, size_t buf_len, arq_frame_hdr_t *hdr);

/**
 * @brief Map a configured bandwidth in Hz to an on-air BW token.
 * @return ARQ_BW_TOKEN_* value, or ARQ_BW_TOKEN_NONE if unsupported.
 */
uint8_t arq_protocol_bw_token_from_hz(int bw_hz);

/**
 * @brief Map an on-air BW token back to Hz.
 * @return 500/2300/2750 on success, or 0 if the token is invalid.
 */
int arq_protocol_bw_hz_from_token(uint8_t bw_token);

/**
 * @brief Encode a floating-point SNR (dB) into the snr_raw wire byte.
 * @return Encoded byte (0 if snr_db is out of range or unknown).
 */
uint8_t arq_protocol_encode_snr(float snr_db);

/**
 * @brief Decode snr_raw wire byte back to float dB.
 * @return SNR in dB, or 0.0f if snr_raw == 0 (unknown).
 */
float arq_protocol_decode_snr(uint8_t snr_raw);

/**
 * @brief Look up mode timing entry for a FreeDV mode.
 * @return Pointer to timing entry, or NULL if mode is unknown.
 */
const arq_mode_timing_t *arq_protocol_mode_timing(int freedv_mode);
/* Samples queued for one burst, in ms. No inter-burst gap or scheduling margin. */
uint32_t arq_protocol_burst_ms(int mode);

/**
 * @brief Longest single-burst airtime across the whole mode table, in seconds.
 *
 * The RX side must be able to hold a burst of ANY mode the peer might send,
 * not just the one currently selected — the peer can change rung between our
 * bursts, and the first frame of the new rung arrives before we know about it.
 * Buffers sized from the active mode are therefore always one step behind.
 */
float arq_protocol_longest_burst_s(void);

/**
 * Return the CALL/ACCEPT retry interval in seconds, applying any
 * CALLINT override.  Falls back to the DATAC16 table default (8.0s).
 */
float arq_protocol_call_interval_s(void);

/** Below what SNR a connect frame (CALL, ACCEPT) received on mode puts the
 *  session's control on MFSK: ARQ_SNR_CTL_DEAF_ON_DB on the control mode,
 *  ARQ_SNR_MIN_DATAC15_DB on any other.  MERCURY_CONNECT_DEAF_DB sets the
 *  control mode's line for an A/B on air, within [-10, ARQ_SNR_CTL_DEAF_OFF_DB);
 *  any other value is ignored.  Set below ARQ_SNR_CTL_DEAF_ON_DB, a session
 *  that connects between the two starts on the control mode and the
 *  carousel's first reading there may still put it on MFSK (#711).
 *  *overridden (may be NULL): the variable set it. */
float arq_protocol_connect_deaf_db(int mode, bool *overridden);
/* The wait after a CALL on this carrier.  After an MFSK CALL: the callee
 * decodes it ~4 s after it ends, answers one guard later with a 13.5 s MFSK
 * ACCEPT, which this end decodes ~4 s after -- about 24 s, where the table's
 * DATAC16-shaped interval would key the next CALL over the answer. */
float arq_protocol_call_interval_for_mode_s(int mode);

/* The MFSK floor of a session at this bandwidth (Hz): the 500 Hz geometry
 * (MERCURY_MODE_MFSK_N32, 32 tones 15.6 Hz apart) for BW500, whose stations
 * may sit behind a 500 Hz filter that no 1 kHz MFSK passes; the 1 kHz floor
 * (MERCURY_MODE_MFSK) otherwise.  Per bit the two reach equally far on AWGN
 * (the narrow one's 3 dB is twice the airtime), the 1 kHz one further on
 * flutter, in half the keydown. */
int arq_floor_mode(int bw_hz);

/**
 * @brief Compute CRC16-CCITT of an uppercase-normalised callsign.
 * Used to encode/validate the DST field in CALL/ACCEPT frames.
 */
uint16_t arq_protocol_callsign_crc16(const char *callsign);

/* ======================================================================
 * Frame builder API
 *
 * Each function fills `buf` (caller-provided) with a complete ready-to-TX
 * frame (framer byte + header/payload) and returns the total byte count,
 * or -1 if buf_len < required size or arguments are invalid.  Control frames
 * are padded to ARQ_CONTROL_FRAME_SIZE (14 bytes) on the air.
 * ====================================================================== */

/** DISCONNECT frame (PACKET_TYPE_ARQ_CONTROL). */
int arq_protocol_build_disconnect(uint8_t *buf, size_t buf_len,
                                   uint8_t session_id, uint8_t snr_raw);

/* --- CALL/ACCEPT of Mercury 2.0 (PACKET_TYPE_ARQ_CALL2) ---
 *
 * 14 bytes (a DATAC16 frame), padded to the frame on MFSK.  Byte 0 is the
 * framer: type CALL2, and in its extension the bandwidth token (2 bits), the
 * 2.x minor revision (2 bits, ARQ_CONNECT_MINOR) and the TX-MFSK-only bit.  Every 1.9.x
 * release drops the type,
 * and a CALL of theirs (PACKET_TYPE_ARQ_CALL) addressed to this station is
 * logged, not answered: the versions do not connect (docs/CAROUSEL-ARQ.md,
 * "Wire formats").
 *
 * The 1.9.x frames, type CALL, carried in their extension the bandwidth
 * token, a 2-bit protocol version and a carousel bit:
 * Version 1 was 1.9.18.  Version 2 moved MFSK's tones from 1531..2500 Hz to
 * 1015.6..1984.4 Hz, centred on 1500 Hz like the codec2 modes; the frames are
 * the same, but a pair of versions 1 and 2 would connect on DATAC16 and then
 * never hear each other at the floor, so the version keeps them apart.
 * Version 3 (after 1.9.19) gave a BW500 session its own floor, the 500 Hz
 * MFSK (arq_floor_mode), and was the last value the two bits held.
 * Mercury 2.0 took another packet type (CALL2, above).
 *
 * Minor 1 added the TX-MFSK-only bit, a station capability: "I can only
 * transmit MFSK" (arq:mfsk_tx_only; an FSK-only radio).  1.9.20 sent minor
 * 0 in 3 bits and read the bit as part of the minor.  Every 2.0 station,
 * minor 0 after the wrap, reads the bit.
 *
 *   CALL    1: 0 | session id (its low bit: the encryption offer)
 *           2-3: CRC16 of the called callsign
 *           4-13: the caller's callsign, arithmetic-coded
 *   ACCEPT  1: 1 | session id   2-3: CRC16 of the caller's callsign
 *           4-5: CRC16 of the called callsign   6-7: the callee's nonce
 *           8: the caller's start rung (3 bits), the callee hears the caller
 *              below the control mode (bit 3), the answer to the encryption
 *              offer (bit 4), the answer to the compression offer (bit 5),
 *              2 bits zero
 *           9: the SNR the callee read the CALL at, dB + 128 (0: unknown)
 *           10-13: zero
 *
 * The encryption offer and answer (arq_crypto.h; [crypto], off by default):
 * the caller decides the offer once per CONNECT, as it picks the session id,
 * and the offer is part of that id, which the ACCEPT and every frame of the
 * session carry; an ACCEPT of the id answers that id's offer.  A station
 * with [crypto] off sends both 0 and ignores them.
 *
 * The compression offer and answer (car_comp.h; the host's COMPRESSION
 * command, [compression]): the offer is byte 13's low bit of the CALL
 * (ARQ_CALL_COMPRESS_OFFER), decided once per CONNECT, and the answer is
 * ACCEPT byte 8 bit 5, set only when the CALL offered.  Byte 13 is the last
 * of the ten the caller's callsign may take.  The callsign's code ends
 * itself, so a 1.9.28 station reads the callsign and never the bit, and
 * answers without bit 5.  A callsign that fills the ten bytes leaves no room:
 * that CALL offers nothing.  Not in the session id: a DISCONNECT names its
 * session by the id alone (plain CRC), so an id that says "offers" is an id
 * strangers share (specs/teardown, Foreign.cfg).
 *
 * The FSK ladder's offer and answer (arq:fsk_ladder, off by default) go the
 * same way: byte 13 bit 2 of the CALL (ARQ_CALL_FSK_OFFER; bit 1 is left
 * free) and ACCEPT byte 8 bit 6, set only when the CALL offered.  A station
 * without it reads the callsign and never the bit, and answers without bit 6:
 * the pair then runs the standard ladder. */
/* This station's minor.  The two bits ran out at 3 (1.9.27): 2.0 wraps to 0.
 * A station takes the minors from ARQ_CONNECT_MINOR_MIN up to its own,
 * counted round the wrap (arq_protocol_connect_compatible): with both 0,
 * minor 0 only, so 1.9.21-1.9.27 (minors 1-3) are refused both ways --
 * 1.9.25-1.9.27 refuse minor 0 themselves, 1.9.21-1.9.24 read any minor
 * and answer, and the 2.0 caller ends the call on that ACCEPT
 * (RX_ACCEPT_OLD).  1.9.20 sent minor 0 too and reads any minor: it is the
 * one release the wrap cannot keep apart, and would connect on another
 * ladder (specs/connect, ConnectHandshake_old20.cfg).  It was current two
 * days (1.9.21 followed on 2026-10-24); that risk is taken.
 *
 * The next wire break cannot be a plain bump.  Each of minors 1, 2 and 3
 * pairs with a release in the field, on another ladder: 1.9.21-1.9.24 read
 * any minor, 1.9.25-1.9.26 take 2 and up, 1.9.27 takes 3.  It needs another
 * field or frame type.  Nor does minor 0 tell 2.0 development builds apart:
 * a ladder change before 2.0 (rung 7, arq:rung7) has to land before 2.0 is
 * released. */
#define ARQ_CONNECT_MINOR             0
/* The lowest minor this station connects to.  Of 1.9.x: minor 2 (1.9.25)
 * gave each bandwidth its own ladder (BW2300 rung 1 the 2 kHz MFSK, the BW500
 * and BW2750 ladders, the 500 Hz deep floor) and changed the QAM16C2 and
 * DATAC17 frames; minor 3 put the three-carrier PSK (PSK3) at rung 2 of
 * BW2300 and BW2750, where DATAC4 was, and added the short control frame
 * (PSKC), which a minor-2 station cannot decode.  The wire carries a rung's
 * level, not its mode, so a pair that maps a level to different modes would
 * lose every round there: the versions do not connect. */
#define ARQ_CONNECT_MINOR_MIN         0
#define ARQ_CONNECT_EXT_BW_MASK       0x03
#define ARQ_CONNECT_EXT_MINOR_SHIFT   2
#define ARQ_CONNECT_EXT_MINOR_MASK    0x0C
#define ARQ_CONNECT_EXT_TXMFSK        0x10  /* the sender transmits only MFSK */
#define ARQ_ACCEPT_CALLED_CRC_IDX     4
#define ARQ_ACCEPT_NONCE_IDX          6
#define ARQ_ACCEPT_LEVEL_IDX          8
#define ARQ_ACCEPT_LEVEL_MASK         0x07
#define ARQ_ACCEPT_CTL_DEAF_BIT       0x08  /* the callee hears the caller below
                                               the control mode */
#define ARQ_ACCEPT_CRYPTO_BIT         0x10  /* the callee takes the encryption
                                               offer */
#define ARQ_ACCEPT_COMPRESS_BIT       0x20  /* the callee takes the compression
                                               offer (#506) */
#define ARQ_CALL_CRYPTO_OFFER         0x01  /* in the session id: the caller
                                               offers encryption */
#define ARQ_CALL_FLAGS_IDX            13    /* the callsign's last byte, where it
                                               leaves it free (a 0 there) */
#define ARQ_CALL_COMPRESS_OFFER       0x01  /* in it: the caller offers
                                               compression (#506) */
#define ARQ_CALL_FSK_OFFER            0x04  /* ...and the FSK ladder
                                               (arq:fsk_ladder) */
#define ARQ_ACCEPT_FSK_BIT            0x40  /* in the ACCEPT's level byte: the
                                               callee takes that offer */
#define ARQ_ACCEPT_SNR_IDX            9

/** Build a CALL.  tx_mfsk: this station can only transmit MFSK.  The
 *  encryption offer is session_id's low bit (ARQ_CALL_CRYPTO_OFFER).
 *  compress: offer compression (left out if the callsign fills the frame).
 *  @return ARQ_CONTROL_FRAME_SIZE (14), or -1. */
int arq_protocol_build_call(uint8_t *buf, size_t buf_len,
                            uint8_t session_id,
                            const char *caller, const char *called,
                            int bw_hz, bool tx_mfsk, bool compress);

/** Build an ACCEPT.  called: the callsign the CALL was addressed to (the
 *  callee's primary or a secondary); start_level 0..6; ctl_deaf: the callee
 *  hears the caller below the control mode; call_snr_db: what it read the
 *  CALL at (NAN: unknown); tx_mfsk: this station can only transmit MFSK.
 *  crypto: take the encrypted session the CALL offered.  compress: take the
 *  compression the CALL offered (set only when the CALL offered it).
 *  @return ARQ_CONTROL_FRAME_SIZE (14), or -1. */
int arq_protocol_build_accept(uint8_t *buf, size_t buf_len,
                              uint8_t session_id,
                              const char *called, const char *caller,
                              int bw_hz, int start_level, bool ctl_deaf,
                              float call_snr_db, uint16_t nonce,
                              bool tx_mfsk, bool crypto, bool compress);

/** Is buf a CALL or ACCEPT of this protocol (2.0, any minor revision)? */
bool arq_protocol_connect_version_ok(const uint8_t *buf, size_t buf_len);

/** The 2.x minor revision of a CALL or ACCEPT (version_ok already checked). */
int arq_protocol_connect_minor(const uint8_t *buf);
/** Does this station connect to the sender of buf?  Its minor lies from
 *  ARQ_CONNECT_MINOR_MIN up to ARQ_CONNECT_MINOR, counted round the wrap. */
bool arq_protocol_connect_compatible(const uint8_t *buf);

/** A CALL's encryption offer (its session id's low bit) or an ACCEPT's
 *  answer (ARQ_ACCEPT_CRYPTO_BIT). */
bool arq_protocol_connect_crypto(const uint8_t *buf);

/** A CALL's compression offer (ARQ_CALL_COMPRESS_OFFER) or an ACCEPT's
 *  answer (ARQ_ACCEPT_COMPRESS_BIT). */
bool arq_protocol_connect_compress(const uint8_t *buf);

/** A CALL's offer of the FSK ladder (ARQ_CALL_FSK_OFFER) or an ACCEPT's
 *  answer (ARQ_ACCEPT_FSK_BIT). */
bool arq_protocol_connect_fsk(const uint8_t *buf);
/** Put the offer in a built CALL (not if the callsign fills the frame), or
 *  the answer in a built ACCEPT. */
void arq_protocol_mark_fsk(uint8_t *buf);

/** Is a CALL or ACCEPT addressed to callsign (bytes 2-3, all 16 bits)?
 *  Requires at least ARQ_CONNECT_PAYLOAD_IDX + 2 bytes in @p buf. */
bool arq_protocol_connect_dst_matches(const uint8_t *buf, size_t buf_len,
                                      const char *callsign);

/** Parse a CALL: session id, the caller's callsign, the bandwidth, and the
 *  caller's TX-MFSK-only capability.  @return 0, or -1 (wrong version, bad
 *  bandwidth token, undecodable call). */
int arq_protocol_parse_call(const uint8_t *buf, size_t buf_len,
                            uint8_t *session_id_out, char *caller_out,
                            int *bw_hz_out, bool *tx_mfsk_out);

typedef struct {
    uint8_t  session_id;
    int      bw_hz;
    uint16_t called_crc;     /* CRC16 of the callsign the caller called */
    uint16_t nonce;          /* the callee's session nonce */
    int      start_level;    /* 0..6 */
    bool     ctl_deaf;       /* the callee hears the caller below the control mode */
    float    call_snr_db;    /* what the callee read the CALL at; NAN: unknown */
    bool     tx_mfsk;        /* the callee can only transmit MFSK */
} arq_accept_t;

/** Parse an ACCEPT (its encryption and compression answers:
 *  arq_protocol_connect_crypto, arq_protocol_connect_compress).
 *  @return 0, or -1 (wrong version, bad bandwidth token, a reserved bit set,
 *  a start rung off the ladder). */
int arq_protocol_parse_accept(const uint8_t *buf, size_t buf_len, arq_accept_t *out);

/**
 * Build a compact DATAC16 CQ frame carrying source callsign and BW token.
 */
int arq_protocol_build_cq(uint8_t *buf, size_t buf_len,
                           const char *src, int bw_hz);

/**
 * Parse a compact DATAC16 CQ frame.
 */
int arq_protocol_parse_cq(const uint8_t *buf, size_t buf_len,
                           char *src_out, int *bw_hz_out);

#endif /* ARQ_PROTOCOL_H_ */
