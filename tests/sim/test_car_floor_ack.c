/* tests/sim/test_car_floor_ack.c -- an ack from the floor that names a rung
 * for the sender's next short message (s_idle_rung).  Includes carousel.c
 * for its statics.
 *
 * The receiver binds the rung it names, but keeps its fallback at the floor
 * and arms CAR_T_W: its ack lost, the sender sends its next round on the
 * floor (specs/rungs/FloorFallback.tla, WastedF).  The sender takes the
 * rung with no fallback (ok_lv -1): its round there lost, it asks, which the
 * receiver decodes on any rung, rather than send blind on the floor where
 * the receiver may not be listening (one lost frame: 117.7 s for a 30-byte
 * message, 38.6 s before; sim, cliff:-4 bidir).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static int named;                   /* the rung the last ack named */

static size_t pending;              /* my application's bytes waiting */

static void io_keydown(void *ctx, const car_frame_t *frames, int n) { (void)ctx; (void)frames; (void)n; }
static size_t io_tx_pending(void *ctx) { (void)ctx; return pending; }
static size_t io_tx_read(void *ctx, uint8_t *buf, size_t max) { (void)ctx; (void)buf; (void)max; return 0; }
static void io_bind_rx(void *ctx, int mode) { (void)ctx; (void)mode; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown;
    io.bind_rx = io_bind_rx;
    io.pattern = io_pattern;
    io.tx_pending = io_tx_pending;
    pending = 0;
    (void)io_tx_read;
    car_init(&car, &io, 1, 1);
    car.peer_short = true;
    car.peer_last_msg = 30;
}
void tearDown(void) {}

/* S's KD_DONE answer, as s_answer sends it, to M's round (or a REQ about
 * one) on round_lv; my reading clears a rung above the floor. */
static void ack_for(int round_lv)
{
    car.master = false;
    car.snr_valid = true; car.snr_ema = car.snr_last = 12.0f; car.snr_ms = 1;
    named = car.name_lv = s_idle_rung(&car, 1000);
    send_poll(&car, 0, 0, 0);
    s_floor_ack(&car, named, round_lv);
}

void test_receiver_names_a_rung_from_the_floor(void)
{
    car.s_prev_lv = 0; bind_rx(&car, 0);
    ack_for(0);
    TEST_ASSERT_TRUE(named > 0);
    TEST_ASSERT_EQUAL_INT(named, car.rx_level);
}

/* Its fallback stays at the floor, armed for M's next turn. */
void test_receiver_keeps_its_fallback_at_the_floor(void)
{
    car.s_prev_lv = 0; bind_rx(&car, 0);
    ack_for(0);
    TEST_ASSERT_EQUAL_INT(0, car.s_prev_lv);
    TEST_ASSERT_TRUE(car.s_asked_new);
}

/* A caller can yield its turn before it hears the floor ACK. */
static void poll_after_floor_ack(bool has_data)
{
    car.s_prev_lv = 0;
    bind_rx(&car, 0);
    ack_for(0);
    car_on_tx_done(&car, 2000);
    TEST_ASSERT_TRUE(car.deadline[CAR_T_W] > 3000);
    msg_t poll = { .type = M_POLL, .n = 1, .level = 1, .has_data = has_data };
    s_on_ctl(&car, 3000, &poll, ARQ_CONTROL_MODE);
    car_on_time(&car, car.deadline[CAR_T_S]);
    car_on_tx_done(&car, 12000);
}

void test_poll_with_data_rearms_floor_fallback_after_reply(void)
{
    poll_after_floor_ack(true);
    TEST_ASSERT_TRUE(car.deadline[CAR_T_W] > 12000);
    TEST_ASSERT_EQUAL_INT(named, car.rx_level);
    car_on_time(&car, car.deadline[CAR_T_W]);
    TEST_ASSERT_EQUAL_INT(0, car.rx_level);
    TEST_ASSERT_EQUAL_INT(0, car.rung[named].rounds);
}

void test_poll_without_data_keeps_the_named_rung(void)
{
    poll_after_floor_ack(false);
    TEST_ASSERT_EQUAL_UINT64(0, car.deadline[CAR_T_W]);
    TEST_ASSERT_EQUAL_INT(named, car.rx_level);
}

/* Only a standalone poll during the watch for a floor ack can renew it.
 * Check before the reply, which can make a new decision of its own. */
static void check_no_renewal(uint64_t watch, int asked, int previous, int following)
{
    car.master = false;
    bind_rx(&car, 2);
    car.s_prev_lv = previous;
    car.poll_n = asked;
    car.deadline[CAR_T_W] = watch;
    msg_t poll = { .type = M_POLL, .n = 1, .level = 1, .has_data = true,
                   .h_n = following, .h_level = 2 };
    s_on_ctl(&car, 3000, &poll, ARQ_CONTROL_MODE);
    TEST_ASSERT_FALSE(car.s_asked_new);
    TEST_ASSERT_EQUAL_UINT64(0, car.deadline[CAR_T_W]);
}

void test_poll_does_not_restart_a_cleared_watch(void) { check_no_renewal(0, 0, 0, 0); }
void test_poll_does_not_renew_a_probe(void) { check_no_renewal(4000, 1, 0, 0); }
void test_poll_does_not_renew_an_above_floor_fallback(void) { check_no_renewal(4000, 0, 1, 0); }
void test_poll_with_a_round_does_not_renew_the_watch(void) { check_no_renewal(4000, 0, 0, 1); }

/* The same ack again, answering M's REQ after the first was lost: I am on
 * the rung already, and the fallback is still the floor. */
void test_a_repeated_floor_ack_keeps_the_fallback_at_the_floor(void)
{
    car.s_prev_lv = 0; bind_rx(&car, 0);
    ack_for(0);
    car.s_asked_new = false;
    ack_for(0);                              /* answering M's REQ about its floor round */
    TEST_ASSERT_EQUAL_INT(0, car.s_prev_lv);
    TEST_ASSERT_TRUE(car.s_asked_new);
}

/* Answering M's REQ about a round of its on the floor: from the floor by
 * the REQ's rung, not by the rung of the last round I decoded. */
void test_an_ack_answering_a_req_about_a_floor_round_is_from_the_floor(void)
{
    car.master = false;
    car.snr_valid = true; car.snr_ema = car.snr_last = 12.0f; car.snr_ms = 1;
    car.s_prev_lv = 0; car.poll_level = 1; bind_rx(&car, 1);
    car.round_lv = 1;                        /* my last round decoded, earlier */
    car.req_lv = 0; car.req_n = 0; car.req_mk = car.rx_mk;
    car.status_seen = true;                  /* all of M's delivered: the answer is an ack */
    s_answer(&car, 1000, true);
    TEST_ASSERT_EQUAL_INT(0, car.poll_n);
    TEST_ASSERT_TRUE(car.rx_level > 0);
    TEST_ASSERT_EQUAL_INT(0, car.s_prev_lv);
    TEST_ASSERT_TRUE(car.s_asked_new);
}

/* Above the floor the ack's rung is the fallback, unarmed, as before. */
void test_an_ack_above_the_floor_moves_the_fallback(void)
{
    car.s_prev_lv = 1; car.poll_level = 1; bind_rx(&car, 1);
    ack_for(1);
    TEST_ASSERT_TRUE(named > 0);
    TEST_ASSERT_EQUAL_INT(named, car.s_prev_lv);
    TEST_ASSERT_FALSE(car.s_asked_new);
}

/* M: S's ack naming rung lv for my next round, my last round on last_lv. */
static void m_named(int last_lv, int lv)
{
    car.master = true;
    car.tx_level = last_lv; car.tx_n = 1; car.last_lv = last_lv; car.ok_lv = last_lv;
    car.m_kind = KD_ROUND;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.n = 0; m.level = lv; m.short_rung = 1;
    m.snr_db = NAN;
    m_on_ctl(&car, 1000, &m);
}

/* From the floor: the rung, and no fallback -- a round lost there is asked about. */
void test_sender_takes_a_floor_named_rung_without_a_fallback(void)
{
    m_named(0, 1);
    TEST_ASSERT_EQUAL_INT(1, car.tx_level);
    TEST_ASSERT_EQUAL_INT(-1, car.ok_lv);
    car.last_lv = 1;                         /* my round went there, and drew nothing */
    TEST_ASSERT_FALSE(fall_back_unconfirmed(&car));
    TEST_ASSERT_EQUAL_INT(1, car.tx_level);
}

/* Above the floor the named rung is the fallback, as before. */
void test_sender_takes_a_rung_named_above_the_floor_as_its_fallback(void)
{
    m_named(2, 1);
    TEST_ASSERT_EQUAL_INT(1, car.tx_level);
    TEST_ASSERT_EQUAL_INT(1, car.ok_lv);
}

/* The watch fires after an ack: M may have had nothing to send, so the rung
 * named is not scored as a lost probe -- one silence there would hold it at
 * half its rate for the rest of the session. */
void test_the_watch_after_an_ack_scores_no_probe(void)
{
    car.s_prev_lv = 0; bind_rx(&car, 0);
    ack_for(0);
    car.heard_ms = 900;
    car.deadline[CAR_T_W] = 1000;
    car_on_time(&car, 1000);
    TEST_ASSERT_EQUAL_INT(0, car.rx_level);
    TEST_ASSERT_EQUAL_UINT64(0, car.rung[named].probe_at);
    TEST_ASSERT_EQUAL_INT(0, car.rung[named].rounds);
}

/* With data of my own I answer M's floor round both ways (s_answer_both):
 * an ack there that names a rung is from the floor too. */
void test_an_ack_answering_both_ways_is_from_the_floor(void)
{
    car.master = false;
    car.snr_valid = true; car.snr_ema = car.snr_last = 12.0f; car.snr_ms = 1;
    car.s_prev_lv = 1; bind_rx(&car, 0);
    car.round_lv = 0; car.round_frames = 0;
    car.status_seen = true;                  /* all of M's delivered: the answer is an ack */
    pending = 100;
    s_answer_both(&car, 1000);
    TEST_ASSERT_TRUE(car.rx_level > 0);
    TEST_ASSERT_EQUAL_INT(0, car.s_prev_lv);
    TEST_ASSERT_TRUE(car.s_asked_new);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_receiver_names_a_rung_from_the_floor);
    RUN_TEST(test_poll_with_data_rearms_floor_fallback_after_reply);
    RUN_TEST(test_poll_without_data_keeps_the_named_rung);
    RUN_TEST(test_poll_does_not_restart_a_cleared_watch);
    RUN_TEST(test_poll_does_not_renew_a_probe);
    RUN_TEST(test_poll_does_not_renew_an_above_floor_fallback);
    RUN_TEST(test_poll_with_a_round_does_not_renew_the_watch);
    RUN_TEST(test_receiver_keeps_its_fallback_at_the_floor);
    RUN_TEST(test_a_repeated_floor_ack_keeps_the_fallback_at_the_floor);
    RUN_TEST(test_an_ack_answering_a_req_about_a_floor_round_is_from_the_floor);
    RUN_TEST(test_an_ack_above_the_floor_moves_the_fallback);
    RUN_TEST(test_sender_takes_a_floor_named_rung_without_a_fallback);
    RUN_TEST(test_sender_takes_a_rung_named_above_the_floor_as_its_fallback);
    RUN_TEST(test_the_watch_after_an_ack_scores_no_probe);
    RUN_TEST(test_an_ack_answering_both_ways_is_from_the_floor);
    return UNITY_END();
}
