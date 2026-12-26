/* tests/sim/test_car_drop_rung.c -- a round that loses more than half of its
 * frames sends the next one a rung lower (rx_next), the frames lost before
 * the last one heard counted (rx_round_size), in its score and in the
 * answer too.  Includes carousel.c for its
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
static void no_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

/* A round of `sent` frames starting as my poll ends, the ones in `heard` (bit
 * i: frame i) decoded.  Returns its end. */
static uint64_t feed_round(int sent, unsigned heard)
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
    return end;
}

/* ...and the rung of the poll that answers it. */
static int round_then_poll(int sent, unsigned heard)
{
    uint64_t end = feed_round(sent, heard);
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

/* One frame of five, the last: 1 of 5 in the rung's score, not 1 of 1. */
void test_the_score_counts_the_frames_lost_before_the_last(void)
{
    round_then_poll(5, 0x10);
    double sent = car.rung[LV].sent, lost = car.rung[LV].lost;
    rx_measure(&car, LV, car.anc.eh);
    TEST_ASSERT_EQUAL_FLOAT(LV_DECAY * sent + 5, car.rung[LV].sent);
    TEST_ASSERT_EQUAL_FLOAT(LV_DECAY * lost + 4, car.rung[LV].lost);
}

/* A round that lost one of its frames, no more than the last poll told: the
 * pattern that answers it is a BREAK, not the ACK of a whole round. */
static int answer(int sent, unsigned heard)
{
    car.io.pattern = no_pattern;
    car.polled_loss = 0.3;
    feed_round(sent, heard);
    int lv, n;
    car.poll_n = poll_size(&car, LV, car.anc.eh);      /* the same again */
    return rx_next(&car, car.anc.eh, &lv, &n);
}

void test_a_round_that_lost_its_first_frame_is_no_ack(void)
{
    int n = poll_size(&car, LV, T0);
    TEST_ASSERT_EQUAL_INT(KD_PATTERN_BREAK, answer(n, (1u << n) - 2));
}

void test_a_round_heard_whole_is_an_ack(void)
{
    int n = poll_size(&car, LV, T0);
    TEST_ASSERT_EQUAL_INT(KD_PATTERN_ACK, answer(n, (1u << n) - 1));
}

/* The sender goes on after a BREAK as after an ACK. */
void test_a_break_is_credited_as_an_ack(void)
{
    static const int kind[] = { CAR_PATTERN_ACK, CAR_PATTERN_BREAK };
    for (int i = 0; i < 2; i++) {
        car.nsb = 1; car.sb[0].need = 20; car.sb[0].round_sent = 12;
        car.tx_loss = 0.5; car.pat_waiting = true;
        TEST_ASSERT_TRUE(tx_on_pattern(&car, kind[i]));
        TEST_ASSERT_EQUAL_INT(8, car.sb[0].need);
    }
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

/* Only the first PSK3 frame of six decoded. Five 440 ms budget
 * margins put S outside M's slot even at zero decode latency. */
void test_round_anchor_counts_samples_not_the_scheduling_margin(void)
{
    msg_t m = { .poll_id = 5, .left = 5 };
    car.io.burst_ms = arq_protocol_burst_ms;
    car.rx_level = 2;
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_PSK3, lmode(&car, 2));
    s_on_data(&car, T0, &m, 2);
    uint64_t end = T0 + 5 * (3860 + 100) + TAIL_MS;
    TEST_ASSERT_EQUAL_UINT64(end + TG_MS, car.deadline[CAR_T_S]);
    TEST_ASSERT_EQUAL_UINT64(4300, level_air(&car, 2));   /* M's budget unchanged */
    car.master = true;
    TEST_ASSERT_EQUAL_UINT64(5 * (4300 + 100), after_frame_ms(&car, 2, 5));
}

void test_separate_poll_counts_one_chain_gap_then_the_round(void)
{
    msg_t m = { .type = M_POLL, .poll_id = 5, .h_n = 3, .h_level = LV };
    car.io.burst_ms = arq_protocol_burst_ms;
    s_on_ctl(&car, T0, &m, ARQ_CONTROL_MODE);
    uint64_t end = T0 + CHAIN_GAP_MS + 3 * 4400 + 2 * 100 + TAIL_MS;
    TEST_ASSERT_EQUAL_UINT64(end + TG_MS, car.deadline[CAR_T_S]);
}

void test_inline_poll_counts_only_the_bursts_left(void)
{
    msg_t m = { .type = M_POLL, .poll_id = 5, .h_n = 3, .h_level = LV };
    uint8_t bytes[FRAME_HDR + INLINE_CTL] = { 2 << 4, 5 << 4, CTL_SEG_K1 >> 3,
                                             (CTL_SEG_K1 & 7) << 5, 0x80 };
    encode_ctl(&m, bytes + FRAME_HDR + SEG_HDR);
    car.io.burst_ms = arq_protocol_burst_ms;
    car_on_frame(&car, T0 + 100, bytes, sizeof(bytes), lmode(&car, LV), false, 6.0f, 100);
    TEST_ASSERT_EQUAL_INT(ANC_BOTH, car.anc.kind);
    uint64_t end = T0 + 2 * (4400 + 100) + TAIL_MS;
    TEST_ASSERT_EQUAL_UINT64(end + TG_MS, car.deadline[CAR_T_S]);
}

/* S counts M's round in the bursts M queued, not in frame budgets: every
 * round a rung can hold, any one run of it heard, on each ladder, M keying
 * from its guard and head after my poll up to 0.7 s later. */
void test_the_round_fit_counts_the_bursts_queued(void)
{
    static const int bw[] = { 500, 2300, 2750 };
    car.io.burst_ms = arq_protocol_burst_ms;
    for (int w = 0; w < 3; w++) {
        car.ladder = ladder_for_bw(bw[w]);
        for (int lv = 1; lv <= ladder_top(&car); lv++) {
            uint64_t burst = arq_protocol_burst_ms(lmode(&car, lv)), gap = burst_gap_ms(&car, lv);
            int cap = peer_keydown_cap(&car, lv);
            car.rx_level = car.poll_level = car.round_lv = lv;
            for (uint64_t turn = TURN_G_MS + 110; turn <= TURN_G_MS + 810; turn += 100)
                for (int n = 1; n <= cap; n++)
                    for (int a = 0; a < n; a++)
                        for (int b = a; b < n; b++) {
                            car.anc.on = false;
                            car.poll_n = cap;
                            for (int i = a; i <= b; i++) {
                                msg_t m = { .poll_id = 5, .left = n - 1 - i };
                                s_on_data(&car, T0 + turn + (uint64_t)(i + 1) * burst + (uint64_t)i * gap, &m, lv);
                            }
                            char what[96];
                            snprintf(what, sizeof(what), "bw %d lv %d turn %d: %d sent, %d-%d heard",
                                     bw[w], lv, (int)turn, n, a, b);
                            TEST_ASSERT_EQUAL_INT_MESSAGE(n, rx_round_size(&car, 0), what);
                        }
        }
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_round_anchor_counts_samples_not_the_scheduling_margin);
    RUN_TEST(test_separate_poll_counts_one_chain_gap_then_the_round);
    RUN_TEST(test_inline_poll_counts_only_the_bursts_left);
    RUN_TEST(test_the_round_fit_counts_the_bursts_queued);
    RUN_TEST(test_lost_in_the_middle_drops_a_rung);
    RUN_TEST(test_only_the_last_frame_heard_drops_a_rung);
    RUN_TEST(test_only_the_first_frame_heard_drops_a_rung);
    RUN_TEST(test_a_short_round_heard_whole_stays);
    RUN_TEST(test_half_lost_stays);
    RUN_TEST(test_a_round_of_two_is_too_short_to_judge);
    RUN_TEST(test_nothing_heard_stays);
    RUN_TEST(test_the_score_counts_the_frames_lost_before_the_last);
    RUN_TEST(test_a_round_that_lost_its_first_frame_is_no_ack);
    RUN_TEST(test_a_round_heard_whole_is_an_ack);
    RUN_TEST(test_a_break_is_credited_as_an_ack);
    RUN_TEST(test_the_drop_asks_for_a_whole_round);
    RUN_TEST(test_the_drop_round_fits_a_keydown);
    RUN_TEST(test_a_measured_rung_below_keeps_its_round);
    return UNITY_END();
}
