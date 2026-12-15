/* tests/sim/test_car_drop_rung.c -- a round that loses more than half of its
 * frames sends the next one a rung lower (rx_next), the frames lost before
 * the last one heard counted (rx_round_sent).  Includes carousel.c for its
 * statics.
 *
 * On air, N3JXB <- K7EK, 80 m, 2026-12-10 05:42-05:45Z: DATAC1 asked for
 * three minutes while most of it was lost; rounds of 4 and 5 that brought
 * only their last frame read as 1 of 1.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

#define LV 4
static car_t car;
static const uint64_t T0 = 1000000;      /* my poll's end */
static int poll_n;                       /* the frames the answering poll asks for */

/* S, its rung LV delivering and the one it would choose, a round of five
 * asked for on it. */
void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    car_init(&car, &io, LV, LV);
    car.master = false;
    car.polls = 1;
    car.snr_valid = true;
    car.snr_ema = car.snr_last = level_min_db(&car, LV) + 0.5f;
    car.rung[LV].sent = 10; car.rung[LV].lost = 0; car.rung[LV].p_ok = 1.0;
    car.rung[LV].rounds = 3; car.rung[LV].round_at = 1;
    for (int up = LV + 1; up < CAR_NLEVELS; up++) {   /* measured, out */
        car.rung[up].sent = 4; car.rung[up].lost = 4; car.rung[up].dead_run = 4;
        car.rung[up].rounds = 2; car.rung[up].round_at = 1; car.rung[up].probe_at = T0;
        car.rung[up].backoff_ms = DEAD_PROBE_MAX_MS;
    }
    car.poll_level = car.rx_level = car.round_lv = LV;
    car.poll_n = 5;
    car.peer_unopened = true;            /* more to come */
    car.s_tx_end = T0;
}
void tearDown(void) {}

/* A round of `sent` frames starting as my poll ends, the ones in `heard` (bit
 * i: frame i) decoded.  Returns the rung of the poll that answers it. */
static int round_then_poll(int sent, unsigned heard)
{
    uint64_t gap = burst_gap_ms(&car, LV), per = level_air(&car, LV) + gap, start = T0 + 1000;
    for (int i = 0; i < sent; i++) {
        if (!(heard & (1u << i))) continue;
        msg_t m;
        memset(&m, 0, sizeof(m));
        m.left = sent - 1 - i;
        rx_frame(&car, &m, LV, true);
    }
    uint64_t end = start + (uint64_t)sent * per - gap;
    car.anc.on = true; car.anc.kind = ANC_ROUND; car.anc.eh = end + TAIL_MS;
    TEST_ASSERT_EQUAL_INT_MESSAGE(LV, choose_level(&car, end), "the ladder alone stays on the rung");
    int lv = -1, n = 0;
    int kind = rx_next(&car, end, &lv, &n);
    poll_n = n;
    return kind == KD_POLL ? lv : LV;    /* a pattern asks for the same again */
}

/* Lost between two heard: the first frame heard counted them. */
void test_lost_in_the_middle_drops_a_rung(void)
{
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(5, 0x11));
}

/* Only the last heard, as on air: the round's time says five were sent. */
void test_only_the_last_frame_heard_drops_a_rung(void)
{
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(5, 0x10));
}

/* The tail lost. */
void test_only_the_first_frame_heard_drops_a_rung(void)
{
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(5, 0x01));
}

/* Five asked for, one sent and heard: nothing was lost. */
void test_a_short_round_heard_whole_stays(void)
{
    TEST_ASSERT_EQUAL_INT(LV, round_then_poll(1, 0x1));
}

void test_half_lost_stays(void)
{
    TEST_ASSERT_EQUAL_INT(LV, round_then_poll(4, 0x9));
}

/* One of two is what a probe or a short message loses by chance. */
void test_a_round_of_two_is_too_short_to_judge(void)
{
    car.poll_n = 2;
    TEST_ASSERT_EQUAL_INT(LV, round_then_poll(2, 0x2));
}

/* Nothing heard: my poll may be what was lost. */
void test_nothing_heard_stays(void)
{
    car.round_frames = 5;
    TEST_ASSERT_EQUAL_INT(LV, round_then_poll(5, 0));
}

/* The rung's score takes the round as before: the ladder is tuned to it. */
void test_the_score_is_unchanged(void)
{
    round_then_poll(5, 0x11);
    TEST_ASSERT_EQUAL_INT(2, rx_round_size(&car, car.anc.eh));
    TEST_ASSERT_EQUAL_INT(5, rx_round_sent(&car, car.anc.eh));
}

/* The rung below, not measured yet, has earned one frame: the drop asks it
 * for a round as long as the one lost, not a probe (on air, 15 Dec 2026, a
 * probe of one frame and the next poll back up, three drops of four). */
void test_the_drop_asks_for_a_whole_round(void)
{
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(5, 0x11));
    TEST_ASSERT_EQUAL_INT(5, poll_n);
}

/* ...no more than a keydown of the rung below holds. */
void test_the_drop_round_fits_a_keydown(void)
{
    car.poll_n = 30;
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(30, 0x1));
    TEST_ASSERT_EQUAL_INT(keydown_cap(&car, LV - 1), poll_n);
}

/* A rung below that has earned more than the round lost keeps its own. */
void test_a_measured_rung_below_keeps_its_round(void)
{
    car.rung[LV - 1].sent = 10; car.rung[LV - 1].lost = 0; car.rung[LV - 1].p_ok = 1.0;
    car.rung[LV - 1].rounds = 3; car.rung[LV - 1].round_at = 1;
    int want = level_earned(&car, LV - 1);
    TEST_ASSERT_TRUE(want > 5);
    TEST_ASSERT_EQUAL_INT(LV - 1, round_then_poll(5, 0x11));
    if (want > keydown_cap(&car, LV - 1)) want = keydown_cap(&car, LV - 1);
    TEST_ASSERT_EQUAL_INT(want, poll_n);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_lost_in_the_middle_drops_a_rung);
    RUN_TEST(test_only_the_last_frame_heard_drops_a_rung);
    RUN_TEST(test_only_the_first_frame_heard_drops_a_rung);
    RUN_TEST(test_a_short_round_heard_whole_stays);
    RUN_TEST(test_half_lost_stays);
    RUN_TEST(test_a_round_of_two_is_too_short_to_judge);
    RUN_TEST(test_nothing_heard_stays);
    RUN_TEST(test_the_score_is_unchanged);
    RUN_TEST(test_the_drop_asks_for_a_whole_round);
    RUN_TEST(test_the_drop_round_fits_a_keydown);
    RUN_TEST(test_a_measured_rung_below_keeps_its_round);
    return UNITY_END();
}
