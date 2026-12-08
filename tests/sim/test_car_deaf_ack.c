/* tests/sim/test_car_deaf_ack.c -- where a receiver listens after its last
 * ack when it hears the sender below the control mode.  Includes carousel.c
 * for its statics.
 *
 * On air (K7EK -> VE4KLM, 2026-12-04 23:09Z; K7EK -> KG9NI, 19:57Z) the
 * receiver's "done" ack carried ctl_deaf, so K7EK's next polls went on the
 * MFSK floor, but the receiver's payload decoder stayed on MFSK2K, the rung
 * of its last poll, and it heard none of them until its 90 s fallback.
 * The sender, on that ack, sends its next round at the floor too.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static int bound_mode;
static int binds;

static void io_keydown(void *ctx, const car_frame_t *frames, int n) { (void)ctx; (void)frames; (void)n; }
static void io_bind_rx(void *ctx, int mode) { (void)ctx; bound_mode = mode; binds++; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown;
    io.bind_rx = io_bind_rx;
    io.pattern = io_pattern;
    car_init(&car, &io, 1, 1);
    car.master = false;
    car.peer_short = true;
    car.s_prev_lv = 1;
    /* My last poll asked for M's round on MFSK2K, and it came there. */
    car.poll_level = 1; car.poll_n = 1;
    bind_rx(&car, 1);
    binds = 0;
}
void tearDown(void) {}

/* The KD_DONE answer, as s_answer sends it. */
static void ack_done(void)
{
    car.name_lv = s_idle_rung(&car, 1000);
    send_poll(&car, 0, 0, 0);
}

void test_deaf_receiver_listens_at_the_floor_after_its_ack(void)
{
    car.ctl_deaf = CAR_DEAF_SNR;
    car.snr_valid = true; car.snr_ema = car.snr_last = -10.9f; car.snr_ms = 1;
    ack_done();
    TEST_ASSERT_EQUAL_INT(0, car.rx_level);
    TEST_ASSERT_EQUAL_INT(0, car.poll_level);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 0), bound_mode);
    TEST_ASSERT_EQUAL_INT(1, binds);
}

/* Deaf by lost control (CAR_DEAF_LOSS) too: the ack says ctl_deaf all the same. */
void test_deaf_by_loss_receiver_listens_at_the_floor(void)
{
    car.ctl_deaf = CAR_DEAF_LOSS;
    ack_done();
    TEST_ASSERT_EQUAL_INT(0, car.rx_level);
}

/* Hearing M above the control mode, the ack leaves the decoder where it is
 * (or on the rung it names): M's control comes on the control mode. */
void test_receiver_not_deaf_stays_off_the_floor(void)
{
    car.ctl_deaf = 0;
    car.snr_valid = true; car.snr_ema = car.snr_last = 3.0f; car.snr_ms = 1;
    ack_done();
    TEST_ASSERT_TRUE(car.rx_level > 0);
}

/* Without patterns the floor polls on the control mode like any rung: nothing moves. */
void test_no_pattern_capability_stays(void)
{
    car.io.pattern = NULL;
    car.ctl_deaf = CAR_DEAF_SNR;
    ack_done();
    TEST_ASSERT_EQUAL_INT(1, car.rx_level);
    TEST_ASSERT_EQUAL_INT(0, binds);
}

/* M's half: a deaf S's ack naming nothing says it listens at the floor, where
 * M's control already goes; M's next round goes there too.  Kept on MFSK2K, a
 * message written after the ack went where S no longer listened. */
static void m_ack(uint8_t peer_deaf)
{
    car.master = true;
    car.tx_level = 1; car.tx_n = 3; car.last_lv = 1; car.ok_lv = 1;
    car.peer_ctl_deaf = peer_deaf;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.n = 0; m.level = 0;
    m.snr_db = NAN;                               /* no reading */
    m_on_ctl(&car, 1000, &m);
}

void test_sender_follows_a_deaf_receivers_ack_to_the_floor(void)
{
    m_ack(CAR_DEAF_SNR);
    TEST_ASSERT_EQUAL_INT(0, car.tx_level);
    TEST_ASSERT_EQUAL_INT(0, car.ok_lv);
    TEST_ASSERT_EQUAL_INT(1, car.tx_n);
}

void test_sender_keeps_its_rung_on_a_hearing_receivers_ack(void)
{
    m_ack(0);
    TEST_ASSERT_EQUAL_INT(1, car.tx_level);
    TEST_ASSERT_EQUAL_INT(1, car.ok_lv);
}

void test_sender_without_patterns_keeps_its_rung(void)
{
    car.io.pattern = NULL;
    m_ack(CAR_DEAF_SNR);
    TEST_ASSERT_EQUAL_INT(1, car.tx_level);
}

/* A deaf S that asked for a rung still hears M's control on the floor.  M,
 * its turn quantum spent, polls there instead of sending that round (K7EK ->
 * KG9NI, 7 Dec 2026 20:28Z: the poll was lost with the decoder on PSK3). */
void test_deaf_receiver_on_a_probe_rung_listens_at_the_floor_too(void)
{
    car.ctl_deaf = CAR_DEAF_HARD;
    send_poll(&car, 2, 1, 0);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 2), bound_mode);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 0), car_floor_listen_mode(&car));
}

/* Nothing beside a payload decoder already on the floor, for a receiver that
 * hears the control mode, or without patterns. */
void test_no_floor_listener_where_not_needed(void)
{
    car.ctl_deaf = CAR_DEAF_HARD;
    bind_rx(&car, 0);
    TEST_ASSERT_EQUAL_INT(0, car_floor_listen_mode(&car));
    bind_rx(&car, 2);
    car.ctl_deaf = 0;
    TEST_ASSERT_EQUAL_INT(0, car_floor_listen_mode(&car));
    car.ctl_deaf = CAR_DEAF_HARD;
    car.io.pattern = NULL;
    TEST_ASSERT_EQUAL_INT(0, car_floor_listen_mode(&car));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_deaf_receiver_listens_at_the_floor_after_its_ack);
    RUN_TEST(test_deaf_by_loss_receiver_listens_at_the_floor);
    RUN_TEST(test_receiver_not_deaf_stays_off_the_floor);
    RUN_TEST(test_no_pattern_capability_stays);
    RUN_TEST(test_sender_follows_a_deaf_receivers_ack_to_the_floor);
    RUN_TEST(test_sender_keeps_its_rung_on_a_hearing_receivers_ack);
    RUN_TEST(test_sender_without_patterns_keeps_its_rung);
    RUN_TEST(test_deaf_receiver_on_a_probe_rung_listens_at_the_floor_too);
    RUN_TEST(test_no_floor_listener_where_not_needed);
    return UNITY_END();
}
