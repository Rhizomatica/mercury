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

/* --- The switch ----------------------------------------------------------- */

void test_mode_names(void)
{
    station_id_mode_t m;
    TEST_ASSERT_EQUAL_INT(0, station_id_mode_from_name("disabled", &m));
    TEST_ASSERT_EQUAL_INT(STATION_ID_DISABLED, m);
    TEST_ASSERT_EQUAL_INT(0, station_id_mode_from_name("allow", &m));
    TEST_ASSERT_EQUAL_INT(STATION_ID_ALLOW, m);
    TEST_ASSERT_EQUAL_INT(0, station_id_mode_from_name("Always_On", &m));
    TEST_ASSERT_EQUAL_INT(STATION_ID_ALWAYS_ON, m);
    TEST_ASSERT_EQUAL_INT(-1, station_id_mode_from_name("on", &m));
    TEST_ASSERT_EQUAL_INT(-1, station_id_mode_from_name("", &m));
    TEST_ASSERT_EQUAL_STRING("always_on", station_id_mode_name(STATION_ID_ALWAYS_ON));
    TEST_ASSERT_EQUAL_INT(STATION_ID_ALLOW, STATION_ID_MODE_DEFAULT);
}

void test_mode_and_cwid(void)
{
    TEST_ASSERT_FALSE(station_id_mode_on(STATION_ID_DISABLED, true));
    TEST_ASSERT_FALSE(station_id_mode_on(STATION_ID_ALLOW, false));
    TEST_ASSERT_TRUE(station_id_mode_on(STATION_ID_ALLOW, true));
    TEST_ASSERT_TRUE(station_id_mode_on(STATION_ID_ALWAYS_ON, false));
}

/* --- The schedule: ticks of 500 ms, as the models' ------------------------ */

#define T0 1000000ull

/* Steps from `from` to `to` (ms, 500 ms apart); the first step that is not
 * STATION_ID_WAIT and when, or WAIT and 0. */
static station_id_step_t run(station_id_sched_t *s, uint64_t from, uint64_t to,
                             bool idle, bool sensed, uint64_t *at)
{
    for (uint64_t t = from; t <= to; t += 500)
    {
        station_id_step_t r = station_id_step(s, t, idle, sensed);
        if (r != STATION_ID_WAIT)
        {
            if (at) *at = t;
            return r;
        }
    }
    if (at) *at = 0;
    return STATION_ID_WAIT;
}

static void idle_since(station_id_sched_t *s, uint64_t t)
{
    station_id_sched_init(s);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(s, t, true, false));
}

/* Before a call, on a channel quiet for long: at once. */
void test_call_id_at_once_on_a_quiet_channel(void)
{
    station_id_sched_t s;
    idle_since(&s, T0);
    uint64_t at;
    TEST_ASSERT_TRUE(station_id_owe_call(&s, T0 + 60000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, run(&s, T0 + 60000, T0 + 70000, true, false, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 60000, at);
    TEST_ASSERT_TRUE(s.on_air);
    TEST_ASSERT_FALSE(station_id_clear(&s));
    station_id_aired(&s);
    TEST_ASSERT_TRUE(station_id_clear(&s));
}

/* 5 s of quiet first: an MFSK CALL decodes up to 4.5 s after its end. */
void test_five_seconds_of_quiet(void)
{
    station_id_sched_t s;
    idle_since(&s, T0);
    uint64_t at;
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0 + 60000, T0 + 61000, true, true, NULL));
    TEST_ASSERT_TRUE(station_id_owe_call(&s, T0 + 61000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, run(&s, T0 + 61500, T0 + 70000, true, false, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 61000 + STATION_ID_QUIET_MS, at);
}

/* Never over a signal, and before a call dropped after 10 s of it. */
void test_call_id_dropped_after_ten_seconds_busy(void)
{
    station_id_sched_t s;
    idle_since(&s, T0);
    uint64_t at;
    TEST_ASSERT_TRUE(station_id_owe_call(&s, T0 + 60000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_DROP, run(&s, T0 + 60000, T0 + 90000, true, true, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 60000 + STATION_ID_CALL_DROP_MS, at);
    TEST_ASSERT_TRUE(station_id_clear(&s));
    TEST_ASSERT_FALSE(s.on_air);
}

/* No ID while the station has a session, however long. */
void test_never_with_a_session(void)
{
    station_id_sched_t s;
    idle_since(&s, T0);
    station_id_owe_end(&s, false, T0);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0, T0 + 300000, false, false, NULL));
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_END, s.owed);
}

/* After a session: the caller's 5 s after its ARQ has finished, the
 * callee's 8 s, so it follows the caller's. */
void test_end_waits(void)
{
    station_id_sched_t s;
    uint64_t at;
    for (int callee = 0; callee <= 1; callee++)
    {
        station_id_sched_init(&s);
        TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, T0, false, false));
        station_id_owe_end(&s, callee, T0);
        /* the teardown or a linger goes on 20 s */
        TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0, T0 + 20000, false, false, NULL));
        TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, run(&s, T0 + 20500, T0 + 40000, true, false, &at));
        TEST_ASSERT_EQUAL_UINT64(T0 + 20500 + (callee ? STATION_ID_CALLEE_WAIT_MS
                                                      : STATION_ID_CALLER_WAIT_MS), at);
    }
    TEST_ASSERT_TRUE(STATION_ID_CALLEE_WAIT_MS >= 7500);   /* EndId's sweep */
}

/* After a session, dropped 60 s after the ARQ has finished on a busy
 * channel, and not sooner. */
void test_end_id_dropped_after_sixty_seconds(void)
{
    station_id_sched_t s;
    uint64_t at;
    station_id_sched_init(&s);
    station_id_owe_end(&s, true, T0);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0, T0 + 30000, false, true, NULL));
    TEST_ASSERT_EQUAL_INT(STATION_ID_DROP, run(&s, T0 + 30500, T0 + 200000, true, true, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 30500 + STATION_ID_END_DROP_MS, at);
}

/* A signal that ends: 5 s after its end, still within the drop time. */
void test_after_a_signal(void)
{
    station_id_sched_t s;
    uint64_t at;
    station_id_sched_init(&s);
    station_id_owe_end(&s, false, T0);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0, T0 + 30000, true, true, NULL));
    TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, run(&s, T0 + 30500, T0 + 60000, true, false, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 30000 + STATION_ID_QUIET_MS, at);
}

/* One ID owed stands for the CONNECT's: none is added, and none while one
 * is on the air. */
void test_one_id_for_end_and_call(void)
{
    station_id_sched_t s;
    station_id_sched_init(&s);
    station_id_owe_end(&s, false, T0);
    TEST_ASSERT_FALSE(station_id_owe_call(&s, T0 + 1000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_END, s.owed);
    TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, run(&s, T0 + 2000, T0 + 20000, true, false, NULL));
    TEST_ASSERT_FALSE(station_id_owe_call(&s, T0 + 21000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_NONE, s.owed);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, run(&s, T0 + 21000, T0 + 40000, true, false, NULL));
    station_id_aired(&s);
    TEST_ASSERT_TRUE(station_id_clear(&s));
}

/* A host hang-up takes back only the ID before its call; a CALL answered
 * or LISTEN OFF the one after a session. */
void test_unowe(void)
{
    station_id_sched_t s;
    station_id_sched_init(&s);
    station_id_owe_end(&s, false, T0);
    station_id_unowe(&s, STATION_ID_OWED_CALL);
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_END, s.owed);
    station_id_unowe(&s, STATION_ID_OWED_END);
    TEST_ASSERT_TRUE(station_id_clear(&s));
    TEST_ASSERT_TRUE(station_id_owe_call(&s, T0));
    station_id_unowe(&s, STATION_ID_OWED_CALL);
    TEST_ASSERT_TRUE(station_id_clear(&s));
}

/* An ID owed before a call that the station has been idle long for still
 * gets its 10 s, counted from the CONNECT. */
void test_call_drop_counts_from_the_connect(void)
{
    station_id_sched_t s;
    idle_since(&s, T0);
    uint64_t at;
    TEST_ASSERT_TRUE(station_id_owe_call(&s, T0 + 600000));
    TEST_ASSERT_EQUAL_INT(STATION_ID_DROP, run(&s, T0 + 600000, T0 + 700000, true, true, &at));
    TEST_ASSERT_EQUAL_UINT64(T0 + 600000 + STATION_ID_CALL_DROP_MS, at);
}

/* The ARQ's loop takes its time before it dispatches, and the session's end
 * can owe the ID in that dispatch with a newer clock: a step at a time
 * earlier than owed_since must wait, not wrap and drop (#754 review, the
 * case Rafael ran). */
void test_owed_later_than_the_step(void)
{
    station_id_sched_t s;
    station_id_sched_init(&s);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, 900, false, false));
    station_id_owe_end(&s, false, 1001);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, 1000, true, false));
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_END, s.owed);
    /* And it still goes when its time comes: 5 s from the idle. */
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, 5999, true, false));
    TEST_ASSERT_EQUAL_INT(STATION_ID_KEY, station_id_step(&s, 6000, true, false));
}

/* The same for an ID owed before a call. */
void test_call_owed_later_than_the_step(void)
{
    station_id_sched_t s;
    station_id_sched_init(&s);
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, 900, true, true));
    TEST_ASSERT_TRUE(station_id_owe_call(&s, 1001));
    TEST_ASSERT_EQUAL_INT(STATION_ID_WAIT, station_id_step(&s, 1000, true, false));
    TEST_ASSERT_EQUAL_INT(STATION_ID_OWED_CALL, s.owed);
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
    RUN_TEST(test_mode_names);
    RUN_TEST(test_mode_and_cwid);
    RUN_TEST(test_call_id_at_once_on_a_quiet_channel);
    RUN_TEST(test_five_seconds_of_quiet);
    RUN_TEST(test_call_id_dropped_after_ten_seconds_busy);
    RUN_TEST(test_never_with_a_session);
    RUN_TEST(test_end_waits);
    RUN_TEST(test_end_id_dropped_after_sixty_seconds);
    RUN_TEST(test_after_a_signal);
    RUN_TEST(test_one_id_for_end_and_call);
    RUN_TEST(test_unowe);
    RUN_TEST(test_call_drop_counts_from_the_connect);
    RUN_TEST(test_owed_later_than_the_step);
    RUN_TEST(test_call_owed_later_than_the_step);
    return UNITY_END();
}
