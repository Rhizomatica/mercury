/* tests/sim/test_car_rung7.c -- [arq] rung7: off, a receiver never asks for
 * rung 7 (64-QAM), however well rung 6 delivers; on, it climbs to it.  Either
 * way a sender sends rung 7 when the peer asks for it: the switch is the
 * receiver's own, nothing on the wire.  Includes carousel.c for its statics.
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
    io.pattern = no_pattern;
    car_init(&car, &io, 6, 6);
    car.snr_valid = true; car.snr_ema = car.snr_last = 28.0f; car.snr_ms = 1;
}
void tearDown(void) { car_set_rung7(false); }

/* One round of n frames on lv, all delivered, as a receiver scores it. */
static void score(int lv, int n)
{
    car.poll_level = lv; car.poll_n = n;
    car.round_lv = lv; car.round_seen = n; car.round_frames = n; car.rx_tail = true;
    rx_score(&car, lv, n, 10000 + 5000 * car.polls);
    car.polls++;
}

/* The rung the receiver asks for over 40 rounds, each on what it asked for
 * and delivered whole: the highest. */
static int highest_asked(void)
{
    int top = 0;
    for (int i = 0; i < 40; i++)
    {
        int lv = choose_level(&car, 10000 + 5000 * car.polls);
        if (lv > top) top = lv;
        score(lv, lv == 7 ? 1 : 4);
    }
    return top;
}

void test_off_never_asks_for_rung_7(void)
{
    TEST_ASSERT_EQUAL_INT(7, car.max_level);       /* BW2300: the session has it */
    TEST_ASSERT_EQUAL_INT(6, highest_asked());
}

void test_on_climbs_to_rung_7(void)
{
    car_set_rung7(true);
    TEST_ASSERT_EQUAL_INT(7, highest_asked());
}

/* A rung 7 measured before (the setting turned off mid-session, say) is not
 * picked by the argmax either. */
void test_off_ignores_a_measured_rung_7(void)
{
    score(6, 4);
    car_set_rung7(true);
    score(7, 1);
    score(7, 1);
    car_set_rung7(false);
    TEST_ASSERT_TRUE(best_level(&car, NULL) <= 6);
    TEST_ASSERT_TRUE(choose_level(&car, 10000 + 5000 * car.polls) <= 6);
}

/* Sending: a peer that asks for rung 7 gets it, the switch off or on; the
 * session's top (BW500: 6) still caps it. */
void test_a_poll_for_rung_7_is_answered_on_rung_7(void)
{
    TEST_ASSERT_EQUAL_INT(7, cap_tx(&car, 7));
    car_set_rung7(true);
    TEST_ASSERT_EQUAL_INT(7, cap_tx(&car, 7));
    car_set_max_level(&car, car_max_level_for_bw(500));
    TEST_ASSERT_EQUAL_INT(6, cap_tx(&car, 7));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_never_asks_for_rung_7);
    RUN_TEST(test_on_climbs_to_rung_7);
    RUN_TEST(test_off_ignores_a_measured_rung_7);
    RUN_TEST(test_a_poll_for_rung_7_is_answered_on_rung_7);
    return UNITY_END();
}
