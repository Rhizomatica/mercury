/* tests/sim/test_car_probe_up.c -- a receiver does not probe a faster rung
 * from one that has delivered nothing, and a probe whose poll was lost does
 * not count against the rung.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static void no_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.pattern = no_pattern;   /* a peer that can send the floor's patterns */
    car_init(&car, &io, 3, 0);
    car.snr_valid = true; car.snr_ema = car.snr_last = 3.1f; car.snr_ms = 1;
}
void tearDown(void) {}

/* One round of one frame on lv, as a receiver scores it. */
static void score(int lv, int seen)
{
    car.poll_level = lv; car.poll_n = 1;
    car.round_lv = lv; car.round_seen = seen; car.round_frames = 1; car.rx_tail = seen > 0;
    rx_score(&car, lv, 1, 10000);
    car.polls++;
}

/* On air (KG9NI to K7EK, 2026-11-23 00:36): K7EK lost its one DATAC3 round at
 * 3.1 dB and asked for DATAC1.  The rung stays where the SNR started it. */
void test_a_lost_first_round_does_not_probe_up(void)
{
    score(3, 0);
    TEST_ASSERT_TRUE(fabs(level_delivery(&car, 3) - 0.5) < 1e-9);   /* the prior alone */
    TEST_ASSERT_TRUE(choose_level(&car, 10000) <= 3);
}

/* A round that came whole still opens the way up, as before. */
void test_a_delivered_round_still_probes_up(void)
{
    car.snr_ema = car.snr_last = 9.0f;
    score(3, 1);
    TEST_ASSERT_TRUE(choose_level(&car, 10000) > 3);
}

/* On air (sBitx bench, 2026-11-25): my poll asking for an untried rung went
 * unheard, and M's REQ about the round I had answered came after my fallback.
 * The rung was never asked: untried still, not 0 of 1. */
void test_a_lost_poll_leaves_the_rung_untried(void)
{
    car.rung[5].probe_at = 7000;             /* held at the fallback (CAR_T_W) */
    car.rx_mk = 9; car.req_mk = 9; car.req_lv = 3; car.req_n = 1;   /* REQ: a round I had */
    s_settle_probe(&car, 10000, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[5].rounds);
    TEST_ASSERT_TRUE(car.rung[5].probe_at == 0);
}

/* Anything else M sends next: the probe was lost, scored as the fallback did. */
void test_a_lost_probe_is_scored_when_the_next_round_comes(void)
{
    car.rung[5].probe_at = 7000;
    s_settle_probe(&car, 10000, false);
    TEST_ASSERT_EQUAL_INT(1, car.rung[5].rounds);
    TEST_ASSERT_TRUE(fabs(car.rung[5].lost - 1.0) < 1e-9);
}

/* A start misread low at the connect (on air, a CALL at -2.6 dB on a
 * 12-17 dB link) moves up with my reading before anything is measured, and
 * never down below the connect's. */
void test_an_unmeasured_start_follows_a_higher_reading(void)
{
    car.snr_level = 1;
    car.snr_ema = car.snr_last = 15.0f;
    TEST_ASSERT_TRUE(choose_level(&car, 10000) > 1);
    car.snr_level = 4;
    car.snr_ema = car.snr_last = -5.0f;
    TEST_ASSERT_EQUAL_INT(4, choose_level(&car, 10000));
}

/* A REQ naming the held rung's round itself: settle leaves it held, and
 * s_answer's own rx_score of the REQ measures it -- once, not twice. */
void test_a_req_for_the_held_round_is_scored_by_the_req_alone(void)
{
    car.rung[5].probe_at = 7000;
    car.rx_mk = 9; car.req_mk = 10; car.req_lv = 5; car.req_n = 1;   /* a round I never had */
    s_settle_probe(&car, 10000, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[5].rounds);
    TEST_ASSERT_TRUE(car.rung[5].probe_at == 7000);
}

/* Rung 7 is 64-QAM on BW2300 and BW2750 only: a control frame naming it on a
 * BW500 session is dropped as corrupt, as one naming a level past the
 * field would be, and the same frame on BW2300 is taken (#747 review). */
void test_a_level_7_control_frame_is_dropped_on_bw500(void)
{
    msg_t m, got;
    uint8_t b[CAR_POLL_BYTES];
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.level = 7; m.n = 1; m.gap = -1; m.snr_db = 20.0f;
    for (int o = 0; o < CAR_WIN; o++) m.need[o] = FB_UNSEEN;
    encode_ctl(&m, b);
    car_set_bandwidth(&car, 2300, MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &got));
    TEST_ASSERT_EQUAL_INT(7, got.level);
    car_set_bandwidth(&car, 500, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_FALSE(decode_ctl(&car, b, sizeof(b), &got));
    m.level = 6;                              /* BW500's top is still taken */
    encode_ctl(&m, b);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &got));
    m.level = 1; m.h_level = 7; m.h_n = 1;   /* nor 7 in the second field */
    encode_ctl(&m, b);
    TEST_ASSERT_FALSE(decode_ctl(&car, b, sizeof(b), &got));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_lost_first_round_does_not_probe_up);
    RUN_TEST(test_a_delivered_round_still_probes_up);
    RUN_TEST(test_a_lost_poll_leaves_the_rung_untried);
    RUN_TEST(test_a_lost_probe_is_scored_when_the_next_round_comes);
    RUN_TEST(test_a_req_for_the_held_round_is_scored_by_the_req_alone);
    RUN_TEST(test_an_unmeasured_start_follows_a_higher_reading);
    RUN_TEST(test_a_level_7_control_frame_is_dropped_on_bw500);
    return UNITY_END();
}
