/*
 * Gateway beacon tests: the 14-byte layout-2 station message and its
 * schedule (modem/gw_beacon.c, discussion #553).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "unity.h"
#include "framer.h"
#include "gw_beacon.h"

void setUp(void)
{
    gw_beacon_configure(false, GW_BEACON_INTERVAL_DEFAULT_S, "", 0, 0);
    gw_beacon_reset(12345u);
}

void tearDown(void) { }

static gw_beacon_t make(const char *call, uint32_t hz, const char *grid, int bw)
{
    gw_beacon_t b;
    memset(&b, 0, sizeof(b));
    snprintf(b.call, sizeof(b.call), "%s", call);
    b.frequency_hz = hz;
    snprintf(b.grid, sizeof(b.grid), "%s", grid);
    b.bw_hz = bw;
    return b;
}

/* ---- layout ---- */

void test_header_is_station_layout_2(void)
{
    gw_beacon_t b = make("K6ORJ", 7102500, "CM87", 2300);
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_HEX8(0xE2, f[0]);
    TEST_ASSERT_EQUAL_INT(PACKET_TYPE_STATION, frame_header_packet_type(f[0]));
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LAYOUT, frame_header_extension(f[0]));
}

/* Byte for byte, so a change to the layout is a deliberate one. */
void test_wire_bytes(void)
{
    gw_beacon_t b = make("AB1", 14105000, "AA00", 500);
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    /* A=1, B=2, 1=28: 1 + 2*40 + 28*1600 = 44881 = 0x00AF51 */
    const uint8_t want[GW_BEACON_LEN] = {
        0xE2,
        0x51, 0xAF, 0x00, 0x00, 0x00, 0x00,
        0xA8, 0x39, 0xD7, 0x00,        /* 14 105 000 = 0x00D739A8 */
        0x01, 0x00,                    /* AA00 -> 0, plus 1 */
        0x01,                          /* 500 Hz */
    };
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, f, GW_BEACON_LEN);
}

void test_round_trip(void)
{
    gw_beacon_t b = make("k6orj-10", 3585000, "cm87", 2750), out;
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_STRING("K6ORJ-10", out.call);
    TEST_ASSERT_EQUAL_UINT32(3585000, out.frequency_hz);
    TEST_ASSERT_EQUAL_STRING("CM87", out.grid);
    TEST_ASSERT_EQUAL_INT(2750, out.bw_hz);
}

void test_round_trip_extremes(void)
{
    gw_beacon_t b = make("W1AW/P.9-", 0xFFFFFFFFu, "RR99", 0), out;
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_STRING("W1AW/P.9-", out.call);
    TEST_ASSERT_EQUAL_UINT32(0xFFFFFFFFu, out.frequency_hz);
    TEST_ASSERT_EQUAL_STRING("RR99", out.grid);
    TEST_ASSERT_EQUAL_INT(0, out.bw_hz);
}

void test_unknown_fields_stay_unknown(void)
{
    gw_beacon_t b = make("PU2UIT", 0, "", 0), out;
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_UINT32(0, out.frequency_hz);
    TEST_ASSERT_EQUAL_STRING("", out.grid);
    char s[96];
    gw_beacon_format(&out, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("CALL=PU2UIT", s);
}

void test_six_character_grid_sends_its_square(void)
{
    gw_beacon_t b = make("K6ORJ", 7102500, "CM87wj", 2300), out;
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_STRING("CM87", out.grid);
}

void test_refuses_what_does_not_fit(void)
{
    uint8_t f[GW_BEACON_LEN];
    gw_beacon_t b;
    b = make("", 0, "", 0);           TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
    b = make("K6 ORJ", 0, "", 0);     TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
    b = make("K6ORJ_1", 0, "", 0);    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
    b = make("K6ORJ", 0, "SS00", 0);  TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
    b = make("K6ORJ", 0, "CM8", 0);   TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
    b = make("K6ORJ", 0, "CM87zz", 0);TEST_ASSERT_EQUAL_INT(-1, gw_beacon_build(f, &b));
}

void test_parse_rejects_other_frames(void)
{
    gw_beacon_t b = make("K6ORJ", 7102500, "CM87", 2300), out;
    uint8_t f[GW_BEACON_LEN];
    gw_beacon_build(f, &b);
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_parse(f, GW_BEACON_LEN - 1, &out));

    uint8_t g[GW_BEACON_LEN];
    memcpy(g, f, sizeof(g));
    g[0] = 0xE0;                                  /* the HERMES position beacon */
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_parse(g, sizeof(g), &out));

    memcpy(g, f, sizeof(g));
    memset(g + 1, 0, 6);                          /* no callsign */
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_parse(g, sizeof(g), &out));

    memcpy(g, f, sizeof(g));
    g[11] = 0xFF; g[12] = 0xFF;                   /* grid out of range */
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_parse(g, sizeof(g), &out));
}

void test_format(void)
{
    gw_beacon_t b = make("K6ORJ", 7102500, "CM87", 2300);
    char s[96];
    gw_beacon_format(&b, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("CALL=K6ORJ FREQ=7102500 GRID=CM87 BW=2300", s);
}

/* ---- services (bits 2-7 of byte 13: one code a beacon) ---- */

void test_service_code_on_the_wire_and_round_trip(void)
{
    gw_beacon_t b = make("K6ORJ", 7102500, "CM87", 2300), out;
    b.service = GW_BEACON_SVC_P2P;
    uint8_t f[GW_BEACON_LEN];
    TEST_ASSERT_EQUAL_INT(GW_BEACON_LEN, gw_beacon_build(f, &b));
    TEST_ASSERT_EQUAL_HEX8(0x1A, f[13]);          /* 2300 Hz (2) | P2P (6 << 2) */
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_INT(2300, out.bw_hz);
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_P2P, out.service);
    char s[96];
    gw_beacon_format(&out, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("CALL=K6ORJ FREQ=7102500 GRID=CM87 BW=2300 SVC=P2P", s);
}

/* A beacon from the first release (bits 2-7 zero) reads as "not said". */
void test_service_absent_in_first_release_frames(void)
{
    gw_beacon_t b = make("AB1", 14105000, "AA00", 500), out;
    uint8_t f[GW_BEACON_LEN];
    gw_beacon_build(f, &b);
    TEST_ASSERT_EQUAL_HEX8(0x01, f[13]);
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_NONE, out.service);
    char s[96];
    gw_beacon_format(&out, s, sizeof(s));
    TEST_ASSERT_NULL(strstr(s, "SVC="));
}

/* The highest code fills bits 2-7 and leaves the bandwidth alone; a code
 * this release has no name for (a newer sender's) shows as its number. */
void test_service_code_max_and_unknown(void)
{
    gw_beacon_t b = make("K6ORJ", 0, "", 2750), out;
    b.service = GW_BEACON_SVC_MAX;
    uint8_t f[GW_BEACON_LEN];
    gw_beacon_build(f, &b);
    TEST_ASSERT_EQUAL_HEX8(0xFF, f[13]);
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_parse(f, sizeof(f), &out));
    TEST_ASSERT_EQUAL_INT(2750, out.bw_hz);
    TEST_ASSERT_EQUAL_UINT8(63, out.service);
    TEST_ASSERT_NULL(gw_beacon_service_name(63));
    char s[64];
    gw_beacon_format(&out, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("CALL=K6ORJ BW=2750 SVC=63", s);
}

void test_services_parse(void)
{
    uint64_t m = 0xAA;
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_services_parse("", &m));
    TEST_ASSERT_EQUAL_UINT64(0, m);
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_services_parse("rms,p2p", &m));
    TEST_ASSERT_EQUAL_UINT64(GW_BEACON_SVC_BIT(GW_BEACON_SVC_RMS) |
                             GW_BEACON_SVC_BIT(GW_BEACON_SVC_P2P), m);
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_services_parse(" BBS , hermes chat,,Other NNCP,uucp ", &m));
    char s[64];
    gw_beacon_services_format(m, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("HERMES,UUCP,NNCP,CHAT,BBS,OTHER", s);   /* code order */
    m = 0x55;
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_services_parse("rms,ardop", &m));
    TEST_ASSERT_EQUAL_UINT64(0x55, m);                /* left unset */
    TEST_ASSERT_EQUAL_INT(-1, gw_beacon_services_parse("rmsx", &m));
}

/* The table's codes, as on the wire (#764; hermes-radio-daemon
 * docs/BEACON-FORMAT.md has the same). */
void test_service_codes(void)
{
    static const char *names[] = { NULL, "HERMES", "UUCP", "NNCP", "CHAT", "RMS", "P2P", "BBS", "OTHER", "DTN", NULL };
    for (uint8_t c = 0; c < sizeof(names) / sizeof(names[0]); c++)
    {
        const char *n = gw_beacon_service_name(c);
        if (names[c]) TEST_ASSERT_EQUAL_STRING(names[c], n);
        else          TEST_ASSERT_NULL(n);
    }
}

/* Several services: one a beacon, in code order, starting over after the
 * last; a beacon not queued keeps its turn; none set: "not said" every
 * time; configuring starts over. */
static uint8_t send_one(void)
{
    uint8_t c = gw_beacon_next_service();
    gw_beacon_service_sent(c);
    return c;
}

void test_services_take_turns(void)
{
    uint64_t set = 0;
    TEST_ASSERT_EQUAL_INT(0, gw_beacon_services_parse("rms,chat,hermes", &set));
    gw_beacon_configure(true, 900, "", 0, set);
    static const uint8_t want[] = { GW_BEACON_SVC_HERMES, GW_BEACON_SVC_CHAT, GW_BEACON_SVC_RMS,
                                    GW_BEACON_SVC_HERMES, GW_BEACON_SVC_CHAT };
    for (size_t i = 0; i < sizeof(want); i++)
        TEST_ASSERT_EQUAL_UINT8(want[i], send_one());
    /* RMS's beacon never queued: RMS is still next */
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_RMS, gw_beacon_next_service());
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_RMS, send_one());
    gw_beacon_configure(true, 900, "", 0, set);
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_HERMES, send_one());

    gw_beacon_configure(true, 900, "", 0, GW_BEACON_SVC_BIT(GW_BEACON_SVC_P2P));
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_P2P, send_one());
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_P2P, send_one());

    gw_beacon_configure(true, 900, "", 0, 0);
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_NONE, send_one());
    TEST_ASSERT_EQUAL_UINT8(GW_BEACON_SVC_NONE, send_one());
}

/* ---- schedule ---- */

void test_off_by_default_never_due(void)
{
    for (uint64_t t = 1000; t < 10ULL * 3600 * 1000; t += 1000)
        TEST_ASSERT_FALSE(gw_beacon_due(t, true));
}

/* Returns the first time (ms) gw_beacon_due fires at or after `from`,
 * stepping 100 ms like the TX loop, with `idle` always true. */
static uint64_t next_fire(uint64_t from, uint64_t limit)
{
    for (uint64_t t = from; t < limit; t += 100)
        if (gw_beacon_due(t, true))
            return t;
    return 0;
}

void test_first_beacon_within_30_to_150_s(void)
{
    for (uint32_t seed = 1; seed < 50; seed++)
    {
        gw_beacon_configure(true, 900, "CM87", 0, 0);
        gw_beacon_reset(seed);
        uint64_t t0 = 1000000;
        uint64_t t = next_fire(t0, t0 + 3600 * 1000ULL);
        TEST_ASSERT_TRUE(t >= t0 + 30000);
        TEST_ASSERT_TRUE(t <= t0 + 150100);
    }
}

void test_interval_with_ten_percent_jitter(void)
{
    gw_beacon_configure(true, 600, "", 0, 0);
    uint64_t t = next_fire(0 + 100, 3600 * 1000ULL);
    TEST_ASSERT_NOT_EQUAL(0, t);
    bool saw_different = false;
    uint64_t prev_gap = 0;
    for (int i = 0; i < 20; i++)
    {
        uint64_t n = next_fire(t + 100, t + 3600 * 1000ULL);
        uint64_t gap = n - t;
        TEST_ASSERT_TRUE(gap >= 540000);
        TEST_ASSERT_TRUE(gap <= 660100);
        if (prev_gap && gap != prev_gap) saw_different = true;
        prev_gap = gap;
        t = n;
    }
    TEST_ASSERT_TRUE(saw_different);
}

/* Busy when due: not queued, retried 30-90 s later, and sent then if idle. */
void test_busy_defers_30_to_90_s(void)
{
    gw_beacon_configure(true, 900, "", 0, 0);
    uint64_t t = 100;
    TEST_ASSERT_FALSE(gw_beacon_due(t, false));          /* schedules the first */
    uint64_t due = 0;
    for (t = 200; t < 200 * 1000; t += 100)
        if (gw_beacon_due(t, false)) TEST_FAIL_MESSAGE("sent while busy");
    /* still busy for 200 s: never fired.  Now idle: */
    due = next_fire(t, t + 100 * 1000);
    TEST_ASSERT_NOT_EQUAL(0, due);
    TEST_ASSERT_TRUE(due - t <= 90100);
}

/* At the floor the jitter only goes up: no gap under 300 s. */
void test_jitter_never_under_the_floor(void)
{
    gw_beacon_configure(true, 5, "", 0, 0);              /* clamped to 300 */
    uint64_t t = next_fire(100, 3600 * 1000ULL);
    TEST_ASSERT_NOT_EQUAL(0, t);
    bool above = false;
    for (int i = 0; i < 40; i++)
    {
        uint64_t n = next_fire(t + 100, t + 3600 * 1000ULL);
        uint64_t gap = n - t;
        TEST_ASSERT_TRUE(gap >= 300000);
        TEST_ASSERT_TRUE(gap <= 330100);
        if (gap > 301000) above = true;
        t = n;
    }
    TEST_ASSERT_TRUE(above);                              /* still jittered */
}

/* One beacon per station: a host's station frame holds the gateway beacon
 * for GW_BEACON_HOST_HOLD_S, and it resumes 30-150 s after. */
void test_host_beacons_hold_the_gateway_beacon(void)
{
    const uint64_t hold = (uint64_t)GW_BEACON_HOST_HOLD_S * 1000u;
    gw_beacon_configure(true, 300, "", 0, 0);
    uint64_t t0 = 1000;
    TEST_ASSERT_TRUE(gw_beacon_host_sent(t0));            /* a hold starts */
    TEST_ASSERT_FALSE(gw_beacon_host_sent(t0 + 900000));  /* the same hold, extended */
    uint64_t end = t0 + 900000 + hold;
    for (uint64_t t = t0; t < end; t += 1000)
        if (gw_beacon_due(t, true)) TEST_FAIL_MESSAGE("sent while a host beacons");
    uint64_t n = next_fire(end, end + 600 * 1000ULL);
    TEST_ASSERT_TRUE(n >= end + 30000);
    TEST_ASSERT_TRUE(n <= end + 150100);
    TEST_ASSERT_TRUE(gw_beacon_host_sent(n + 1000));      /* after it ended: a new hold */
}

/* Which station frames hold the gateway beacon: a host's beacons (radiod's
 * layouts 0/1, the escape 31), not Mercury's own gateway beacon or station
 * ID (#754), and nothing that isn't a station message. */
void test_which_frames_hold(void)
{
    TEST_ASSERT_TRUE(gw_beacon_frame_holds(0xE0));    /* compact position beacon */
    TEST_ASSERT_TRUE(gw_beacon_frame_holds(0xE1));    /* full position beacon */
    TEST_ASSERT_TRUE(gw_beacon_frame_holds(0xFF));    /* escape, layout 31 */
    TEST_ASSERT_FALSE(gw_beacon_frame_holds(0xE2));   /* gateway beacon */
    TEST_ASSERT_FALSE(gw_beacon_frame_holds(0xE3));   /* station ID */
    TEST_ASSERT_FALSE(gw_beacon_frame_holds(0x03));   /* not a station message */
    TEST_ASSERT_FALSE(gw_beacon_frame_holds((uint8_t)(PACKET_TYPE_ARQ_CQ << PACKET_TYPE_SHIFT)));
}

void test_interval_is_clamped(void)
{
    int iv; char g[5]; uint32_t hz; uint64_t svc;
    gw_beacon_configure(true, 5, "cm87", 7102500,
                        GW_BEACON_SVC_BIT(GW_BEACON_SVC_RMS) | GW_BEACON_SVC_BIT(0));
    gw_beacon_get_config(&iv, g, &hz, &svc);
    TEST_ASSERT_EQUAL_INT(GW_BEACON_INTERVAL_MIN_S, iv);
    TEST_ASSERT_EQUAL_STRING("CM87", g);
    TEST_ASSERT_EQUAL_UINT32(7102500, hz);
    TEST_ASSERT_EQUAL_UINT64(GW_BEACON_SVC_BIT(GW_BEACON_SVC_RMS), svc);   /* code 0 dropped */
    gw_beacon_configure(true, 999999, "bad", 0, 0);
    gw_beacon_get_config(&iv, g, &hz, &svc);
    TEST_ASSERT_EQUAL_INT(GW_BEACON_INTERVAL_MAX_S, iv);
    TEST_ASSERT_EQUAL_STRING("", g);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_header_is_station_layout_2);
    RUN_TEST(test_wire_bytes);
    RUN_TEST(test_round_trip);
    RUN_TEST(test_round_trip_extremes);
    RUN_TEST(test_unknown_fields_stay_unknown);
    RUN_TEST(test_six_character_grid_sends_its_square);
    RUN_TEST(test_refuses_what_does_not_fit);
    RUN_TEST(test_parse_rejects_other_frames);
    RUN_TEST(test_format);
    RUN_TEST(test_service_code_on_the_wire_and_round_trip);
    RUN_TEST(test_service_absent_in_first_release_frames);
    RUN_TEST(test_service_code_max_and_unknown);
    RUN_TEST(test_services_parse);
    RUN_TEST(test_service_codes);
    RUN_TEST(test_services_take_turns);
    RUN_TEST(test_off_by_default_never_due);
    RUN_TEST(test_first_beacon_within_30_to_150_s);
    RUN_TEST(test_interval_with_ten_percent_jitter);
    RUN_TEST(test_busy_defers_30_to_90_s);
    RUN_TEST(test_jitter_never_under_the_floor);
    RUN_TEST(test_host_beacons_hold_the_gateway_beacon);
    RUN_TEST(test_which_frames_hold);
    RUN_TEST(test_interval_is_clamped);
    return UNITY_END();
}
