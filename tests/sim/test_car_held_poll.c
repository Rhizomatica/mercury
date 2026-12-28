/* tests/sim/test_car_held_poll.c -- a poll of the caller's held for the
 * callee's slots, and left with nothing to ask before it goes.
 * Includes carousel.c for its statics.
 *
 * On air (KG9NI -> K7EK, 2026-12-26 10:16:51Z, both on the MFSK floor) two
 * floor polls went unanswered, their slots left the third no gap, and it was
 * held 98 s.  K7EK's last bytes came at 10:18:13.0, KG9NI's host hung up, and
 * the poll went at 10:18:13.7 as it was planned: it asked for a round K7EK did
 * not have and did not say KG9NI had hung up.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static uint64_t now_ms;
static uint64_t air_from, air_to;    /* a signal on the air: sensed, not decoded */
static int keydowns;                 /* the caller's, so far */
static int decided_again;

static bool sent_end;

static void io_keydown(void *ctx, const car_frame_t *frames, int n)
{
    (void)ctx;
    keydowns++;
    msg_t m;
    sent_end = n == 1 && floor_marked(frames[0].bytes, frames[0].len, false) &&
               decode_ctl(&car, frames[0].bytes + 1, frames[0].len - 1, &m) &&
               m.type == M_POLL && m.ending && m.n == 0;
}
static void io_bind_rx(void *ctx, int mode) { (void)ctx; (void)mode; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; keydowns++; }
static int io_peer_keyed(void *ctx) { (void)ctx; return now_ms >= air_from && now_ms < air_to ? CAR_KEYED_SYNC : 0; }
static void io_trace(void *ctx, const char *line)
{
    (void)ctx;
    if (strstr(line, "deciding again")) decided_again++;
    if (getenv("CAR_TRACE")) printf("%8.1f %s\n", now_ms / 1000.0, line);
}

/* The caller's timers, to the time `to` or its next keydown. */
static bool run_to(uint64_t to)
{
    int k = keydowns;
    while (keydowns == k) {
        uint64_t next = 0;
        for (int t = 0; t < CAR_NTIMERS; t++)
            if (car.deadline[t] && (!next || car.deadline[t] < next)) next = car.deadline[t];
        if (!next || next > to) { now_ms = to; return false; }
        if (next > now_ms) now_ms = next;
        car_on_time(&car, now_ms);
    }
    return true;
}

/* The caller's keydown ends; the callee is on the air in its answer slot, and
 * nothing of it is decoded. */
static void sent_and_not_decoded(void)
{
    now_ms += 13500;
    air_from = now_ms + 2000;
    air_to = air_from + 13500;
    car_on_tx_done(&car, now_ms);
}

/* At the floor, the callee mid-transfer: two polls of the caller's go
 * unanswered, and the third is planned and held for the slots of both. */
void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown;
    io.bind_rx = io_bind_rx;
    io.pattern = io_pattern;
    io.peer_keyed = io_peer_keyed;
    io.trace = io_trace;
    car_init(&car, &io, 0, 0);
    car.master = true;
    car.ctl_deaf = car.peer_ctl_deaf = CAR_DEAF_SNR;
    car.snr_valid = true; car.snr_ema = car.snr_last = -9.0f; car.snr_ms = 1;
    car.peer_has_data = car.peer_unopened = true;
    car.phase = PH_RECV;
    keydowns = decided_again = 0;
    now_ms = car.heard_ms = car.phase_start = 100000;
    air_from = air_to = 0;

    m_plan(&car, KD_POLL, 0, 2);
    m_try(&car, now_ms);
    TEST_ASSERT_EQUAL_INT(1, keydowns);
    sent_and_not_decoded();
    TEST_ASSERT_TRUE(run_to(now_ms + 60000));
    TEST_ASSERT_EQUAL_INT(KD_POLL, car.m_kind);
    sent_and_not_decoded();
    TEST_ASSERT_FALSE(run_to(now_ms + 30000));
    TEST_ASSERT_EQUAL_INT(MS_PLAN, car.m_state);
    TEST_ASSERT_EQUAL_INT(KD_POLL, car.plan);
    TEST_ASSERT_FALSE(car.m_heard);
}
void tearDown(void) {}

/* The callee's status: it has nothing to send. */
static void hear_status(void)
{
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_STATUS;
    m.snr_db = NAN;
    m.poll_id = car.poll_id;
    m_on_ctl(&car, now_ms, &m);
}

/* A floor frame of the callee's round; `more`: it has more than this. */
static void hear_a_frame(bool more)
{
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_DATA;
    m.snr_db = NAN;
    m.poll_id = car.poll_id;
    m.unopened = more;
    m.hi = (uint8_t)(more ? car.rbase : car.rbase - 1) & 0x0F;   /* its last block: open, or delivered */
    m_on_data(&car, now_ms, &m, 0);
}

/* Nothing heard: the poll goes as it was planned. */
void test_held_poll_goes_when_nothing_comes(void)
{
    TEST_ASSERT_TRUE(run_to(now_ms + 200000));
    TEST_ASSERT_EQUAL_INT(KD_POLL, car.m_kind);
    TEST_ASSERT_FALSE(sent_end);
    TEST_ASSERT_EQUAL_INT(0, decided_again);
}

/* The callee has nothing more: no poll asks it for a round. */
void test_held_poll_is_dropped_when_the_peer_is_done(void)
{
    hear_status();
    TEST_ASSERT_EQUAL_INT(1, decided_again);
    if (run_to(now_ms + 5000)) TEST_ASSERT_NOT_EQUAL(KD_POLL, car.m_kind);
}

/* ...and the caller's application has hung up: what goes says so. */
void test_hang_up_is_told_in_place_of_the_held_poll(void)
{
    car.deliver_seq++;                       /* its last bytes, not acknowledged */
    hear_status();
    car_wish_end(&car);
    TEST_ASSERT_TRUE(run_to(now_ms + 5000));
    TEST_ASSERT_EQUAL_INT(KD_END, car.m_kind);
    TEST_ASSERT_TRUE(sent_end);
    TEST_ASSERT_FALSE(car_owes_ack(&car));
}

/* The callee has more: the poll goes as it was planned. */
void test_a_peer_with_more_is_polled_as_planned(void)
{
    hear_a_frame(true);
    TEST_ASSERT_EQUAL_INT(0, decided_again);
    TEST_ASSERT_TRUE(run_to(now_ms + 200000));
    TEST_ASSERT_EQUAL_INT(KD_POLL, car.m_kind);
}

/* ...until its last frame, the second heard in the hold. */
void test_the_last_frame_of_a_round_drops_the_held_poll(void)
{
    hear_a_frame(true);
    hear_a_frame(false);
    TEST_ASSERT_EQUAL_INT(1, decided_again);
    if (run_to(now_ms + 5000)) TEST_ASSERT_NOT_EQUAL(KD_POLL, car.m_kind);
}

/* The callee has more, but the caller's application has hung up and will not
 * read it: the ack that says so goes, not the poll. */
void test_hang_up_drops_the_held_poll_of_a_peer_with_more(void)
{
    car_wish_end(&car);
    hear_a_frame(true);
    TEST_ASSERT_TRUE(run_to(now_ms + 5000));
    TEST_ASSERT_EQUAL_INT(KD_END, car.m_kind);
    TEST_ASSERT_TRUE(sent_end);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_held_poll_goes_when_nothing_comes);
    RUN_TEST(test_held_poll_is_dropped_when_the_peer_is_done);
    RUN_TEST(test_hang_up_is_told_in_place_of_the_held_poll);
    RUN_TEST(test_a_peer_with_more_is_polled_as_planned);
    RUN_TEST(test_the_last_frame_of_a_round_drops_the_held_poll);
    RUN_TEST(test_hang_up_drops_the_held_poll_of_a_peer_with_more);
    return UNITY_END();
}
