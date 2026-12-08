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

static car_frame_t keyed;           /* the first frame of the last keydown */
static void io_keydown(void *ctx, const car_frame_t *frames, int n) { (void)ctx; if (n) keyed = frames[0]; }
static size_t io_tx_pending(void *ctx) { (void)ctx; return 4000; }
static size_t io_tx_read(void *ctx, uint8_t *buf, size_t max) { (void)ctx; memset(buf, 0x55, max); return max; }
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

/* M, with data of its own, hears S -- deaf to the control mode -- ask for its
 * round on rung 2 and say it has data too. */
static void master_polled_by_a_deaf_receiver(void)
{
    car.master = true;
    car.s_prev_lv = -1;                          /* as car_init leaves M */
    car.io.tx_pending = io_tx_pending;
    car.io.tx_read = io_tx_read;
    car.peer_ctl_deaf = CAR_DEAF_HARD;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.level = 2; m.n = 1; m.has_data = true;
    m_on_ctl(&car, 1000, &m);
}

static void master_keys(int kind)
{
    car.plan = kind; car.plan_lv = 2; car.plan_n = 1;
    m_key_plan(&car);
}

/* K7EK -> KG9NI, 7 Dec 2026 20:28Z: M's turn quantum is spent, so it polls for
 * S's data instead of sending the round S asked for -- where S listens. */
void test_master_polls_a_deaf_receiver_on_the_rung_it_asked_for(void)
{
    master_polled_by_a_deaf_receiver();
    car.phase_start = 0;
    m_decide_send(&car, 10000000);
    TEST_ASSERT_EQUAL_INT(KD_POLL, car.plan);
    m_key_plan(&car);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 2), keyed.mode);
    TEST_ASSERT_EQUAL_INT(mode_payload(lmode(&car, 2)), keyed.len);
    TEST_ASSERT_EQUAL_UINT8(CTL_FLOOR_MARK, keyed.bytes[0]);

    /* ...and S, its decoder there, takes it as M's poll. */
    static car_t s;
    car_io_t io = car.io;
    car_init(&s, &io, 2, 2);
    s.ctl_deaf = CAR_DEAF_HARD;
    s.poll_level = 2; s.poll_n = 1;
    bind_rx(&s, 2);
    car_on_frame(&s, 20000, keyed.bytes, (size_t)keyed.len, keyed.mode, false, 5.0f, 0);
    TEST_ASSERT_TRUE(s.anc.on);
    TEST_ASSERT_EQUAL_INT(ANC_POLL, s.anc.kind);
}

/* S answers that poll with its own data: it has not moved, so M's next poll
 * goes on the rung too.  S's round is the answer, not a poll or a pattern. */
void test_master_stays_on_the_rung_after_the_receivers_data(void)
{
    master_polled_by_a_deaf_receiver();
    master_keys(KD_POLL);

    static car_t s;
    car_io_t io = car.io;
    car_init(&s, &io, 2, 2);
    s.ctl_deaf = CAR_DEAF_HARD;
    bind_rx(&s, 2);
    car_on_frame(&s, 20000, keyed.bytes, (size_t)keyed.len, keyed.mode, false, 5.0f, 0);
    TEST_ASSERT_TRUE(send_round(&s, s.tx_poll_id));
    car_frame_t data = keyed;
    TEST_ASSERT_EQUAL_INT(lmode(&car, car.rx_level), data.mode);
    car_on_frame(&car, 40000, data.bytes, (size_t)data.len, data.mode, false, 5.0f, 0);
    TEST_ASSERT_TRUE(car.m_heard);

    master_keys(KD_POLL);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 2), keyed.mode);
    TEST_ASSERT_EQUAL_UINT8(CTL_FLOOR_MARK, keyed.bytes[0]);
}

/* Unanswered, S may have given the rung up: the floor. */
void test_master_returns_to_the_floor_when_unanswered(void)
{
    master_polled_by_a_deaf_receiver();
    master_keys(KD_POLL);
    master_keys(KD_POLL);
    TEST_ASSERT_EQUAL_INT(lmode(&car, 0), keyed.mode);
}

/* After M's round S answers anew; what it said before is spent. */
void test_master_returns_to_the_floor_after_its_round(void)
{
    master_polled_by_a_deaf_receiver();
    car.tx_level = 2; car.tx_n = 1;
    TEST_ASSERT_EQUAL_INT(2, car.s_prev_lv);
    car.plan = KD_ROUND;
    m_key_plan(&car);
    TEST_ASSERT_EQUAL_INT(-1, car.s_prev_lv);
}

/* A receiver that hears the control mode gets it there, whatever its rung. */
void test_master_keeps_the_control_mode_for_a_hearing_receiver(void)
{
    master_polled_by_a_deaf_receiver();
    car.peer_ctl_deaf = 0;
    master_keys(KD_POLL);
    TEST_ASSERT_NOT_EQUAL(lmode(&car, 2), keyed.mode);
    TEST_ASSERT_TRUE(keyed.bytes[0] != CTL_FLOOR_MARK);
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
    RUN_TEST(test_master_polls_a_deaf_receiver_on_the_rung_it_asked_for);
    RUN_TEST(test_master_stays_on_the_rung_after_the_receivers_data);
    RUN_TEST(test_master_returns_to_the_floor_when_unanswered);
    RUN_TEST(test_master_returns_to_the_floor_after_its_round);
    RUN_TEST(test_master_keeps_the_control_mode_for_a_hearing_receiver);
    return UNITY_END();
}
