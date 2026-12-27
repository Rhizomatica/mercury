/*
 * Wire-codec tests for the -x rtp transport (rtp_wire.h).
 *
 * Pins the RTP header layout (RFC 3550), the PT 125 S16BE payload that
 * ka9q-radio's payload-type table defines, the empty end-of-transmission
 * packet and the ka9q status TLV encoding, so a change on either side of
 * the radio <-> modem link fails here.  Expected bytes are hand-derived.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "unity.h"
#include "rtp_wire.h"

#include <stdint.h>
#include <string.h>

void setUp(void)    { }
void tearDown(void) { }

void test_build_pinned_bytes(void)
{
    uint8_t pkt[RTP_WIRE_MAX_BYTES];
    const int32_t ring[2] = { (int32_t)0x12340000, (int32_t)0x80000000u };
    size_t n = rtp_wire_build(pkt, true, 0xBEEF, 0x01020304u, 0xCAFEBABEu, ring, 2, 3);

    const uint8_t expect[] = {
        0x80, 0x80 | 125,             /* V=2; marker, PT 125 */
        0xBE, 0xEF,                   /* sequence */
        0x01, 0x02, 0x03, 0x04,       /* timestamp */
        0xCA, 0xFE, 0xBA, 0xBE,       /* SSRC */
        0x12, 0x34, 0x80, 0x00,       /* S16BE samples */
        0x00, 0x00,                   /* silence pad */
    };
    TEST_ASSERT_EQUAL_size_t(sizeof(expect), n);
    TEST_ASSERT_EQUAL_MEMORY(expect, pkt, n);
}

void test_end_packet_is_header_only(void)
{
    uint8_t pkt[RTP_WIRE_MAX_BYTES];
    size_t n = rtp_wire_build(pkt, false, 7, 160, 1, NULL, 0, 0);
    TEST_ASSERT_EQUAL_size_t(RTP_WIRE_HDR_BYTES, n);
    TEST_ASSERT_EQUAL_HEX8(125, pkt[1]);         /* no marker */

    rtp_wire_hdr h = { 0 };
    TEST_ASSERT_EQUAL_INT(0, rtp_wire_parse(pkt, n, &h));
    TEST_ASSERT_EQUAL_size_t(0, h.payload_len);
}

void test_parse_roundtrip(void)
{
    uint8_t pkt[RTP_WIRE_MAX_BYTES];
    int32_t ring[RTP_WIRE_FRAME];
    for (int i = 0; i < RTP_WIRE_FRAME; i++)
        ring[i] = (int32_t)((uint32_t)(int16_t)(i * 200 - 16000) << 16);
    size_t n = rtp_wire_build(pkt, false, 65535, 0xFFFFFF60u, 42, ring, RTP_WIRE_FRAME, RTP_WIRE_FRAME);

    rtp_wire_hdr h = { 0 };
    TEST_ASSERT_EQUAL_INT(0, rtp_wire_parse(pkt, n, &h));
    TEST_ASSERT_FALSE(h.marker);
    TEST_ASSERT_EQUAL_UINT8(125, h.pt);
    TEST_ASSERT_EQUAL_UINT16(65535, h.seq);
    TEST_ASSERT_EQUAL_UINT32(0xFFFFFF60u, h.ts);
    TEST_ASSERT_EQUAL_UINT32(42, h.ssrc);
    TEST_ASSERT_EQUAL_size_t(2 * RTP_WIRE_FRAME, h.payload_len);
    for (int i = 0; i < RTP_WIRE_FRAME; i++)
        TEST_ASSERT_EQUAL_INT32(ring[i], rtp_wire_s16be_to_ring(h.payload + 2 * i));
}

void test_parse_skips_csrc_extension_padding(void)
{
    /* CC=1, X=1, P=1: header, 1 CSRC, 4+4 bytes extension, 2 payload
     * bytes, 3 bytes padding (last byte = 3). */
    const uint8_t pkt[] = {
        0x80 | 0x20 | 0x10 | 0x01, 125, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3,
        0xAA, 0xAA, 0xAA, 0xAA,             /* CSRC */
        0xBE, 0xDE, 0x00, 0x01,             /* extension header, 1 word */
        0x11, 0x22, 0x33, 0x44,
        0x7F, 0xFF,                         /* payload */
        0x00, 0x00, 0x03,                   /* padding */
    };
    rtp_wire_hdr h = { 0 };
    TEST_ASSERT_EQUAL_INT(0, rtp_wire_parse(pkt, sizeof(pkt), &h));
    TEST_ASSERT_EQUAL_size_t(2, h.payload_len);
    TEST_ASSERT_EQUAL_HEX8(0x7F, h.payload[0]);
    TEST_ASSERT_EQUAL_INT32((int32_t)0x7FFF0000, rtp_wire_s16be_to_ring(h.payload));
}

void test_parse_rejects_malformed(void)
{
    uint8_t pkt[RTP_WIRE_MAX_BYTES];
    rtp_wire_hdr h = { 0 };
    size_t n = rtp_wire_build(pkt, false, 1, 2, 3, NULL, 0, 4);

    TEST_ASSERT_EQUAL_INT(-1, rtp_wire_parse(pkt, 11, &h));       /* short */
    pkt[0] = 0x40;                                                /* version 1 */
    TEST_ASSERT_EQUAL_INT(-1, rtp_wire_parse(pkt, n, &h));
    pkt[0] = 0x80 | 0x0f;                                         /* 15 CSRCs */
    TEST_ASSERT_EQUAL_INT(-1, rtp_wire_parse(pkt, n, &h));
    pkt[0] = 0x80 | 0x20;                                         /* padding 0 */
    pkt[n - 1] = 0;
    TEST_ASSERT_EQUAL_INT(-1, rtp_wire_parse(pkt, n, &h));
}

void test_status_tlvs(void)
{
    uint8_t pkt[128];
    size_t n = rtp_wire_build_status(pkt, 0x00ABCDEFu, 0, 0x0100000000ULL, "tx");
    const uint8_t expect[] = {
        0,                                  /* STATUS */
        3, 5, 0x01, 0, 0, 0, 0,             /* GPS_TIME, leading zeros stripped */
        4, 2, 't', 'x',                     /* DESCRIPTION */
        8, 0,                               /* RTP_TIMESNAP 0 -> length 0 */
        18, 3, 0xAB, 0xCD, 0xEF,            /* OUTPUT_SSRC */
        20, 2, 0x1F, 0x40,                  /* OUTPUT_SAMPRATE 8000 */
        49, 1, 1,                           /* OUTPUT_CHANNELS */
        105, 1, 125,                        /* RTP_PT */
        107, 1, 2,                          /* OUTPUT_ENCODING S16BE */
        0,                                  /* EOL */
    };
    TEST_ASSERT_EQUAL_size_t(sizeof(expect), n);
    TEST_ASSERT_EQUAL_MEMORY(expect, pkt, n);
}

/* rtp_wire_rx_take: the receive side's sender lock and timestamp follow. */
static rtp_wire_hdr rx_hdr(uint32_t ssrc, uint32_t ts, bool marker)
{
    rtp_wire_hdr h;
    memset(&h, 0, sizeof(h));
    h.ssrc = ssrc;
    h.ts = ts;
    h.marker = marker;
    return h;
}

void test_rx_in_order_and_gap(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 1000, false);
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 0, 1000, 8000, &ns));
    TEST_ASSERT_TRUE(ns);
    h = rx_hdr(7, 1160, false);                     /* the next one */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 20, 1000, 8000, &ns));
    TEST_ASSERT_FALSE(ns);
    h = rx_hdr(7, 1640, false);                     /* two packets lost */
    TEST_ASSERT_EQUAL_INT32(320, rtp_wire_rx_take(&s, &h, 160, 0, 80, 1000, 8000, &ns));
    h = rx_hdr(7, 1320, false);                     /* one of them, late: dropped */
    TEST_ASSERT_EQUAL_INT32(-1, rtp_wire_rx_take(&s, &h, 160, 0, 90, 1000, 8000, &ns));
    h = rx_hdr(7, 1800, false);                     /* and on */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 100, 1000, 8000, &ns));
}

void test_rx_timestamp_wraps(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 0xFFFFFF60u, false);
    rtp_wire_rx_take(&s, &h, 160, 0, 0, 1000, 8000, &ns);
    h = rx_hdr(7, 0x00000000u, false);              /* across 2^32 */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 20, 1000, 8000, &ns));
    h = rx_hdr(7, 0x00000140u, false);              /* one lost after it */
    TEST_ASSERT_EQUAL_INT32(160, rtp_wire_rx_take(&s, &h, 160, 0, 60, 1000, 8000, &ns));
}

void test_rx_long_jump_and_marker_resync(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 0, false);
    rtp_wire_rx_take(&s, &h, 160, 0, 0, 1000, 8000, &ns);
    h = rx_hdr(7, 160 + 8001, false);               /* over max_gap: resync, no fill */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 20, 1000, 8000, &ns));
    h = rx_hdr(7, 100, true);                       /* a marker: resync, even backwards */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 40, 1000, 8000, &ns));
    h = rx_hdr(7, 260, false);
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 60, 1000, 8000, &ns));
}

void test_rx_restart_with_lower_timestamps_resyncs(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 10000000, false);
    rtp_wire_rx_take(&s, &h, 160, 0, 0, 1000, 8000, &ns);
    h = rx_hdr(7, 10000160, false);
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 20, 1000, 8000, &ns));
    h = rx_hdr(7, 10000000, false);                 /* a repeat: still dropped */
    TEST_ASSERT_EQUAL_INT32(-1, rtp_wire_rx_take(&s, &h, 160, 0, 30, 1000, 8000, &ns));
    h = rx_hdr(7, 500, false);                      /* restarted, same SSRC, no marker */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 40, 1000, 8000, &ns));
    h = rx_hdr(7, 660, false);                      /* and followed from there */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 60, 1000, 8000, &ns));
}

void test_rx_one_sender_at_a_time(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 0, false);
    rtp_wire_rx_take(&s, &h, 160, 0, 0, 1000, 8000, &ns);
    h = rx_hdr(9, 5000, false);                     /* another sender, 7 still live */
    TEST_ASSERT_EQUAL_INT32(-1, rtp_wire_rx_take(&s, &h, 160, 0, 500, 1000, 8000, &ns));
    h = rx_hdr(9, 5160, false);                     /* 7 silent for 1 s: 9 takes over */
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 0, 1000, 1000, 8000, &ns));
    TEST_ASSERT_TRUE(ns);
    TEST_ASSERT_EQUAL_UINT32(9, s.ssrc);
}

void test_rx_wanted_ssrc_only(void)
{
    rtp_wire_rx s = { 0 };
    bool ns;
    rtp_wire_hdr h = rx_hdr(7, 0, false);           /* not the one asked for */
    TEST_ASSERT_EQUAL_INT32(-1, rtp_wire_rx_take(&s, &h, 160, 9, 0, 1000, 8000, &ns));
    TEST_ASSERT_FALSE(s.have);
    h = rx_hdr(9, 0, false);
    TEST_ASSERT_EQUAL_INT32(0, rtp_wire_rx_take(&s, &h, 160, 9, 0, 1000, 8000, &ns));
    TEST_ASSERT_TRUE(ns);
    h = rx_hdr(7, 160, false);                      /* never, even with 9 silent */
    TEST_ASSERT_EQUAL_INT32(-1, rtp_wire_rx_take(&s, &h, 160, 9, 5000, 1000, 8000, &ns));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_build_pinned_bytes);
    RUN_TEST(test_end_packet_is_header_only);
    RUN_TEST(test_parse_roundtrip);
    RUN_TEST(test_parse_skips_csrc_extension_padding);
    RUN_TEST(test_parse_rejects_malformed);
    RUN_TEST(test_status_tlvs);
    RUN_TEST(test_rx_in_order_and_gap);
    RUN_TEST(test_rx_timestamp_wraps);
    RUN_TEST(test_rx_long_jump_and_marker_resync);
    RUN_TEST(test_rx_restart_with_lower_timestamps_resyncs);
    RUN_TEST(test_rx_one_sender_at_a_time);
    RUN_TEST(test_rx_wanted_ssrc_only);
    UNITY_END();
    return 0;
}
