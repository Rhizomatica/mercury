/* HERMES Modem — ARQ Protocol: mode timing table and frame codec
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "arq_protocol.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <math.h>

#include "../common/virtual_clock.h"

/* Runtime-configurable retry counts, initialised from compile-time defaults */
_Atomic int arq_call_retry_slots       = ARQ_CALL_RETRY_SLOTS_DEFAULT;
_Atomic int arq_call_fast_slots        = ARQ_CALL_FAST_SLOTS_DEFAULT;
_Atomic int arq_accept_retry_slots     = ARQ_ACCEPT_RETRY_SLOTS_DEFAULT;
_Atomic int arq_disconnect_retry_slots = ARQ_DISCONNECT_RETRY_SLOTS_DEFAULT;
_Atomic int arq_silence_fallback_s    = ARQ_SILENCE_FALLBACK_S_DEFAULT;
_Atomic int arq_call_max_s            = ARQ_CALL_MAX_S_DEFAULT;
_Atomic int arq_call_mfsk500          = ARQ_CALL_MFSK500_DEFAULT;
_Atomic int arq_call_scanning         = ARQ_CALL_SCANNING_DEFAULT;
_Atomic int arq_answer_bw500          = ARQ_ANSWER_BW500_DEFAULT;
_Atomic int arq_retry_stagger_ms       = ARQ_RETRY_STAGGER_MS_DEFAULT;
_Atomic int arq_disconnect_drain_timeout_s = ARQ_DISCONNECT_DRAIN_TIMEOUT_S_DEFAULT;
_Atomic int arq_tx_mfsk_only           = 0;


/* Include FreeDV mode constants */
#include "../modem/freedv/freedv_api.h"
#include "../modem/modem_mfsk.h"   /* MERCURY_MODE_MFSK */
#include "../modem/modem_psk.h"    /* MERCURY_MODE_PSK3 */

/* Framer layer (write_frame_header, PACKET_TYPE_* constants) */
#include "../modem/framer.h"

/* Arithmetic encoder for callsign compression */
extern void init_model(void);
extern int  arithmetic_encode(const char *msg, uint8_t *output);
extern int  arithmetic_decode(uint8_t *input, int max_len, char *output, int max_output);

/* CALLSIGN_MAX_SIZE from arq.h */
#include "arq.h"

/* ======================================================================
 * Mode timing table
 *
 * frame_duration_s is the scheduler's per-frame slot (level_air), not the
 * on-air spacing: the emitted burst (burst_train_probe, single burst incl.
 * preamble -- DATAC16 3.30 s, DATAC15 3.96, DATAC4 5.39, DATAC3 3.41,
 * DATAC1 4.40, DATAC17 5.44, QAM16C2 2.88, DATAC17W 4.48, QAM16C2W 2.40,
 * DATAN1 4.16, QAM16N1/N2 2.24) plus scheduling slack, 200 ms on the fast
 * rungs (QAM16C2, DATAC17W, QAM16C2W) and 400-460 ms on the rest, the 64-QAM
 * rows of rung 7 included (see there).  round_air adds the mode's real
 * burst_gap_ms separately.  test_car_keydown_cap pins burst <= row for
 * every probed mode.
 *
 * retry_interval_s: the wait before a CALL, ACCEPT or DISCONNECT sent in
 * this mode is repeated -- the frame, the peer's answer (about 4 s back on
 * DATAC16) and a margin.  The CALL interval on DATAC16 is the CALLINT
 * default; MFSK's is arq_protocol_call_interval_for_mode_s().
 *
 * DATAC13 has no row: it is no longer an ARQ mode, and a row would collide
 * with DATAC16's 14-byte payload where modes are told apart by frame size.
 * ====================================================================== */

const arq_mode_timing_t arq_mode_table[] = {
    /*  freedv_mode           frame_dur  retry_interval  payload */
    {  FREEDV_MODE_DATAC16,   3.74f,     8.0f,           14   },
    {  FREEDV_MODE_DATAC15,   4.40f,     12.0f,          30   },
    {  FREEDV_MODE_DATAC4,    5.80f,     14.0f,          54   },
    {  FREEDV_MODE_DATAC3,    3.82f,     12.0f,          126  },
    {  FREEDV_MODE_DATAC1,    4.81f,     13.0f,          510  },
    {  FREEDV_MODE_DATAC17,   5.90f,     15.0f,          1184 },
    {  FREEDV_MODE_QAM16C2,   3.08f,     12.0f,          1183 },
    /* BW2750's top rungs (44 carriers) and BW500's above DATAC3 (9): the
     * emitted burst plus 200 ms of scheduling slack -- NOT the on-air
     * spacing, which is burst_gap_ms's (100 ms on these two, 200 on
     * QAM16C2 and the MFSK modes) and is added by round_air on top of
     * the row.  The burst is burst_train_probe's (6-burst trains decode
     * whole at zero gap on these modes, clean, near-threshold and
     * fading); the slack feeds the receiver's round-end prediction, the
     * slot planning and the keydown cap, all of which over-estimate the
     * audio on purpose. */
    {  FREEDV_MODE_DATAC17W,  4.68f,     15.0f,          1170 },
    {  FREEDV_MODE_QAM16C2W,  2.60f,     12.0f,          1169 },
    {  FREEDV_MODE_DATAN1,    4.60f,     12.0f,          243  },
    {  FREEDV_MODE_QAM16N1,   2.70f,     12.0f,          179  },
    {  FREEDV_MODE_QAM16N2,   2.70f,     12.0f,          242  },
    /* Rung 7 on BW2300 and BW2750: 64-QAM on QAM16C2's and QAM16C2W's
     * geometries, the burst (1.92 and 1.60 s: a 1.60 / 1.28 s frame and
     * 0.16 s of preamble and postamble each) and the same ~0.45 s margin.
     * These two keep the slow rows' slack on purpose, not the fast rungs'
     * 200 ms (#714 review): level_rate then rates rung 7 about 10 % low
     * against rung 6, but car_peer_keydown_max_ms (the abort DISCONNECT's
     * blind bound, channel_provably_clear) is the ladder's longest held
     * keydown, and that is QAM64C2's, at its held cap of 12, on BW2300
     * (with QAM16C2 trimmed as above; on the untrimmed rows it is QAM16C2's)
     * and QAM64C2W's, at 14, on BW2750.  At burst + 200 ms QAM64C2 cleared
     * the bound 0.74 s sooner (30510 ms, DATAC17's, for 31250) and the
     * callee keyed over the caller's next keydown in the sensed-poller sweep of
     * test_car_callee_abort_keys_off_a_sensed_poller; where the bound
     * lands in that sweep depends on where it falls in the caller's polling
     * cycle, so any change to the ladder's longest keydown can move it
     * either way.  QAM64C2W's trim is untested on BW2750, where it would
     * cut the bound by 1.94 s (#714 review).  Trimming them needs that bound
     * to stop leaning on a row first.  #806 would have (the callee's ABORT
     * DISCONNECT in a sensed slot, off the bound), and is parked: a decoder's
     * last sync is not the caller's keydown end in a fade.  Until something
     * replaces it the rows keep their slack.  test_mode_table holds every
     * OFDM row to the modem's own counts. */
    {  FREEDV_MODE_QAM64C2,   2.37f,     12.0f,          1192 },
    {  FREEDV_MODE_QAM64C2W,  2.05f,     12.0f,          1150 },
    /* The MFSK fringe rung: non-coherent 32-MFSK, a ~13.5 s burst of 98
     * payload bytes, below DATAC15 (50 % FER at -11.2 dB AWGN against
     * DATAC15's -10.3, docs/MFSK-PORT.md).  Its row also sets the
     * longest burst, which sizes the modem's RX backlog: shorter, and the
     * backlog cap chopped MFSK bursts in half (mfsk-margin, 7feaadb). */
    {  MERCURY_MODE_MFSK,     13.50f,    18.0f,          98   },
    /* The BW500 floor: the same frame on 32 tones 15.6 Hz apart, twice the
     * symbol length, 26.2 s on the air (arq_floor_mode). */
    {  MERCURY_MODE_MFSK_N32, 27.00f,    32.0f,          98   },
    /* The 2 kHz rung: the same frame on 62.5 Hz tones, half the symbol
     * length, 6.56 s on the air. */
    {  MERCURY_MODE_MFSK_W2,   6.95f,    12.0f,          98   },
    /* The three-carrier PSK rung: a 3.86 s frame of 133 payload bytes,
     * no preamble, and the same ~0.45 s margin. */
    {  MERCURY_MODE_PSK3,      4.30f,    12.0f,          133  },
    /* The short control frame: 1.42 s, the control mode's 14 bytes, and the
     * same ~0.45 s margin. */
    {  ARQ_CONTROL_MODE_FAST,  1.86f,    8.0f,           14   },
};

const int arq_mode_table_count =
    (int)(sizeof(arq_mode_table) / sizeof(arq_mode_table[0]));

/* ======================================================================
 * Mode timing lookup
 * ====================================================================== */

/* Runtime-configurable CALL/ACCEPT retry interval in seconds (set via
 * CALLINT TCP command).  0.0 = use compiled default from arq_mode_table.
 * Only affects CALL/ACCEPT retry scheduling: the DISCONNECT uses the
 * immutable table values. */
_Atomic float arq_callint_override_s = 0.0f;

const arq_mode_timing_t *arq_protocol_mode_timing(int freedv_mode)
{
    for (int i = 0; i < arq_mode_table_count; i++)
    {
        if (arq_mode_table[i].freedv_mode == freedv_mode)
            return &arq_mode_table[i];
    }
    return NULL;
}

float arq_protocol_longest_burst_s(void)
{
    float longest_s = 0.0f;
    for (int i = 0; i < arq_mode_table_count; i++)
    {
        float burst_s = arq_mode_table[i].frame_duration_s;
        if (burst_s > longest_s)
            longest_s = burst_s;
    }
    /* Unreadable table: fall back to the slowest rung we ship (DATAC17). */
    return (longest_s > 0.0f) ? longest_s : 7.4f;
}

float arq_protocol_call_interval_s(void)
{
    float override = atomic_load(&arq_callint_override_s);
    if (override > 0.0f)
        return override;

    const arq_mode_timing_t *tm = arq_protocol_mode_timing(ARQ_CONTROL_MODE);
    return tm ? tm->retry_interval_s : 8.0f;
}

float arq_protocol_call_interval_for_mode_s(int mode)
{
    float override = atomic_load(&arq_callint_override_s);
    if (override > 0.0f)
        return override;
    if (mercury_mode_is_mfsk(mode)) {
        const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
        return (tm ? tm->frame_duration_s : 13.5f) + 10.5f;
    }
    return arq_protocol_call_interval_s();
}

void arq_protocol_set_silence_fallback_s(int seconds)
{
    if (seconds < ARQ_SILENCE_FALLBACK_S_MIN || seconds > ARQ_SILENCE_FALLBACK_S_MAX)
        seconds = ARQ_SILENCE_FALLBACK_S_DEFAULT;
    atomic_store(&arq_silence_fallback_s, seconds);
}

void arq_protocol_set_call_max_s(int seconds)
{
    if (seconds < 0 || seconds > ARQ_CALL_MAX_S_MAX)
        seconds = ARQ_CALL_MAX_S_DEFAULT;
    atomic_store(&arq_call_max_s, seconds);
}

void arq_protocol_set_call_mfsk500(bool on)
{
    atomic_store(&arq_call_mfsk500, on ? 1 : 0);
}

void arq_protocol_set_call_scanning(bool on)
{
    atomic_store(&arq_call_scanning, on ? 1 : 0);
}

void arq_protocol_set_answer_bw500(bool on)
{
    atomic_store(&arq_answer_bw500, on ? 1 : 0);
}

void arq_protocol_set_call_fast_slots(int retries)
{
    int fast = retries / 2;
    if (retries <= 0 || fast < ARQ_CALL_FAST_SLOTS_DEFAULT)
        fast = ARQ_CALL_FAST_SLOTS_DEFAULT;
    if (fast > ARQ_CALL_FAST_SLOTS_MAX)
        fast = ARQ_CALL_FAST_SLOTS_MAX;
    atomic_store(&arq_call_fast_slots, fast);
}

int arq_floor_mode(int bw_hz)
{
    return bw_hz == ARQ_BANDWIDTH_NARROW_HZ ? MERCURY_MODE_MFSK_N32 : MERCURY_MODE_MFSK;
}

int arq_protocol_retry_rank(const char *local_call, const char *remote_call)
{
    if (!local_call || !remote_call || !local_call[0] || !remote_call[0])
        return -1;  /* missing identity — cannot decide, random fallback */
    int c = strcmp(local_call, remote_call);
    if (c == 0)
        return -1;  /* identical callsigns — misconfigured pair, random fallback */
    return (c > 0) ? 1 : 0;
}

uint64_t arq_protocol_retry_deadline_ms(float seconds, int rank)
{
    uint64_t now_ms = time_now_ms();
    uint64_t base_ms = (uint64_t)(seconds * 1000.0f + 0.5f);
    int stagger_ms = atomic_load(&arq_retry_stagger_ms);
    if (stagger_ms <= 0 || rank == 0)
        return now_ms + base_ms;

    if (rank == 1)
        return now_ms + base_ms + (uint64_t)stagger_ms;

    /* rank < 0: degenerate pair — random fallback over [0, stagger_ms). */
    uint64_t x = now_ms ^ 0x9E3779B97F4A7C15ULL;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;

    return now_ms + base_ms + (x % (uint64_t)stagger_ms);
}

static const char *call_or(const char *call, const char *fallback)
{
    return (call && call[0]) ? call : (fallback ? fallback : "");
}

void arq_protocol_session_calls(bool we_called, const char *remote_call,
                                const char *local_call, const char *connect_src,
                                const char *my_call,
                                char *src, char *dst, size_t bufsz)
{
    if (!src || !dst || bufsz == 0)
        return;
    const char *peer = remote_call ? remote_call : "";
    if (we_called)
    {
        snprintf(src, bufsz, "%s", call_or(connect_src, my_call));
        snprintf(dst, bufsz, "%s", peer);
    }
    else
    {
        snprintf(src, bufsz, "%s", peer);
        snprintf(dst, bufsz, "%s", call_or(local_call, my_call));
    }
}

/* ======================================================================
 * Frame header codec
 * ====================================================================== */

int arq_protocol_encode_hdr(uint8_t *buf, size_t buf_len, const arq_frame_hdr_t *hdr)
{
    if (!buf || !hdr || buf_len < ARQ_FRAME_HDR_SIZE)
        return -1;

    /* byte 0 (framer: extension + packet_type) is set by write_frame_header() */
    buf[ARQ_HDR_SUBTYPE_IDX]  = hdr->subtype;
    buf[ARQ_HDR_FLAGS_IDX]    = hdr->flags;
    buf[ARQ_HDR_SESSION_IDX]  = hdr->session_id;
    buf[ARQ_HDR_SEQ_IDX]      = hdr->tx_seq;
    buf[ARQ_HDR_ACK_IDX]      = hdr->rx_ack_seq;
    buf[ARQ_HDR_SNR_IDX]      = hdr->snr_raw;
    buf[ARQ_HDR_DELAY_IDX]    = hdr->ack_delay_raw;
    return 0;
}

int arq_protocol_decode_hdr(const uint8_t *buf, size_t buf_len, arq_frame_hdr_t *hdr)
{
    if (!buf || !hdr || buf_len < ARQ_FRAME_HDR_SIZE)
        return -1;

    hdr->packet_type   = frame_header_packet_type(buf[0]);
    hdr->frame_ext     = frame_header_extension(buf[0]);
    hdr->subtype       = buf[ARQ_HDR_SUBTYPE_IDX];
    hdr->flags         = buf[ARQ_HDR_FLAGS_IDX];
    hdr->session_id    = buf[ARQ_HDR_SESSION_IDX];
    hdr->tx_seq        = buf[ARQ_HDR_SEQ_IDX];
    hdr->rx_ack_seq    = buf[ARQ_HDR_ACK_IDX];
    hdr->snr_raw       = buf[ARQ_HDR_SNR_IDX];
    hdr->ack_delay_raw = buf[ARQ_HDR_DELAY_IDX];
    return 0;
}

uint8_t arq_protocol_bw_token_from_hz(int bw_hz)
{
    switch (bw_hz)
    {
    case ARQ_BANDWIDTH_NARROW_HZ:
        return ARQ_BW_TOKEN_500;
    case ARQ_BANDWIDTH_FULL_HZ:
        return ARQ_BW_TOKEN_2300;
    case ARQ_BANDWIDTH_TACTICAL_HZ:
        return ARQ_BW_TOKEN_2750;
    default:
        return ARQ_BW_TOKEN_NONE;
    }
}

int arq_protocol_bw_hz_from_token(uint8_t bw_token)
{
    switch (bw_token)
    {
    case ARQ_BW_TOKEN_500:
        return ARQ_BANDWIDTH_NARROW_HZ;
    case ARQ_BW_TOKEN_2300:
        return ARQ_BANDWIDTH_FULL_HZ;
    case ARQ_BW_TOKEN_2750:
        return ARQ_BANDWIDTH_TACTICAL_HZ;
    default:
        return 0;
    }
}

/* ======================================================================
 * SNR codec
 *
 * Encoding: snr_raw = clamp(round(snr_db) + 128, 1, 255); 0 = unknown.
 * Decoding: snr_db  = (float)(snr_raw - 128).
 * ====================================================================== */

uint8_t arq_protocol_encode_snr(float snr_db)
{
    /* floorf: plain (int) truncates toward zero, so negative SNRs rounded
     * asymmetrically (-1.0 dB encoded as 0 dB) — a +1 dB flattery right at
     * the fade cliff where mode decisions are most sensitive. */
    int v = (int)floorf(snr_db + 0.5f) + 128;
    if (v < 1)   v = 1;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

float arq_protocol_decode_snr(uint8_t snr_raw)
{
    if (snr_raw == 0)
        return 0.0f;  /* unknown */
    return (float)((int)snr_raw - 128);
}

/* ======================================================================
 * DISCONNECT: the one plain session frame -- an 8-byte header on the
 * control mode.  A session's other frames are the carousel's.
 * ====================================================================== */

int arq_protocol_build_disconnect(uint8_t *buf, size_t buf_len,
                                   uint8_t session_id, uint8_t snr_raw)
{
    if (!buf || buf_len < ARQ_FRAME_HDR_SIZE)
        return -1;

    memset(buf, 0, ARQ_FRAME_HDR_SIZE);
    buf[ARQ_HDR_SUBTYPE_IDX] = ARQ_SUBTYPE_DISCONNECT;
    buf[ARQ_HDR_SESSION_IDX] = session_id;
    buf[ARQ_HDR_SNR_IDX]     = snr_raw;
    write_frame_header(buf, PACKET_TYPE_ARQ_CONTROL, 0);
    return ARQ_FRAME_HDR_SIZE;
}

/* ======================================================================
 * CALL/ACCEPT frame builders and parsers
 * ====================================================================== */

/* CRC16-CCITT of uppercase-normalised callsign — for DST field validation. */
uint16_t arq_protocol_callsign_crc16(const char *callsign)
{
    char upper[CALLSIGN_MAX_SIZE];
    int n = 0;
    for (; callsign[n] && n < (int)sizeof(upper) - 1; n++)
    {
        char c = callsign[n];
        if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
        upper[n] = c;
    }
    upper[n] = 0;
    return freedv_gen_crc16((unsigned char *)upper, n);
}

/* ---- Other stations' connect exchanges (arq_protocol_rival_heard) ----
 * One row per exchange: an ACCEPT from called to caller, or a CALL to called
 * from caller.  A CALL's row keeps the first of its run of CALLs (first_ms)
 * and the latest (last_ms): a new run starts after RIVAL_HOLD_MS of silence
 * from it.  The oldest row goes when a new one needs its place. */
#define RIVAL_ROWS 8
typedef struct {
    bool     used, accept;
    uint16_t called_crc, caller_crc;
    char     caller[CALLSIGN_MAX_SIZE];
    uint64_t first_ms, last_ms;
} rival_row_t;
static rival_row_t g_rivals[RIVAL_ROWS];

void arq_protocol_rivals_clear(void)
{
    memset(g_rivals, 0, sizeof(g_rivals));
}

void arq_protocol_rival_heard(bool accept, uint16_t called_crc, uint16_t caller_crc,
                              const char *caller, uint64_t now_ms)
{
    rival_row_t *row = NULL, *oldest = &g_rivals[0];
    for (int i = 0; i < RIVAL_ROWS; i++)
    {
        rival_row_t *r = &g_rivals[i];
        if (r->used && r->accept == accept && r->called_crc == called_crc &&
            r->caller_crc == caller_crc)
        {
            row = r;
            break;
        }
        if (!r->used || (oldest->used && r->last_ms < oldest->last_ms))
            oldest = r;
    }
    if (!row)
    {
        row = oldest;
        memset(row, 0, sizeof(*row));
        row->used = true;
        row->accept = accept;
        row->called_crc = called_crc;
        row->caller_crc = caller_crc;
    }
    if (caller && caller[0])
        snprintf(row->caller, sizeof(row->caller), "%s", caller);
    if (!row->first_ms || now_ms >= row->last_ms + ARQ_CALL_RIVAL_HOLD_MS)
        row->first_ms = now_ms;        /* a new run */
    row->last_ms = now_ms;
}

bool arq_protocol_rival_seen(uint16_t station_crc, arq_rival_seen_t *out)
{
    arq_rival_seen_t best = {0};
    for (int i = 0; i < RIVAL_ROWS; i++)
    {
        const rival_row_t *r = &g_rivals[i];
        if (!r->used)
            continue;
        /* its own exchange: it answers, it calls, or it is answered */
        bool own = r->accept ? (r->called_crc == station_crc || r->caller_crc == station_crc)
                             : (r->caller_crc && r->caller_crc == station_crc);
        /* a third station's CALL to it: from the first of the run */
        bool called = !r->accept && r->called_crc == station_crc && !own;
        uint64_t at = own ? r->last_ms : called ? r->first_ms : 0;
        if (!at || at <= best.at_ms)
            continue;
        best.at_ms = at;
        best.own = own;
        best.other[0] = '\0';
        if (!r->accept && !own)
            snprintf(best.other, sizeof(best.other), "%s", r->caller);
    }
    if (out)
        *out = best;
    return best.at_ms != 0;
}

/* CALL payload layout (frame bytes 2-13, i.e. 12 payload bytes; the ACCEPT's
 * is in arq_protocol.h):
 *   Frame bytes 2-3  (payload [0..1]):  CRC16-CCITT of DST callsign, LE  (ARQ_CONNECT_DST_CRC_SIZE)
 *   Frame bytes 4-13 (payload [2..11]): arithmetic_encode(SRC only)       (ARQ_CONNECT_SRC_MAX_ENCODED = 10)
 *
 * 10 bytes encodes up to ~14 characters (38-symbol alphabet, ~5.25 bits/sym).
 * Callsigns longer than 14 characters will fail to encode. */
static int encode_callsign_payload(const char *src, const char *dst,
                                   uint8_t *out, size_t out_cap)
{
    uint8_t tmp[4096];
    int enc_len;

    if (out_cap < ARQ_CONNECT_DST_CRC_SIZE)
        return -1;

    /* Bytes [0..1]: CRC16 of DST, little-endian */
    uint16_t crc = arq_protocol_callsign_crc16(dst);
    out[0] = (uint8_t)(crc & 0xFF);
    out[1] = (uint8_t)(crc >> 8);

    /* Bytes [2..]: arithmetic_encode(uppercase SRC) */
    char src_upper[CALLSIGN_MAX_SIZE];
    int n = 0;
    for (; src[n] && n < (int)sizeof(src_upper) - 1; n++)
    {
        char c = src[n];
        if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
        src_upper[n] = c;
    }
    src_upper[n] = 0;

    init_model();
    enc_len = arithmetic_encode(src_upper, tmp);
    if (enc_len <= 0)
        return -1;

    size_t src_cap = out_cap - ARQ_CONNECT_DST_CRC_SIZE;
    /* Refuse rather than truncate.  A truncated arithmetic code is not a
     * shortened callsign -- it decodes to a DIFFERENT string at the far end,
     * so the peer either answers a call from a station that does not exist or
     * silently drops one that does.  Failing here makes the operator's
     * over-long callsign visible instead of turning it into a wrong one. */
    if ((size_t)enc_len > src_cap)
        return -1;
    memcpy(out + ARQ_CONNECT_DST_CRC_SIZE, tmp, (size_t)enc_len);
    return (int)(ARQ_CONNECT_DST_CRC_SIZE + (size_t)enc_len);
}

/* Decode: bytes [2..] are arithmetic-encoded SRC only.
 * DST is not in the frame; caller validates via CRC at bytes [0..1]. */
static int decode_callsign_payload(const uint8_t *in, size_t in_len,
                                   char *src_out, char *dst_out)
{
    if (in_len < ARQ_CONNECT_DST_CRC_SIZE)
        return -1;

    dst_out[0] = 0;  /* DST not transmitted as string */

    init_model();
    if (arithmetic_decode((uint8_t *)(in + ARQ_CONNECT_DST_CRC_SIZE),
                          (int)(in_len - ARQ_CONNECT_DST_CRC_SIZE),
                          src_out, CALLSIGN_MAX_SIZE) < 0)
        return -1;
    src_out[CALLSIGN_MAX_SIZE - 1] = 0;
    return 0;
}

static int encode_callsign_only_payload(const char *src, uint8_t *out, size_t out_cap)
{
    uint8_t tmp[4096];
    int enc_len;

    if (!src || !out || out_cap == 0)
        return -1;

    char src_upper[CALLSIGN_MAX_SIZE];
    int n = 0;
    for (; src[n] && n < (int)sizeof(src_upper) - 1; n++)
    {
        char c = src[n];
        if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
        src_upper[n] = c;
    }
    src_upper[n] = 0;

    init_model();
    enc_len = arithmetic_encode(src_upper, tmp);
    if (enc_len <= 0)
        return -1;

    /* Same reasoning as encode_callsign_payload: a truncated arithmetic code
     * decodes to a different callsign, so refuse it. */
    if ((size_t)enc_len > out_cap)
        return -1;
    memcpy(out, tmp, (size_t)enc_len);
    return enc_len;
}

static int decode_callsign_only_payload(const uint8_t *in, size_t in_len, char *src_out)
{
    if (!in || !src_out || in_len == 0)
        return -1;

    init_model();
    if (arithmetic_decode((uint8_t *)in, (int)in_len, src_out, CALLSIGN_MAX_SIZE) < 0)
        return -1;
    src_out[CALLSIGN_MAX_SIZE - 1] = 0;
    return 0;
}

static uint8_t connect_ext(uint8_t bw_token, bool tx_mfsk)
{
    return (uint8_t)(bw_token | (ARQ_CONNECT_MINOR << ARQ_CONNECT_EXT_MINOR_SHIFT) |
                     (tx_mfsk ? ARQ_CONNECT_EXT_TXMFSK : 0));
}

bool arq_protocol_connect_crypto(const uint8_t *buf)
{
    if (!buf)
        return false;
    if (buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_ACCEPT_FLAG)
        return (buf[ARQ_ACCEPT_LEVEL_IDX] & ARQ_ACCEPT_CRYPTO_BIT) != 0;
    return (buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CALL_CRYPTO_OFFER) != 0;
}

bool arq_protocol_connect_compress(const uint8_t *buf)
{
    if (!buf)
        return false;
    if (buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_ACCEPT_FLAG)
        return (buf[ARQ_ACCEPT_LEVEL_IDX] & ARQ_ACCEPT_COMPRESS_BIT) != 0;
    /* A CALL: the bit counts only where the callsign does not reach it. */
    if (!(buf[ARQ_CALL_FLAGS_IDX] & ARQ_CALL_COMPRESS_OFFER))
        return false;
    uint8_t enc[ARQ_CONNECT_MAX_ENCODED];
    char caller[CALLSIGN_MAX_SIZE], unused[CALLSIGN_MAX_SIZE];
    if (decode_callsign_payload(buf + ARQ_CONNECT_PAYLOAD_IDX, ARQ_CONNECT_MAX_ENCODED, caller, unused) < 0)
        return false;
    int n = encode_callsign_payload(caller, "", enc, sizeof(enc));
    return n > 0 && ARQ_CONNECT_PAYLOAD_IDX + n <= ARQ_CALL_FLAGS_IDX;
}

static void put_crc16(uint8_t *p, uint16_t crc) { p[0] = (uint8_t)crc; p[1] = (uint8_t)(crc >> 8); }
static uint16_t get_crc16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool arq_protocol_connect_version_ok(const uint8_t *buf, size_t buf_len)
{
    /* Any 2.x minor revision: a later one keeps the layout a 2.0 station
     * reads, or takes another packet type. */
    return buf && buf_len >= ARQ_CONTROL_FRAME_SIZE &&
           frame_header_packet_type(buf[0]) == PACKET_TYPE_ARQ_CALL2;
}

int arq_protocol_connect_minor(const uint8_t *buf)
{
    return (frame_header_extension(buf[0]) & ARQ_CONNECT_EXT_MINOR_MASK) >> ARQ_CONNECT_EXT_MINOR_SHIFT;
}

bool arq_protocol_connect_compatible(const uint8_t *buf)
{
    /* From the lowest minor up to ours, counted round the wrap (the two
     * bits ran out at 3): minor 0 after 3 is newer, not older. */
    unsigned span = (unsigned)(ARQ_CONNECT_MINOR - ARQ_CONNECT_MINOR_MIN) & 3u;
    return ((unsigned)(arq_protocol_connect_minor(buf) - ARQ_CONNECT_MINOR_MIN) & 3u) <= span;
}

static bool connect_tx_mfsk(const uint8_t *buf)
{
    return (frame_header_extension(buf[0]) & ARQ_CONNECT_EXT_TXMFSK) != 0;
}

static int connect_bw_hz(const uint8_t *buf)
{
    return arq_protocol_bw_hz_from_token(frame_header_extension(buf[0]) & ARQ_CONNECT_EXT_BW_MASK);
}

int arq_protocol_build_call(uint8_t *buf, size_t buf_len,
                            uint8_t session_id,
                            const char *caller, const char *called,
                            int bw_hz, bool tx_mfsk, bool compress)
{
    uint8_t encoded[ARQ_CONNECT_MAX_ENCODED];
    if (!buf || !caller || !called || buf_len < ARQ_CONTROL_FRAME_SIZE)
        return -1;
    uint8_t bw_token = arq_protocol_bw_token_from_hz(bw_hz);
    if (bw_token == ARQ_BW_TOKEN_NONE)
        return -1;
    /* [CRC16 of called][caller's callsign, arithmetic-coded] */
    int enc_len = encode_callsign_payload(caller, called, encoded, sizeof(encoded));
    if (enc_len <= 0)
        return -1;
    memset(buf, 0, ARQ_CONTROL_FRAME_SIZE);
    buf[ARQ_CONNECT_SESSION_IDX] = (uint8_t)(session_id & ARQ_CONNECT_SESSION_MASK);
    memcpy(buf + ARQ_CONNECT_PAYLOAD_IDX, encoded, (size_t)enc_len);
    if (compress && ARQ_CONNECT_PAYLOAD_IDX + enc_len <= ARQ_CALL_FLAGS_IDX)
        buf[ARQ_CALL_FLAGS_IDX] = ARQ_CALL_COMPRESS_OFFER;
    write_frame_header(buf, PACKET_TYPE_ARQ_CALL2, connect_ext(bw_token, tx_mfsk));
    return ARQ_CONTROL_FRAME_SIZE;
}

/* An SNR in a byte: dB + 128, rounded, 1..255; 0 is "unknown". */
static uint8_t snr_byte(float db)
{
    if (isnan(db)) return 0;
    long v = lrintf(db) + 128;
    return (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
}

int arq_protocol_build_accept(uint8_t *buf, size_t buf_len,
                              uint8_t session_id,
                              const char *called, const char *caller,
                              int bw_hz, int start_level, bool ctl_deaf,
                              float call_snr_db, uint16_t nonce,
                              bool tx_mfsk, bool crypto, bool compress)
{
    if (!buf || !called || !caller || buf_len < ARQ_CONTROL_FRAME_SIZE ||
        start_level < 0 || start_level > ARQ_ACCEPT_LEVEL_MASK)
        return -1;
    uint8_t bw_token = arq_protocol_bw_token_from_hz(bw_hz);
    if (bw_token == ARQ_BW_TOKEN_NONE)
        return -1;
    memset(buf, 0, ARQ_CONTROL_FRAME_SIZE);
    buf[ARQ_CONNECT_SESSION_IDX] = (uint8_t)((session_id & ARQ_CONNECT_SESSION_MASK) |
                                             ARQ_CONNECT_ACCEPT_FLAG);
    put_crc16(buf + ARQ_CONNECT_PAYLOAD_IDX, arq_protocol_callsign_crc16(caller));
    put_crc16(buf + ARQ_ACCEPT_CALLED_CRC_IDX, arq_protocol_callsign_crc16(called));
    put_crc16(buf + ARQ_ACCEPT_NONCE_IDX, nonce);
    buf[ARQ_ACCEPT_LEVEL_IDX] = (uint8_t)(start_level | (ctl_deaf ? ARQ_ACCEPT_CTL_DEAF_BIT : 0) |
                                          (crypto ? ARQ_ACCEPT_CRYPTO_BIT : 0) |
                                          (compress ? ARQ_ACCEPT_COMPRESS_BIT : 0));
    buf[ARQ_ACCEPT_SNR_IDX] = snr_byte(call_snr_db);
    write_frame_header(buf, PACKET_TYPE_ARQ_CALL2, connect_ext(bw_token, tx_mfsk));
    return ARQ_CONTROL_FRAME_SIZE;
}

bool arq_protocol_connect_dst_matches(const uint8_t *buf, size_t buf_len,
                                      const char *callsign)
{
    if (!buf || !callsign || buf_len < ARQ_CONNECT_PAYLOAD_IDX + 2)
        return false;
    return get_crc16(buf + ARQ_CONNECT_PAYLOAD_IDX) == arq_protocol_callsign_crc16(callsign);
}

int arq_protocol_parse_call(const uint8_t *buf, size_t buf_len,
                            uint8_t *session_id_out, char *caller_out,
                            int *bw_hz_out, bool *tx_mfsk_out)
{
    char unused[CALLSIGN_MAX_SIZE];
    if (!session_id_out || !caller_out || !bw_hz_out || !tx_mfsk_out ||
        !arq_protocol_connect_version_ok(buf, buf_len) ||
        (buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_ACCEPT_FLAG))
        return -1;
    *bw_hz_out = connect_bw_hz(buf);
    if (*bw_hz_out == 0)
        return -1;
    *session_id_out = buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_SESSION_MASK;
    *tx_mfsk_out    = connect_tx_mfsk(buf);
    return decode_callsign_payload(buf + ARQ_CONNECT_PAYLOAD_IDX, ARQ_CONNECT_MAX_ENCODED,
                                   caller_out, unused);
}

int arq_protocol_parse_accept(const uint8_t *buf, size_t buf_len, arq_accept_t *out)
{
    if (!out || !arq_protocol_connect_version_ok(buf, buf_len) ||
        !(buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_ACCEPT_FLAG))
        return -1;
    /* The rung (3 bits), the deaf bit and the encryption and compression
     * answers (arq_protocol_connect_crypto, arq_protocol_connect_compress),
     * the rest of byte 8 and bytes 10-13 zero: a frame that passed its CRC
     * with any of them set is not an ACCEPT.  The start rung is at most 6
     * (rung 7, 64-QAM, is reached only by probing), so 7 here is no ACCEPT. */
    uint8_t lv = buf[ARQ_ACCEPT_LEVEL_IDX];
    if (lv & ~(ARQ_ACCEPT_LEVEL_MASK | ARQ_ACCEPT_CTL_DEAF_BIT | ARQ_ACCEPT_CRYPTO_BIT |
               ARQ_ACCEPT_COMPRESS_BIT) ||
        (lv & ARQ_ACCEPT_LEVEL_MASK) == 7)
        return -1;
    for (int i = ARQ_ACCEPT_SNR_IDX + 1; i < ARQ_CONTROL_FRAME_SIZE; i++)
        if (buf[i])
            return -1;
    memset(out, 0, sizeof(*out));
    out->bw_hz = connect_bw_hz(buf);
    if (out->bw_hz == 0)
        return -1;
    out->session_id  = buf[ARQ_CONNECT_SESSION_IDX] & ARQ_CONNECT_SESSION_MASK;
    out->tx_mfsk     = connect_tx_mfsk(buf);
    out->called_crc  = get_crc16(buf + ARQ_ACCEPT_CALLED_CRC_IDX);
    out->nonce       = get_crc16(buf + ARQ_ACCEPT_NONCE_IDX);
    out->start_level = lv & ARQ_ACCEPT_LEVEL_MASK;
    out->ctl_deaf    = (lv & ARQ_ACCEPT_CTL_DEAF_BIT) != 0;
    out->call_snr_db = buf[ARQ_ACCEPT_SNR_IDX] ? (float)buf[ARQ_ACCEPT_SNR_IDX] - 128.0f : NAN;
    return 0;
}

int arq_protocol_build_cq(uint8_t *buf, size_t buf_len,
                           const char *src, int bw_hz)
{
    int enc_len;
    uint8_t bw_token;

    if (!buf || !src || buf_len < ARQ_CONTROL_FRAME_SIZE)
        return -1;

    bw_token = arq_protocol_bw_token_from_hz(bw_hz);
    if (bw_token == ARQ_BW_TOKEN_NONE)
        return -1;

    memset(buf, 0, ARQ_CONTROL_FRAME_SIZE);
    enc_len = encode_callsign_only_payload(src,
                                           buf + ARQ_CQ_PAYLOAD_IDX,
                                           ARQ_CQ_SRC_MAX_ENCODED);
    if (enc_len <= 0)
        return -1;

    write_frame_header(buf, PACKET_TYPE_ARQ_CQ, bw_token);
    return ARQ_CONTROL_FRAME_SIZE;
}

int arq_protocol_parse_cq(const uint8_t *buf, size_t buf_len,
                           char *src_out, int *bw_hz_out)
{
    if (!buf || !src_out || !bw_hz_out || buf_len < ARQ_CONTROL_FRAME_SIZE)
        return -1;

    *bw_hz_out = arq_protocol_bw_hz_from_token(frame_header_extension(buf[0]));
    if (*bw_hz_out == 0)
        return -1;

    return decode_callsign_only_payload(buf + ARQ_CQ_PAYLOAD_IDX,
                                        ARQ_CQ_SRC_MAX_ENCODED,
                                        src_out);
}

/* A connect frame decoded on the control mode has just shown that mode gets
 * through, and DATAC15's cliff is a dB above where DATAC16 decodes, so the
 * line for it is the carousel's own (#711): one lower, the carousel's first
 * reading undid the connect's decision between the two. */
float arq_protocol_connect_deaf_db(int mode, bool *overridden)
{
    if (overridden) *overridden = false;
    if (!ARQ_MODE_IS_CONTROL(mode))
        return ARQ_SNR_MIN_DATAC15_DB;
    const char *env = getenv("MERCURY_CONNECT_DEAF_DB");
    if (env && *env)
    {
        char *end = NULL;
        float v = strtof(env, &end);
        if (end != env && *end == '\0' && v >= -10.0f && v < ARQ_SNR_CTL_DEAF_OFF_DB)
        {
            if (overridden) *overridden = true;
            return v;
        }
    }
    return ARQ_SNR_CTL_DEAF_ON_DB;
}
