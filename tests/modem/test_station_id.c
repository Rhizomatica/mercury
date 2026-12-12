/*
 * Station ID frame tests: the 14-byte layout-3 station message, ASCII
 * callsign, NUL-padded (modem/station_id.c, #754).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "unity.h"
#include "framer.h"
#include "station_id.h"
#include "gw_beacon.h"

void setUp(void) { }
void tearDown(void) { }

static void round_trip(const char *call, const char *expect)
{
    uint8_t f[STATION_ID_LEN];
    char got[STATION_ID_CALL_MAX + 1];
    TEST_ASSERT_EQUAL_INT_MESSAGE(STATION_ID_LEN, station_id_build(f, call), call);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, station_id_parse(f, sizeof(f), got), call);
    TEST_ASSERT_EQUAL_STRING(expect, got);
}

void test_header_is_station_layout_3(void)
{
    uint8_t f[STATION_ID_LEN];
    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "PU2XYZ"));
    TEST_ASSERT_EQUAL_HEX8(0xE3, f[0]);
    TEST_ASSERT_EQUAL_UINT8(PACKET_TYPE_STATION, frame_header_packet_type(f[0]));
    TEST_ASSERT_EQUAL_UINT8(STATION_ID_LAYOUT, frame_header_extension(f[0]));
}

/* The callsign is on the wire as plain ASCII, NUL-padded: what a receiver
 * (or a regulator's decoder) reads without any Mercury code. */
void test_wire_bytes(void)
{
    static const uint8_t want[STATION_ID_LEN] = {
        0xE3, 'P', 'U', '2', 'X', 'Y', 'Z', '-', '1', '0', 0, 0, 0, 0
    };
    uint8_t f[STATION_ID_LEN];
    memset(f, 0xAA, sizeof(f));
    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "pu2xyz-10"));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, f, STATION_ID_LEN);
}

void test_round_trip(void)
{
    round_trip("PU2XYZ", "PU2XYZ");
    round_trip("K6ORJ", "K6ORJ");
    round_trip("W1AW", "W1AW");
    round_trip("PU2XYZ-10", "PU2XYZ-10");
    round_trip("W1ABC/P", "W1ABC/P");
    round_trip("A", "A");
    round_trip("0", "0");
}

void test_lower_case_is_sent_upper(void)
{
    round_trip("pu2xyz-1", "PU2XYZ-1");
    round_trip("vp2v/w1abc", "VP2V/W1ABC");
}

/* Thirteen characters fill the payload with no NUL after them. */
void test_thirteen_characters_fit(void)
{
    round_trip("VP2V/W1ABC-15", "VP2V/W1ABC-15");
    uint8_t f[STATION_ID_LEN];
    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "VP2V/W1ABC-15"));
    TEST_ASSERT_EQUAL_HEX8('5', f[STATION_ID_LEN - 1]);
}

void test_refuses_what_does_not_fit(void)
{
    uint8_t f[STATION_ID_LEN];
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, ""));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, NULL));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(NULL, "W1AW"));
    /* 14 and 15 characters: CALLSIGN_MAX_SIZE allows them, the frame not */
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "VP2V/W1ABCD-15"));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "VP2V/W1ABCDE-15"));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "W1AW "));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "W1.AW"));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "W1AW\x7f"));
    TEST_ASSERT_EQUAL_INT(-1, station_id_build(f, "W1\xc3\x81W"));
}

void test_parse_rejects_other_frames(void)
{
    uint8_t f[STATION_ID_LEN];
    char call[STATION_ID_CALL_MAX + 1];
    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "PU2XYZ"));

    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, STATION_ID_LEN - 1, call));
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(NULL, STATION_ID_LEN, call));
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, STATION_ID_LEN, NULL));

    /* another layout or packet type, the same payload */
    uint8_t other[STATION_ID_LEN];
    memcpy(other, f, sizeof(other));
    other[0] = (uint8_t)((PACKET_TYPE_STATION << PACKET_TYPE_SHIFT) | GW_BEACON_LAYOUT);
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(other, sizeof(other), call));
    other[0] = (uint8_t)((PACKET_TYPE_ARQ_CQ << PACKET_TYPE_SHIFT) | STATION_ID_LAYOUT);
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(other, sizeof(other), call));

    /* a gateway beacon is not an ID */
    gw_beacon_t b;
    memset(&b, 0, sizeof(b));
    snprintf(b.call, sizeof(b.call), "K6ORJ");
    uint8_t gw[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(gw, &b));
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(gw, sizeof(gw), call));
}

/* Only the alphabet, then only NULs: a corrupt or foreign frame never names
 * a station. */
void test_parse_rejects_malformed_payload(void)
{
    uint8_t f[STATION_ID_LEN];
    char call[STATION_ID_CALL_MAX + 1];

    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "W1AW"));
    f[STATION_ID_LEN - 1] = 'X';                 /* a byte after the NUL */
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));

    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "W1AW"));
    f[2] = 'a';                                  /* lower case: not canonical */
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));
    f[2] = ' ';
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));
    f[2] = 0x80;
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));

    memset(f + 1, 0, STATION_ID_LEN - 1);        /* all NUL: no callsign */
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));

    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "W1AW"));
    f[1] = 0;                                    /* leading NUL, text after */
    TEST_ASSERT_EQUAL_INT(-1, station_id_parse(f, sizeof(f), call));
}

void test_longer_buffer_is_fine(void)
{
    uint8_t f[STATION_ID_LEN + 4];
    char call[STATION_ID_CALL_MAX + 1];
    memset(f, 0x55, sizeof(f));                  /* bytes past the frame ignored */
    TEST_ASSERT_EQUAL_INT(STATION_ID_LEN, station_id_build(f, "K6ORJ"));
    TEST_ASSERT_EQUAL_INT(0, station_id_parse(f, sizeof(f), call));
    TEST_ASSERT_EQUAL_STRING("K6ORJ", call);
}

void test_format(void)
{
    char out[32];
    station_id_format("VP2V/W1ABC-15", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("CALL=VP2V/W1ABC-15", out);
    station_id_format("PU2XYZ-10", out, 6);
    TEST_ASSERT_EQUAL_STRING("CALL=", out);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_header_is_station_layout_3);
    RUN_TEST(test_wire_bytes);
    RUN_TEST(test_round_trip);
    RUN_TEST(test_lower_case_is_sent_upper);
    RUN_TEST(test_thirteen_characters_fit);
    RUN_TEST(test_refuses_what_does_not_fit);
    RUN_TEST(test_parse_rejects_other_frames);
    RUN_TEST(test_parse_rejects_malformed_payload);
    RUN_TEST(test_longer_buffer_is_fine);
    RUN_TEST(test_format);
    return UNITY_END();
}
