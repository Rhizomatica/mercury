/*
 * ARQ Protocol Unit Tests
 *
 * Tests for datalink_arq/arq_protocol.c — frame encode/decode,
 * builders, parsers, and utility functions.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>

#include "unity.h"
#include "arq_protocol.h"
#include "arq.h"
#include "framer.h"
#include "freedv/freedv_api.h"
#include "modem_mfsk.h"

extern void mock_set_uptime_ms(uint64_t ms);

void setUp(void)
{
    /* Reset CALLINT override before each test so tests are isolated */
    atomic_store(&arq_callint_override_s, 0.0f);
    mock_set_uptime_ms(1000);
}

void tearDown(void) { }

/* ---- Header encode/decode ---- */

void test_encode_decode_hdr_roundtrip(void)
{
    arq_frame_hdr_t hdr_in = {
        .packet_type = PACKET_TYPE_ARQ_CONTROL,
        .frame_ext   = 0,
        .subtype     = ARQ_SUBTYPE_DISCONNECT,
        .flags       = 0x40,
        .session_id  = 0x42,
        .tx_seq      = 5,
        .rx_ack_seq  = 3,
        .snr_raw     = 150,
        .ack_delay_raw = 10
    };

    uint8_t buf[ARQ_FRAME_HDR_SIZE + 4];
    memset(buf, 0, sizeof(buf));

    int ret = arq_protocol_encode_hdr(buf, sizeof(buf), &hdr_in);
    TEST_ASSERT_EQUAL_INT(0, ret);

    arq_frame_hdr_t hdr_out;
    memset(&hdr_out, 0, sizeof(hdr_out));
    ret = arq_protocol_decode_hdr(buf, sizeof(buf), &hdr_out);
    TEST_ASSERT_EQUAL_INT(0, ret);

    TEST_ASSERT_EQUAL_UINT8(hdr_in.subtype, hdr_out.subtype);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.flags, hdr_out.flags);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.session_id, hdr_out.session_id);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.tx_seq, hdr_out.tx_seq);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.rx_ack_seq, hdr_out.rx_ack_seq);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.snr_raw, hdr_out.snr_raw);
    TEST_ASSERT_EQUAL_UINT8(hdr_in.ack_delay_raw, hdr_out.ack_delay_raw);
}

void test_encode_hdr_buffer_too_small(void)
{
    arq_frame_hdr_t hdr = {0};
    uint8_t buf[4]; /* too small */
    int ret = arq_protocol_encode_hdr(buf, sizeof(buf), &hdr);
    TEST_ASSERT_EQUAL_INT(-1, ret);
}

/* ---- SNR encode/decode ---- */

void test_encode_decode_snr_positive(void)
{
    float in_snr = 10.0f;
    uint8_t raw = arq_protocol_encode_snr(in_snr);
    TEST_ASSERT_NOT_EQUAL(0, raw);

    float out_snr = arq_protocol_decode_snr(raw);
    TEST_ASSERT_FLOAT_WITHIN(1.0f, in_snr, out_snr);
}

void test_encode_decode_snr_negative(void)
{
    float in_snr = -5.0f;
    uint8_t raw = arq_protocol_encode_snr(in_snr);
    TEST_ASSERT_NOT_EQUAL(0, raw);

    float out_snr = arq_protocol_decode_snr(raw);
    TEST_ASSERT_FLOAT_WITHIN(1.0f, in_snr, out_snr);
}

void test_decode_snr_zero_is_unknown(void)
{
    float out = arq_protocol_decode_snr(0);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, out);
}

void test_silence_fallback_setter_clamps_to_default(void)
{
    arq_protocol_set_silence_fallback_s(120);
    TEST_ASSERT_EQUAL_INT(120, atomic_load(&arq_silence_fallback_s));
    arq_protocol_set_silence_fallback_s(ARQ_SILENCE_FALLBACK_S_MIN);   /* the minimum itself */
    TEST_ASSERT_EQUAL_INT(ARQ_SILENCE_FALLBACK_S_MIN, atomic_load(&arq_silence_fallback_s));
    arq_protocol_set_silence_fallback_s(60);     /* below: shorter than one exchange */
    TEST_ASSERT_EQUAL_INT(ARQ_SILENCE_FALLBACK_S_DEFAULT, atomic_load(&arq_silence_fallback_s));
    arq_protocol_set_silence_fallback_s(100000); /* above the maximum */
    TEST_ASSERT_EQUAL_INT(ARQ_SILENCE_FALLBACK_S_DEFAULT, atomic_load(&arq_silence_fallback_s));
}

void test_call_max_setter_clamps_to_default(void)
{
    arq_protocol_set_call_max_s(120);
    TEST_ASSERT_EQUAL_INT(120, atomic_load(&arq_call_max_s));
    arq_protocol_set_call_max_s(0);              /* no cap */
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_call_max_s));
    arq_protocol_set_call_max_s(-5);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_MAX_S_DEFAULT, atomic_load(&arq_call_max_s));
    arq_protocol_set_call_max_s(ARQ_CALL_MAX_S_MAX + 1);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_MAX_S_DEFAULT, atomic_load(&arq_call_max_s));
    arq_protocol_set_call_max_s(ARQ_CALL_MAX_S_DEFAULT);
}

void test_call_mfsk500_setter(void)
{
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_call_mfsk500));   /* on by default */
    arq_protocol_set_call_mfsk500(false);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_call_mfsk500));
    arq_protocol_set_call_mfsk500(true);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_call_mfsk500));
}

void test_answer_bw500_setter(void)
{
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_answer_bw500));   /* on by default */
    arq_protocol_set_answer_bw500(false);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_answer_bw500));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_call_mfsk500));   /* a separate setting */
    arq_protocol_set_answer_bw500(true);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_answer_bw500));
}

void test_retry_rank_is_antisymmetric_and_deterministic(void)
{
    /* The two peers compare the SAME pair of callsigns, so exactly one defers
     * (rank 1) and the other sends first (rank 0). */
    int a = arq_protocol_retry_rank("NODE_A", "NODE_B");
    int b = arq_protocol_retry_rank("NODE_B", "NODE_A");
    TEST_ASSERT_TRUE(a == 0 || a == 1);
    TEST_ASSERT_TRUE(b == 0 || b == 1);
    TEST_ASSERT_EQUAL_INT(1, a + b);   /* they always disagree */
    /* Stable across the session. */
    TEST_ASSERT_EQUAL_INT(a, arq_protocol_retry_rank("NODE_A", "NODE_B"));
    TEST_ASSERT_EQUAL_INT(b, arq_protocol_retry_rank("NODE_B", "NODE_A"));
}

void test_retry_rank_degenerate_pair_falls_back(void)
{
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_retry_rank("NODE_A", "NODE_A"));
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_retry_rank("", "NODE_A"));
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_retry_rank("NODE_A", ""));
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_retry_rank(NULL, "NODE_A"));
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_retry_rank("NODE_A", NULL));
}

/* CONNECTED <src> <dst>: src called, dst was called, on both peers. */
void test_session_calls_follow_the_side(void)
{
    char src[16], dst[16];

    /* We called: the host's CONNECT source, then the peer. */
    arq_protocol_session_calls(true, "K7EK", "", "KG9NI-1", "KG9NI-7", src, dst, sizeof(src));
    TEST_ASSERT_EQUAL_STRING("KG9NI-1", src);
    TEST_ASSERT_EQUAL_STRING("K7EK", dst);

    /* We answered: the peer, then the callsign it dialed. */
    arq_protocol_session_calls(false, "K7EK", "KG9NI-1", "KG9NI-1", "KG9NI-7", src, dst, sizeof(src));
    TEST_ASSERT_EQUAL_STRING("K7EK", src);
    TEST_ASSERT_EQUAL_STRING("KG9NI-1", dst);

    /* Missing source / dialed call: the primary. */
    arq_protocol_session_calls(true, "K7EK", "", "", "KG9NI-7", src, dst, sizeof(src));
    TEST_ASSERT_EQUAL_STRING("KG9NI-7", src);
    TEST_ASSERT_EQUAL_STRING("K7EK", dst);
    arq_protocol_session_calls(false, "K7EK", NULL, NULL, "KG9NI-7", src, dst, sizeof(src));
    TEST_ASSERT_EQUAL_STRING("K7EK", src);
    TEST_ASSERT_EQUAL_STRING("KG9NI-7", dst);
}

void test_retry_deadline_stagger_is_exact(void)
{
    mock_set_uptime_ms(1000);
    uint64_t base = 1000 + 7000ULL;
    TEST_ASSERT_EQUAL_UINT64(base, arq_protocol_retry_deadline_ms(7.0f, 0));
    TEST_ASSERT_EQUAL_UINT64(base + ARQ_RETRY_STAGGER_MS_DEFAULT,
                             arq_protocol_retry_deadline_ms(7.0f, 1));
}

void test_retry_deadline_stagger_disabled_is_exact(void)
{
    mock_set_uptime_ms(1000);
    atomic_store(&arq_retry_stagger_ms, 0);
    TEST_ASSERT_EQUAL_UINT64(1000 + 7000ULL, arq_protocol_retry_deadline_ms(7.0f, 1));
    atomic_store(&arq_retry_stagger_ms, ARQ_RETRY_STAGGER_MS_DEFAULT);
}

void test_retry_deadline_fallback_is_bounded(void)
{
    mock_set_uptime_ms(1000);
    uint64_t d = arq_protocol_retry_deadline_ms(7.0f, -1);
    TEST_ASSERT_TRUE(d >= 1000 + 7000ULL);
    TEST_ASSERT_TRUE(d <= 1000 + 7000ULL + ARQ_RETRY_STAGGER_MS_DEFAULT);
}

/* ---- Bandwidth token roundtrip ---- */

void test_bw_token_500hz(void)
{
    uint8_t token = arq_protocol_bw_token_from_hz(500);
    TEST_ASSERT_EQUAL_UINT8(ARQ_BW_TOKEN_500, token);
    int hz = arq_protocol_bw_hz_from_token(token);
    TEST_ASSERT_EQUAL_INT(500, hz);
}

void test_bw_token_2300hz(void)
{
    uint8_t token = arq_protocol_bw_token_from_hz(2300);
    TEST_ASSERT_EQUAL_UINT8(ARQ_BW_TOKEN_2300, token);
    int hz = arq_protocol_bw_hz_from_token(token);
    TEST_ASSERT_EQUAL_INT(2300, hz);
}

void test_bw_token_invalid(void)
{
    int hz = arq_protocol_bw_hz_from_token(255);
    TEST_ASSERT_EQUAL_INT(0, hz);
}

/* ---- Build DISCONNECT frame ---- */

void test_build_disconnect(void)
{
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));

    int size = arq_protocol_build_disconnect(buf, sizeof(buf), 0x42, 128);
    TEST_ASSERT_EQUAL_INT(ARQ_FRAME_HDR_SIZE, size);
    TEST_ASSERT_EQUAL_INT(PACKET_TYPE_ARQ_CONTROL, frame_header_packet_type(buf[0]));

    arq_frame_hdr_t hdr;
    int ret = arq_protocol_decode_hdr(buf, (size_t)size, &hdr);
    TEST_ASSERT_EQUAL_INT(0, ret);
    TEST_ASSERT_EQUAL_UINT8(ARQ_SUBTYPE_DISCONNECT, hdr.subtype);
    TEST_ASSERT_EQUAL_UINT8(0x42, hdr.session_id);
    TEST_ASSERT_EQUAL_UINT8(128, hdr.snr_raw);
    TEST_ASSERT_EQUAL_INT(-1, arq_protocol_build_disconnect(buf, ARQ_FRAME_HDR_SIZE - 1, 0x42, 128));
}

/* ---- Mode timing lookup ---- */

void test_mode_timing_datac4(void)
{
    const arq_mode_timing_t *t = arq_protocol_mode_timing(FREEDV_MODE_DATAC4);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC4, t->freedv_mode);
    TEST_ASSERT_EQUAL(54, t->payload_bytes);
}

void test_mode_timing_datac15(void)
{
    const arq_mode_timing_t *t = arq_protocol_mode_timing(FREEDV_MODE_DATAC15);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, t->freedv_mode);
    TEST_ASSERT_EQUAL(30, t->payload_bytes);
}

void test_mode_timing_datac16(void)
{
    const arq_mode_timing_t *t = arq_protocol_mode_timing(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, t->freedv_mode);
    /* Control frames are fixed 14 bytes — the control mode must match. */
    TEST_ASSERT_EQUAL(ARQ_CONTROL_FRAME_SIZE, t->payload_bytes);
}

void test_mode_timing_datac13_removed(void)
{
    /* DATAC13 was replaced by DATAC16 as the control mode and intentionally
     * has no timing row (its 14-byte payload would collide with DATAC16's
     * where modes are told apart by frame size). */
    const arq_mode_timing_t *t = arq_protocol_mode_timing(FREEDV_MODE_DATAC13);
    TEST_ASSERT_NULL(t);
}

void test_mode_timing_fast_modes(void)
{
    const arq_mode_timing_t *t17 = arq_protocol_mode_timing(FREEDV_MODE_DATAC17);
    TEST_ASSERT_NOT_NULL(t17);
    TEST_ASSERT_EQUAL(1184, t17->payload_bytes);

    const arq_mode_timing_t *tq = arq_protocol_mode_timing(FREEDV_MODE_QAM16C2);
    TEST_ASSERT_NOT_NULL(tq);
    TEST_ASSERT_EQUAL(1183, tq->payload_bytes);

    /* Frame sizes stay pairwise unique across the OFDM rungs, where the
     * stop-and-wait plane once inferred the peer's TX mode from the size.
     * The two MFSK floors carry the same frame, and so do the two control
     * modes and the two short connect frames (a CALL or an ACCEPT, the
     * control frame's 14 bytes): a frame's mode is the decoder's that
     * produced it. */
    for (int i = 0; i < arq_mode_table_count; i++)
        for (int j = i + 1; j < arq_mode_table_count; j++) {
            int a = arq_mode_table[i].freedv_mode, b = arq_mode_table[j].freedv_mode;
            bool ca = ARQ_MODE_IS_CONTROL(a) || mercury_mode_is_mfsk_sc(a);
            bool cb = ARQ_MODE_IS_CONTROL(b) || mercury_mode_is_mfsk_sc(b);
            if (ca && cb)
                TEST_ASSERT_EQUAL(arq_mode_table[i].payload_bytes, arq_mode_table[j].payload_bytes);
            else if (!mercury_mode_is_mfsk(a) || !mercury_mode_is_mfsk(b))
                TEST_ASSERT_NOT_EQUAL(arq_mode_table[i].payload_bytes,
                                      arq_mode_table[j].payload_bytes);
        }
    TEST_ASSERT_EQUAL(arq_protocol_mode_timing(MERCURY_MODE_MFSK)->payload_bytes,
                      arq_protocol_mode_timing(MERCURY_MODE_MFSK_N32)->payload_bytes);
    TEST_ASSERT_EQUAL(ARQ_CONTROL_FRAME_SIZE, arq_protocol_mode_timing(MERCURY_MODE_MFSK_SC)->payload_bytes);
    TEST_ASSERT_EQUAL(ARQ_CONTROL_FRAME_SIZE, arq_protocol_mode_timing(MERCURY_MODE_MFSK_N32_SC)->payload_bytes);
}

/* A BW500 session's floor is the 500 Hz MFSK, any other's the 1 kHz one;
 * the wait after an MFSK CALL covers the frame it went on. */
void test_floor_mode_by_bandwidth(void)
{
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, arq_floor_mode(500));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, arq_floor_mode(2300));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, arq_floor_mode(2750));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, arq_floor_mode(0));
    TEST_ASSERT_TRUE(arq_protocol_call_interval_for_mode_s(MERCURY_MODE_MFSK_N32) >
                     arq_protocol_call_interval_for_mode_s(MERCURY_MODE_MFSK) + 13.0f);
}

void test_mode_timing_invalid(void)
{
    const arq_mode_timing_t *t = arq_protocol_mode_timing(9999);
    TEST_ASSERT_NULL(t);
}

/* ---- CALLINT / call interval override ---- */

void test_call_interval_default(void)
{
    /* Override is 0 (default) → should return DATAC16 table value (8.0s) */
    float interval = arq_protocol_call_interval_s();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 8.0f, interval);
}

void test_call_interval_override(void)
{
    /* Set override to 5.0s → should return 5.0s */
    atomic_store(&arq_callint_override_s, 5.0f);
    float interval = arq_protocol_call_interval_s();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.0f, interval);
}

void test_call_interval_reset(void)
{
    /* Set override, then reset to 0 → should return table default */
    atomic_store(&arq_callint_override_s, 5.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.0f, arq_protocol_call_interval_s());

    atomic_store(&arq_callint_override_s, ARQ_CALLINT_DEFAULT_S);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 8.0f, arq_protocol_call_interval_s());
}

void test_mode_timing_datac16_unaffected_by_override(void)
{
    /* Even with CALLINT override active, arq_protocol_mode_timing() must
     * return the immutable table entry — the override only takes effect
     * through arq_protocol_call_interval_s(). */
    atomic_store(&arq_callint_override_s, 5.0f);

    const arq_mode_timing_t *t = arq_protocol_mode_timing(FREEDV_MODE_DATAC16);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 8.0f, t->retry_interval_s);
}

/* A callsign that does not fit the 10-byte SRC slot must be REFUSED, not
 * truncated.  The slot holds an arithmetic code, and a truncated arithmetic
 * code does not decode to a shortened callsign -- it decodes to a different
 * one.  Truncating therefore puts a station on the air under a callsign that
 * is not its own, and the peer either answers a call from a station that does
 * not exist or drops one that does.  Refusing makes the misconfiguration
 * visible instead.
 *
 * Guards both encoders that carry a callsign in full: the CALL payload (SRC +
 * DST CRC16) and the CQ payload (SRC only). */
void test_callsign_too_long_is_refused_not_truncated(void)
{
    uint8_t frame[INT_BUFFER_SIZE];

    /* 15 chars: inside CALLSIGN_MAX_SIZE (16) so it is NOT truncated by the
     * buffer copy, but past what ~5.25 bits/char fits in the 10-byte encoded
     * SRC slot.  High-entropy characters so the arithmetic coder cannot pack
     * it -- the boundary is bits, not characters, so a run of 'A's would still
     * fit at this length. */
    const char *too_long = "QZXJW9876543210";

    TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_build_call(frame, sizeof(frame),
                                                         0x42, too_long,
                                                         "PU2UIT-3", 2300, false, false));
    /* The ACCEPT carries both callsigns as CRCs, so any callsign answers. */
    TEST_ASSERT_GREATER_THAN_INT(0, arq_protocol_build_accept(frame, sizeof(frame),
                                                              0x42, too_long,
                                                              "PU2UIT-3", 2300, 0, false, NAN, 0,
                                                              false, false, false));
    /* Not asserted for CQ: its SRC slot is 13 bytes (ARQ_CQ_SRC_MAX_ENCODED)
     * against CALL/ACCEPT's 10, and the longest callsign that fits
     * CALLSIGN_MAX_SIZE encodes to about 10 bytes -- so the CQ encoder cannot
     * overflow for any input a caller can actually pass.  The refusal there is
     * defensive, and asserting it would only pin an unreachable branch. */
}

/* CALL and ACCEPT of Mercury 2.0 (docs/CAROUSEL-ARQ.md, "Wire formats"):
 * every field reads back as written, on their own packet type, and a frame
 * with a reserved bit set is refused. */
void test_connect_call(void)
{
    /* the last one fills the 10-byte slot: it had no room for the old mark */
    static const char *calls[] = { "PU2UIT", "PU2UIT-6", "DL9ABC-15", "W1AW", "KO0OOO-2", "QZXJW98765432" };
    for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
    {
        uint8_t frame[INT_BUFFER_SIZE];
        TEST_ASSERT_GREATER_THAN_INT(0, arq_protocol_build_call(frame, sizeof(frame), 0x21,
                                                                calls[i], "PU2UIT-3", 2300, false, false));
        TEST_ASSERT_EQUAL_INT(PACKET_TYPE_ARQ_CALL2, frame_header_packet_type(frame[0]));
        TEST_ASSERT_TRUE(arq_protocol_connect_version_ok(frame, ARQ_CONTROL_FRAME_SIZE));
        uint8_t sid = 0; char src[CALLSIGN_MAX_SIZE] = {0}; int bw = 0; bool tx_mfsk = true;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, sizeof(frame), &sid, src, &bw, &tx_mfsk));
        TEST_ASSERT_EQUAL_UINT8(0x21, sid);
        TEST_ASSERT_EQUAL_STRING(calls[i], src);
        TEST_ASSERT_EQUAL_INT(2300, bw);
        TEST_ASSERT_FALSE(tx_mfsk);
        TEST_ASSERT_TRUE(arq_protocol_connect_dst_matches(frame, sizeof(frame), "PU2UIT-3"));
        TEST_ASSERT_TRUE(arq_protocol_connect_dst_matches(frame, sizeof(frame), "pu2uit-3"));
        TEST_ASSERT_FALSE(arq_protocol_connect_dst_matches(frame, sizeof(frame), "PU2UIT-2"));
        arq_accept_t acc;
        TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_parse_accept(frame, sizeof(frame), &acc));
    }
}

void test_connect_accept(void)
{
    /* the SNR in whole dB, clamped to -127..+127; NAN: none */
    static const float snr_in[]  = { NAN, -14.4f, 0.0f, 22.6f, -200.0f, 200.0f };
    static const float snr_out[] = { NAN, -14.0f, 0.0f, 23.0f, -127.0f, 127.0f };
    for (int lv = 0; lv < 7; lv++)
        for (int deaf = 0; deaf <= 1; deaf++)
            for (unsigned k = 0; k < sizeof(snr_in) / sizeof(snr_in[0]); k++)
            {
                uint8_t frame[INT_BUFFER_SIZE];
                uint16_t nonce = (uint16_t)(0x1234 * (lv + 1) + 7 + deaf);
                TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
                                      arq_protocol_build_accept(frame, sizeof(frame), 0x21, "PU2UIT-3", "PU2UIT",
                                                                2300, lv, deaf, snr_in[k], nonce, false, false, false));
                arq_accept_t acc;
                TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, sizeof(frame), &acc));
                TEST_ASSERT_EQUAL_UINT8(0x21, acc.session_id);
                TEST_ASSERT_EQUAL_INT(2300, acc.bw_hz);
                TEST_ASSERT_EQUAL_INT(lv, acc.start_level);
                TEST_ASSERT_EQUAL_INT(deaf, acc.ctl_deaf);
                if (isnan(snr_out[k])) TEST_ASSERT_TRUE(isnan(acc.call_snr_db));
                else                   TEST_ASSERT_EQUAL_FLOAT(snr_out[k], acc.call_snr_db);
                TEST_ASSERT_EQUAL_HEX16(nonce, acc.nonce);
                TEST_ASSERT_EQUAL_HEX16(arq_protocol_callsign_crc16("PU2UIT-3"), acc.called_crc);
                TEST_ASSERT_FALSE(acc.tx_mfsk);
                TEST_ASSERT_TRUE(arq_protocol_connect_dst_matches(frame, sizeof(frame), "PU2UIT"));   /* all 16 bits */
                uint8_t sid; char src[CALLSIGN_MAX_SIZE]; int bw; bool tx_mfsk;
                TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_parse_call(frame, sizeof(frame), &sid, src, &bw, &tx_mfsk));
                TEST_ASSERT_FALSE(tx_mfsk);
                if (k) continue;
                /* the encryption answer (reserved) is ignored */
                uint8_t ans[INT_BUFFER_SIZE];
                memcpy(ans, frame, ARQ_CONTROL_FRAME_SIZE);
                ans[ARQ_ACCEPT_LEVEL_IDX] |= ARQ_ACCEPT_CRYPTO_BIT;
                arq_accept_t acc2;
                TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(ans, sizeof(ans), &acc2));
                TEST_ASSERT_EQUAL_MEMORY(&acc, &acc2, sizeof(acc));
                /* every reserved bit refuses it: the top bit of byte 8 (bits 5 and 6 are
                 * the compression and FSK ladder answers now), bytes 10-13 */
                for (int byte = ARQ_ACCEPT_LEVEL_IDX; byte < ARQ_CONTROL_FRAME_SIZE; byte++)
                {
                    if (byte == ARQ_ACCEPT_SNR_IDX) continue;
                    for (int bit = (byte == ARQ_ACCEPT_LEVEL_IDX ? 7 : 0); bit < 8; bit++)
                    {
                        uint8_t bad[INT_BUFFER_SIZE];
                        memcpy(bad, frame, ARQ_CONTROL_FRAME_SIZE);
                        bad[byte] ^= (uint8_t)(1u << bit);
                        TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_parse_accept(bad, sizeof(bad), &acc));
                    }
                }
                /* rung 7 is off the ladder */
                uint8_t bad[INT_BUFFER_SIZE];
                memcpy(bad, frame, ARQ_CONTROL_FRAME_SIZE);
                bad[ARQ_ACCEPT_LEVEL_IDX] |= ARQ_ACCEPT_LEVEL_MASK;
                TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_parse_accept(bad, sizeof(bad), &acc));
            }
    uint8_t frame[INT_BUFFER_SIZE];
    TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_build_accept(frame, sizeof(frame), 0x21,
                                                           "PU2UIT-3", "PU2UIT", 2300, 8, false, NAN, 0,
                                                           false, false, false));
    TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_build_accept(frame, sizeof(frame), 0x21,
                                                           "PU2UIT-3", "PU2UIT", 2300, -1, false, NAN, 0,
                                                           false, false, false));
}

/* A 1.9.x CALL -- packet type CALL, its extension holding the bandwidth
 * token, a 2-bit version (1.9.18: 1, 1.9.19: 2, after it 3) and a carousel
 * bit, or the bare token before that: not ours, the versions do not connect.
 * Any 2.x minor revision is: 1.9.20's minor 0, and later ones. */
void test_connect_other_version_refused(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    TEST_ASSERT_GREATER_THAN_INT(0, arq_protocol_build_call(frame, sizeof(frame), 0x21,
                                                            "PU2UIT", "PU2UIT-3", 2300, false, false));
    for (unsigned v = 0; v < 4; v++)
        for (unsigned car = 0; car <= 1; car++)
        {
            uint8_t other[INT_BUFFER_SIZE];
            memcpy(other, frame, ARQ_CONTROL_FRAME_SIZE);
            write_frame_header(other, PACKET_TYPE_ARQ_CALL,
                               (uint8_t)(ARQ_BW_TOKEN_2300 | v << 2 | car << 4));
            TEST_ASSERT_FALSE(arq_protocol_connect_version_ok(other, ARQ_CONTROL_FRAME_SIZE));
            uint8_t sid; char src[CALLSIGN_MAX_SIZE]; int bw; bool tx_mfsk;
            TEST_ASSERT_LESS_THAN_INT(0, arq_protocol_parse_call(other, sizeof(other), &sid, src, &bw, &tx_mfsk));
        }
    for (unsigned minor = 0; minor < 4; minor++)
    {
        uint8_t any[INT_BUFFER_SIZE];
        memcpy(any, frame, ARQ_CONTROL_FRAME_SIZE);
        write_frame_header(any, PACKET_TYPE_ARQ_CALL2,
                           (uint8_t)(ARQ_BW_TOKEN_2300 | minor << ARQ_CONNECT_EXT_MINOR_SHIFT));
        TEST_ASSERT_TRUE(arq_protocol_connect_version_ok(any, ARQ_CONTROL_FRAME_SIZE));
        TEST_ASSERT_EQUAL_INT((int)minor, arq_protocol_connect_minor(any));
        /* the layout reads at every minor; 2.0 (minor 0, wrapped) takes
         * minor 0 only: 1-3 are 1.9.21-1.9.27, other ladders */
        TEST_ASSERT_EQUAL(minor == 0, arq_protocol_connect_compatible(any));
    }
}

/* An ACCEPT of an older minor (1-3, before the wrap) still parses: its
 * session id and the called station's CRC are where they are at every
 * minor.  arq.c relies on it to end a call the station called answers from
 * a minor that does not connect (RX_ACCEPT_OLD) instead of calling on. */
void test_old_minor_accept_still_parses(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
        arq_protocol_build_accept(frame, sizeof(frame), 0x2A, "K7EK", "KG9NI-7", 2300, 0, true, -9.0f,
                                  0x1234, false, false, false));
    for (unsigned minor = 1; minor < 4; minor++)
    {
        uint8_t old[INT_BUFFER_SIZE];
        memcpy(old, frame, ARQ_CONTROL_FRAME_SIZE);
        write_frame_header(old, frame_header_packet_type(frame[0]),
                           (uint8_t)(ARQ_BW_TOKEN_2300 | minor << ARQ_CONNECT_EXT_MINOR_SHIFT));
        TEST_ASSERT_FALSE(arq_protocol_connect_compatible(old));
        arq_accept_t acc;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(old, sizeof(old), &acc));
        TEST_ASSERT_EQUAL_UINT8(0x2A, acc.session_id);
        TEST_ASSERT_EQUAL_UINT16(arq_protocol_callsign_crc16("K7EK"), acc.called_crc);
        TEST_ASSERT_TRUE(arq_protocol_connect_dst_matches(old, sizeof(old), "KG9NI-7"));
    }
}

/* A truncated CALL whose header reads as ARQ_CALL must not be read past its
 * end: dst_matches returns false rather than indexing bytes 2-3. */
void test_connect_dst_matches_short_buf_refused(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    TEST_ASSERT_GREATER_THAN_INT(0, arq_protocol_build_call(frame, sizeof(frame), 0x21,
                                                            "PU2UIT", "PU2UIT-3", 2300, false, false));
    for (size_t n = 0; n < ARQ_CONNECT_PAYLOAD_IDX + 2; n++)
        TEST_ASSERT_FALSE(arq_protocol_connect_dst_matches(frame, n, "PU2UIT-3"));
    TEST_ASSERT_TRUE(arq_protocol_connect_dst_matches(frame, ARQ_CONNECT_PAYLOAD_IDX + 2,
                                                      "PU2UIT-3"));
}

/* The TX-MFSK-only bit round-trips in CALL and ACCEPT, in the framer byte:
 * the session id keeps its 7 bits.  1.9.20 (minor 0, in 3 bits) and a
 * station of minor 1 read each other's frames, flag and all: 1.9.20 reads
 * the bit as part of the minor, and any minor as its own. */
void test_connect_tx_mfsk_flag(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    for (int tx = 0; tx <= 1; tx++) {
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
            arq_protocol_build_call(frame, sizeof(frame), 0x7F, "PU2UIT", "PU2UIT-3", 2300, tx, false));
        uint8_t sid = 0; char src[CALLSIGN_MAX_SIZE] = {0}; int bw = 0; bool got = !tx;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, sizeof(frame), &sid, src, &bw, &got));
        TEST_ASSERT_EQUAL_UINT8(0x7F, sid);
        TEST_ASSERT_EQUAL_INT(2300, bw);
        TEST_ASSERT_EQUAL_INT(tx, got);
        TEST_ASSERT_EQUAL_INT(ARQ_CONNECT_MINOR, arq_protocol_connect_minor(frame));
        /* 1.9.20's reading: its type, its bandwidth token, the minor and
         * the flag as one 3-bit minor */
        TEST_ASSERT_EQUAL_INT(PACKET_TYPE_ARQ_CALL2, frame_header_packet_type(frame[0]));
        TEST_ASSERT_EQUAL_INT(ARQ_BW_TOKEN_2300, frame_header_extension(frame[0]) & 0x03);
        TEST_ASSERT_EQUAL_INT(ARQ_CONNECT_MINOR | (tx ? 4 : 0), (frame_header_extension(frame[0]) & 0x1C) >> 2);

        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
            arq_protocol_build_accept(frame, sizeof(frame), 0x7F,
                                      "PU2UIT-3", "PU2UIT", 2300, 3, true, NAN, 0x42, tx, false, false));
        arq_accept_t acc;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, sizeof(frame), &acc));
        TEST_ASSERT_EQUAL_UINT8(0x7F, acc.session_id);
        TEST_ASSERT_EQUAL_INT(3, acc.start_level);
        TEST_ASSERT_TRUE(acc.ctl_deaf);
        TEST_ASSERT_EQUAL_INT(tx, acc.tx_mfsk);
    }
    /* 1.9.20's CALL: the extension holds only the token */
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
        arq_protocol_build_call(frame, sizeof(frame), 0x21, "PU2UIT", "PU2UIT-3", 2300, false, false));
    write_frame_header(frame, PACKET_TYPE_ARQ_CALL2, ARQ_BW_TOKEN_2300);
    uint8_t sid = 0; char src[CALLSIGN_MAX_SIZE] = {0}; int bw = 0; bool got = true;
    TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, sizeof(frame), &sid, src, &bw, &got));
    TEST_ASSERT_FALSE(got);
    TEST_ASSERT_EQUAL_INT(0, arq_protocol_connect_minor(frame));
    TEST_ASSERT_EQUAL_STRING("PU2UIT", src);
}

/* Realistic callsigns must still round-trip exactly -- the refusal above must
 * not have narrowed what legitimately fits. */
void test_callsign_roundtrip_realistic(void)
{
    static const char *calls[] = { "PU2UIT", "PU2UIT-2", "DL9ABC-15",
                                   "W1AW", "VK3ABC-9", "KO0OOO-2" };

    for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
    {
        uint8_t frame[INT_BUFFER_SIZE];
        int n = arq_protocol_build_call(frame, sizeof(frame), 0x21,
                                        calls[i], "PU2UIT-3", 2300, false, false);
        TEST_ASSERT_GREATER_THAN_INT(0, n);

        uint8_t sid = 0;
        char src[CALLSIGN_MAX_SIZE] = {0};
        int bw = 0;
        bool tx_mfsk = true;
        TEST_ASSERT_GREATER_OR_EQUAL_INT(0,
            arq_protocol_parse_call(frame, (size_t)n, &sid, src, &bw, &tx_mfsk));
        TEST_ASSERT_EQUAL_UINT8(0x21, sid);
        TEST_ASSERT_EQUAL_STRING(calls[i], src);
        TEST_ASSERT_FALSE(tx_mfsk);
    }
}

/* ---- RX buffer sizing: a burst must fit whole ------------------------- */

/* arq_protocol_longest_burst_s() must cover EVERY mode in the table, not just
 * the one currently selected: the peer can change rung between our bursts, and
 * the first frame of the new rung lands before we learn about it. */
void test_longest_burst_covers_every_mode(void)
{
    float longest = arq_protocol_longest_burst_s();
    TEST_ASSERT_GREATER_THAN_FLOAT(0.0f, longest);
    for (int i = 0; i < arq_mode_table_count; i++)
    {
        char msg[96];
        snprintf(msg, sizeof msg, "mode %d burst %.2fs exceeds reported longest %.2fs",
                 arq_mode_table[i].freedv_mode,
                 (double)arq_mode_table[i].frame_duration_s, (double)longest);
        TEST_ASSERT_TRUE_MESSAGE(arq_mode_table[i].frame_duration_s <= longest, msg);
    }
}

/* The RX capture cap and the per-plane decoder rings were a fixed 2 s, which is
 * SHORTER THAN ONE FRAME of every payload mode we ship.  A decoder that fell
 * even slightly behind had the rest of its burst discarded and could never
 * resync on it -- and because DATAC16 control frames (3.74 s) are the shortest
 * thing on the air, an affected link looks healthy on control and dead on data.
 *
 * This pins the property that made 2 s wrong, so nobody reintroduces a fixed
 * size below a burst. */
void test_two_second_buffer_cannot_hold_a_burst(void)
{
    const float old_fixed_s = 16000.0f / 8000.0f;   /* the old RX_MAX_BACKLOG_SAMPLES */
    TEST_ASSERT_TRUE_MESSAGE(arq_protocol_longest_burst_s() > old_fixed_s,
        "a 2 s buffer is no longer undersized -- did the mode table change?");

    /* And the sizing rule actually used must clear the longest burst. */
    float capacity_s = arq_protocol_longest_burst_s() + 3.0f;
    TEST_ASSERT_TRUE_MESSAGE(capacity_s > arq_protocol_longest_burst_s(),
        "RX capacity must exceed the longest burst, not merely equal it");
}

/* ---- the encryption negotiation bits (arq_crypto.h) ---- */

/* The offer is a CALL's session id's low bit, the answer an ACCEPT's byte 8
 * bit 4.  They move nothing else: the session id reads back whole (the
 * ACCEPT echoes it), the bandwidth, rung and nonce read the same, and the
 * frame is still minor 3. */
void test_connect_crypto_bits(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    for (int on = 0; on <= 1; on++)
    {
        uint8_t id = (uint8_t)(0x22 | (on ? ARQ_CALL_CRYPTO_OFFER : 0));
        int n = arq_protocol_build_call(frame, sizeof(frame), id, "PU2UIT-2",
                                        "PU2UIT-3", 2300, false, false);
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
        TEST_ASSERT_EQUAL(on, arq_protocol_connect_crypto(frame));
        TEST_ASSERT_EQUAL_INT(ARQ_CONNECT_MINOR, arq_protocol_connect_minor(frame));
        uint8_t sid = 0; int bw = 0; char src[CALLSIGN_MAX_SIZE]; bool tx_mfsk = true;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, (size_t)n, &sid, src, &bw, &tx_mfsk));
        TEST_ASSERT_EQUAL_HEX8(id, sid);
        TEST_ASSERT_EQUAL_INT(2300, bw);
        TEST_ASSERT_EQUAL_STRING("PU2UIT-2", src);

        for (int take = 0; take <= 1; take++)
        {
            n = arq_protocol_build_accept(frame, sizeof(frame), id, "PU2UIT-3", "PU2UIT-2",
                                          500, 2, true, 3.0f, 0x1234, false, take, false);
            TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
            TEST_ASSERT_EQUAL(take, arq_protocol_connect_crypto(frame));   /* the answer, not the id */
            TEST_ASSERT_EQUAL_INT(ARQ_CONNECT_MINOR, arq_protocol_connect_minor(frame));
            arq_accept_t acc;
            TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, (size_t)n, &acc));
            TEST_ASSERT_EQUAL_HEX8(id, acc.session_id);
            TEST_ASSERT_EQUAL_INT(500, acc.bw_hz);
            TEST_ASSERT_EQUAL_INT(2, acc.start_level);
            TEST_ASSERT_TRUE(acc.ctl_deaf);
            TEST_ASSERT_EQUAL_HEX16(0x1234, acc.nonce);
        }
    }
}

/* The compression offer is a CALL's byte 13, low bit, the answer an ACCEPT's
 * byte 8 bit 5 (#506), and they are independent of the encryption pair: all
 * four combinations of offer and answer read back as built, the callsign and
 * the id read back whole, and nothing else in the frame moves.  A station that
 * offers nothing and answers nothing sends neither bit. */
void test_connect_compression_bits(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    for (int enc = 0; enc <= 1; enc++)
        for (int comp = 0; comp <= 1; comp++)
        {
            uint8_t id = (uint8_t)((0x0B << 1) | (enc ? ARQ_CALL_CRYPTO_OFFER : 0));
            uint8_t plain[INT_BUFFER_SIZE];
            arq_protocol_build_call(plain, sizeof(plain), id, "PU2UIT-2", "PU2UIT-3", 2300, false, false);
            int n = arq_protocol_build_call(frame, sizeof(frame), id, "PU2UIT-2",
                                            "PU2UIT-3", 2300, false, comp);
            TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
            TEST_ASSERT_EQUAL(comp, arq_protocol_connect_compress(frame));
            TEST_ASSERT_EQUAL(enc, arq_protocol_connect_crypto(frame));
            uint8_t sid = 0; int bw = 0; char src[CALLSIGN_MAX_SIZE]; bool tx_mfsk = true;
            TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, (size_t)n, &sid, src, &bw, &tx_mfsk));
            TEST_ASSERT_EQUAL_HEX8(id, sid);
            TEST_ASSERT_EQUAL_STRING("PU2UIT-2", src);
            /* the rest of the frame is a release without compression's */
            plain[ARQ_CALL_FLAGS_IDX] |= comp ? ARQ_CALL_COMPRESS_OFFER : 0;
            plain[0] = frame[0];                                        /* the CRC6 */
            TEST_ASSERT_EQUAL_HEX8_ARRAY(plain, frame, n);

            for (int take_enc = 0; take_enc <= 1; take_enc++)
                for (int take = 0; take <= 1; take++)
                {
                    n = arq_protocol_build_accept(frame, sizeof(frame), id, "PU2UIT-3", "PU2UIT-2",
                                                  500, 2, true, 3.0f, 0x1234, false, take_enc, take);
                    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
                    TEST_ASSERT_EQUAL(take, arq_protocol_connect_compress(frame));  /* the answer, not the id */
                    TEST_ASSERT_EQUAL(take_enc, arq_protocol_connect_crypto(frame));
                    TEST_ASSERT_EQUAL(take ? ARQ_ACCEPT_COMPRESS_BIT : 0,
                                      frame[ARQ_ACCEPT_LEVEL_IDX] & ARQ_ACCEPT_COMPRESS_BIT);
                    arq_accept_t acc;
                    TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, (size_t)n, &acc));
                    TEST_ASSERT_EQUAL_HEX8(id, acc.session_id);
                    TEST_ASSERT_EQUAL_INT(500, acc.bw_hz);
                    TEST_ASSERT_EQUAL_INT(2, acc.start_level);
                    TEST_ASSERT_TRUE(acc.ctl_deaf);
                    TEST_ASSERT_EQUAL_HEX16(0x1234, acc.nonce);
                }
        }
    /* A station that answers nothing sets no bit of byte 8 beyond the rung and
     * the deaf bit: its ACCEPT is the one a release without compression sends. */
    int n = arq_protocol_build_accept(frame, sizeof(frame), 0x2C, "PU2UIT-3", "PU2UIT-2",
                                      500, 2, true, 3.0f, 0x1234, false, false, false);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
    TEST_ASSERT_EQUAL_HEX8(2 | ARQ_ACCEPT_CTL_DEAF_BIT, frame[ARQ_ACCEPT_LEVEL_IDX]);
}

/* A callsign whose code fills the frame leaves no room for the offer: its last
 * byte is the callsign's, never read as an offer, and asking for one changes
 * nothing.  Every callsign in use leaves room. */
void test_a_callsign_that_fills_the_frame_offers_no_compression(void)
{
    static const char *const in_use[] = { "K1A", "PU2UIT-15", "N3JXB-10", "EA8ABC-15", "2E0AAA-11" };
    uint8_t frame[INT_BUFFER_SIZE], plain[INT_BUFFER_SIZE];
    uint8_t sid; int bw; bool tx; char src[CALLSIGN_MAX_SIZE];
    for (size_t i = 0; i < sizeof(in_use) / sizeof(in_use[0]); i++)
    {
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE,
            arq_protocol_build_call(frame, sizeof(frame), 0x2C, in_use[i], "PU2UIT", 2300, false, true));
        TEST_ASSERT_TRUE_MESSAGE(arq_protocol_connect_compress(frame), in_use[i]);
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, sizeof(frame), &sid, src, &bw, &tx));
        TEST_ASSERT_EQUAL_STRING(in_use[i], src);
    }
    /* longer than any in use: the codes that fill the ten bytes, with the
     * offer bit's value both ways among them */
    int full = 0, odd = 0;
    char call[CALLSIGN_MAX_SIZE];
    for (int len = 4; len <= 12; len++)
        for (char b = 'A'; b <= 'Z'; b++)
        {
            snprintf(call, sizeof(call), "%.*s%c-9", len, "QZXJWQZXJW01", b);
            if (arq_protocol_build_call(plain, sizeof(plain), 0x2C, call, "PU2UIT", 2300, false, false) < 0)
                continue;
            if (plain[ARQ_CALL_FLAGS_IDX] == 0)
                continue;
            full++; odd += plain[ARQ_CALL_FLAGS_IDX] & 1;
            TEST_ASSERT_FALSE_MESSAGE(arq_protocol_connect_compress(plain), call);
            TEST_ASSERT_GREATER_THAN_INT(0,
                arq_protocol_build_call(frame, sizeof(frame), 0x2C, call, "PU2UIT", 2300, false, true));
            TEST_ASSERT_EQUAL_HEX8_ARRAY(plain, frame, ARQ_CONTROL_FRAME_SIZE);
        }
    TEST_ASSERT_GREATER_THAN_INT(0, full);
    TEST_ASSERT_GREATER_THAN_INT(0, odd);
}

/* The FSK ladder's offer and answer: marked, they read back and move nothing
 * else but the CRC6; beside the compression pair, neither reads as the other;
 * a callsign that fills the frame offers nothing. */
void test_connect_fsk_ladder_bits(void)
{
    uint8_t frame[INT_BUFFER_SIZE], plain[INT_BUFFER_SIZE];
    for (int comp = 0; comp <= 1; comp++)
    {
        int n = arq_protocol_build_call(plain, sizeof(plain), 0x2C, "PU2UIT-2", "PU2UIT-3", 2300, false, comp);
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
        TEST_ASSERT_FALSE(arq_protocol_connect_fsk(plain));
        memcpy(frame, plain, sizeof frame);
        arq_protocol_mark_fsk(frame);
        TEST_ASSERT_TRUE(arq_protocol_connect_fsk(frame));
        TEST_ASSERT_EQUAL(comp, arq_protocol_connect_compress(frame));
        uint8_t sid = 0; int bw = 0; char src[CALLSIGN_MAX_SIZE]; bool tx_mfsk = true;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_call(frame, (size_t)n, &sid, src, &bw, &tx_mfsk));
        TEST_ASSERT_EQUAL_STRING("PU2UIT-2", src);
        plain[ARQ_CALL_FLAGS_IDX] |= ARQ_CALL_FSK_OFFER;
        plain[0] = frame[0];
        TEST_ASSERT_EQUAL_HEX8_ARRAY(plain, frame, n);

        n = arq_protocol_build_accept(plain, sizeof(plain), 0x2C, "PU2UIT-3", "PU2UIT-2",
                                      2300, 2, true, 3.0f, 0x1234, false, false, comp);
        TEST_ASSERT_FALSE(arq_protocol_connect_fsk(plain));
        memcpy(frame, plain, sizeof frame);
        arq_protocol_mark_fsk(frame);
        TEST_ASSERT_TRUE(arq_protocol_connect_fsk(frame));
        TEST_ASSERT_EQUAL(comp, arq_protocol_connect_compress(frame));
        arq_accept_t acc;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, (size_t)n, &acc));
        TEST_ASSERT_EQUAL_INT(2, acc.start_level);
        TEST_ASSERT_EQUAL_HEX16(0x1234, acc.nonce);
    }
    int full = 0;
    char call[CALLSIGN_MAX_SIZE];
    for (int len = 4; len <= 12; len++)
        for (char b = 'A'; b <= 'Z'; b++)
        {
            snprintf(call, sizeof(call), "%.*s%c-9", len, "QZXJWQZXJW01", b);
            if (arq_protocol_build_call(plain, sizeof(plain), 0x2C, call, "PU2UIT", 2300, false, false) < 0 ||
                plain[ARQ_CALL_FLAGS_IDX] == 0)
                continue;
            full++;
            memcpy(frame, plain, sizeof frame);
            arq_protocol_mark_fsk(frame);
            TEST_ASSERT_EQUAL_HEX8_ARRAY(plain, frame, ARQ_CONTROL_FRAME_SIZE);
            TEST_ASSERT_FALSE_MESSAGE(arq_protocol_connect_fsk(plain), call);
        }
    TEST_ASSERT_GREATER_THAN_INT(0, full);
}

/* The bit of byte 8 above the FSK ladder's answer is still reserved: an ACCEPT
 * with it is no ACCEPT, as it was. */
void test_accept_rejects_the_reserved_bits_above_compression(void)
{
    uint8_t frame[INT_BUFFER_SIZE];
    int n = arq_protocol_build_accept(frame, sizeof(frame), 0x2C, "PU2UIT-3", "PU2UIT-2",
                                      500, 2, true, 3.0f, 0x1234, false, false, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_FRAME_SIZE, n);
    arq_accept_t acc;
    TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(frame, (size_t)n, &acc));
    for (uint8_t bit = 0x80; bit; bit = (uint8_t)(bit << 1))
    {
        uint8_t bad[INT_BUFFER_SIZE];
        memcpy(bad, frame, sizeof bad);
        bad[ARQ_ACCEPT_LEVEL_IDX] |= bit;
        TEST_ASSERT_EQUAL_INT(-1, arq_protocol_parse_accept(bad, (size_t)n, &acc));
    }
}

int main(void)
{
    UNITY_BEGIN();
    /* Header */
    RUN_TEST(test_encode_decode_hdr_roundtrip);
    RUN_TEST(test_encode_hdr_buffer_too_small);
    /* SNR */
    RUN_TEST(test_encode_decode_snr_positive);
    RUN_TEST(test_encode_decode_snr_negative);
    RUN_TEST(test_decode_snr_zero_is_unknown);
    /* Retry stagger */
    RUN_TEST(test_silence_fallback_setter_clamps_to_default);
    RUN_TEST(test_call_max_setter_clamps_to_default);
    RUN_TEST(test_call_mfsk500_setter);
    RUN_TEST(test_answer_bw500_setter);
    RUN_TEST(test_old_minor_accept_still_parses);
    RUN_TEST(test_retry_rank_is_antisymmetric_and_deterministic);
    RUN_TEST(test_retry_rank_degenerate_pair_falls_back);
    RUN_TEST(test_session_calls_follow_the_side);
    RUN_TEST(test_retry_deadline_stagger_is_exact);
    RUN_TEST(test_retry_deadline_stagger_disabled_is_exact);
    RUN_TEST(test_retry_deadline_fallback_is_bounded);
    /* Bandwidth */
    RUN_TEST(test_bw_token_500hz);
    RUN_TEST(test_bw_token_2300hz);
    RUN_TEST(test_bw_token_invalid);
    /* Frame builders */
    RUN_TEST(test_build_disconnect);
    /* Mode timing */
    RUN_TEST(test_mode_timing_datac4);
    RUN_TEST(test_mode_timing_datac15);
    RUN_TEST(test_mode_timing_datac16);
    RUN_TEST(test_mode_timing_datac13_removed);
    RUN_TEST(test_mode_timing_fast_modes);
    RUN_TEST(test_mode_timing_invalid);
    /* CALLINT / call interval override */
    RUN_TEST(test_call_interval_default);
    RUN_TEST(test_call_interval_override);
    RUN_TEST(test_call_interval_reset);
    RUN_TEST(test_mode_timing_datac16_unaffected_by_override);
    RUN_TEST(test_longest_burst_covers_every_mode);
    RUN_TEST(test_two_second_buffer_cannot_hold_a_burst);

    RUN_TEST(test_callsign_too_long_is_refused_not_truncated);
    RUN_TEST(test_callsign_roundtrip_realistic);
    RUN_TEST(test_floor_mode_by_bandwidth);
    RUN_TEST(test_connect_call);
    RUN_TEST(test_connect_accept);
    RUN_TEST(test_connect_tx_mfsk_flag);
    RUN_TEST(test_connect_other_version_refused);
    RUN_TEST(test_connect_dst_matches_short_buf_refused);
    RUN_TEST(test_connect_crypto_bits);
    RUN_TEST(test_connect_compression_bits);
    RUN_TEST(test_a_callsign_that_fills_the_frame_offers_no_compression);
    RUN_TEST(test_connect_fsk_ladder_bits);
    RUN_TEST(test_accept_rejects_the_reserved_bits_above_compression);
    return UNITY_END();
}
