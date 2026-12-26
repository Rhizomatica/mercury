/* tests/sim/test_car_floor_mark.c -- a control frame on the floor, behind
 * CTL_FLOOR_MARK, whose control fails decode_ctl: a corrupt frame that passed
 * its CRC.  Read as data, its control bytes made a segment header and it
 * opened a block that never came.  It is dropped, in car_on_frame and in
 * car_linger_slot alike.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static uint8_t frame[CAR_FRAME_MAX];
static size_t frame_len;

static void io_keydown(void *ctx, const car_frame_t *frames, int n) { (void)ctx; (void)frames; (void)n; }
static void io_bind_rx(void *ctx, int mode) { (void)ctx; (void)mode; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown;
    io.bind_rx = io_bind_rx;
    io.pattern = io_pattern;
    car_init(&car, &io, 0, 0);
    car.master = false;
}
void tearDown(void) {}

/* A floor control frame as put_ctl builds it: the mark, a poll, zeros. */
static void floor_ctl(void)
{
    frame_len = (size_t)mode_payload(lmode(&car, 0));
    TEST_ASSERT_TRUE(frame_len <= sizeof(frame));
    memset(frame, 0, sizeof(frame));
    frame[0] = CTL_FLOOR_MARK;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_POLL;
    m.gap = -1;
    for (int o = 0; o < CAR_WIN; o++) m.need[o] = FB_UNSEEN;
    encode_ctl(&m, frame + 1);
}

/* ...corrupted: a gap no block has (decode_ctl refuses it), and control
 * bytes that read as a segment header (one piece of a two-piece block)
 * when parsed as data. */
static void corrupt_floor_ctl(void)
{
    floor_ctl();
    int P = piece_of(&car);
    TEST_ASSERT_TRUE(FRAME_HDR + SEG_HDR + P <= (int)frame_len);
    uint32_t h = 0u << 28 | 1u << 21 | 1u << 15 | 0u << 7 | 0u << 2;   /* block 0, K 2, one piece */
    frame[FRAME_HDR] = (uint8_t)(h >> 24); frame[FRAME_HDR + 1] = (uint8_t)(h >> 16);
    frame[FRAME_HDR + 2] = (uint8_t)(h >> 8); frame[FRAME_HDR + 3] = (uint8_t)h;
    frame[1 + 10] = 200;                                               /* gap >= CAR_MAX_K */
    msg_t m;
    TEST_ASSERT_FALSE(decode_ctl(&car, frame + 1, frame_len - 1, &m));
    TEST_ASSERT_TRUE(decode_data(frame, frame_len, &m, P));            /* what it used to be read as */
}

void test_a_floor_control_frame_is_heard(void)
{
    floor_ctl();
    car_on_frame(&car, 5000, frame, frame_len, lmode(&car, 0), false, 0.0f, 0);
    TEST_ASSERT_EQUAL_UINT64(5000, car.heard_ms);
    TEST_ASSERT_TRUE(car.snr_valid);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, car.snr_ema);
    TEST_ASSERT_EQUAL_UINT64(5000, car.snr_ms);
}

void test_first_mfsk_reading_below_control_replaces_connect_estimate(void)
{
    floor_ctl();
    car_seed_snr(&car, 0.0f, NAN);
    car_on_frame(&car, 5000, frame, frame_len, lmode(&car, 0), false, -9.0f, 0);
    TEST_ASSERT_EQUAL_FLOAT(-9.0f, car.snr_ema);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_SNR, car.ctl_deaf);
}

/* The silence and prior-control checks must use the state from before
 * this frame. A good MFSK reading need not mean DATAC16 works. */
void test_opening_floor_control_needs_silence_and_a_peer_report(void)
{
    floor_ctl();
    frame[1] |= 1;   /* the peer's control-deaf bit */
    car_seed_snr(&car, 0.0f, 0.0f);
    uint64_t t = S_FALLBACK_MS;
    car.heard_ms = 1;
    car_on_frame(&car, t, frame, frame_len, lmode(&car, 0), false, 0.0f, 0);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);  /* one ms early */
    TEST_ASSERT_TRUE(car.peer_ctl_deaf);
    car_on_frame(&car, t * 2, frame, frame_len, lmode(&car, 0), false, 0.0f, 0);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);  /* already heard a poll */
}

/* An inline poll reports SNR on the payload itself. No separate control
 * frame got through (doppler:0, seed 7 with the opening inline poll). */
void test_inline_mfsk_poll_is_not_control_recovery(void)
{
    floor_ctl();
    frame[1] |= 1;
    car_seed_snr(&car, 0.0f, 0.0f);
    car.snr_data_mode = MERCURY_MODE_MFSK_W2;
    car.rx_data_lv = 1;
    car.snr_ms = car.peer_snr_ms = car.peer_data_ms = car.heard_ms = 7100;
    car_on_frame(&car, 7100 + S_FALLBACK_MS, frame, frame_len, lmode(&car, 0), false, 0.0f, 0);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_HARD, car.ctl_deaf);
}

void test_earlier_ofdm_delivery_survives_a_later_psk_reading(void)
{
    floor_ctl();
    frame[1] |= 1;
    car_seed_snr(&car, 3.0f, 3.0f);
    car.snr_data_mode = MERCURY_MODE_PSK3;
    car.snr_ms = car.peer_data_ms = car.heard_ms = 219200;
    car.peer_snr_ms = 7100;
    car.rung[level_of_mode(FREEDV_MODE_DATAC3)].p_ok = 0.45;
    car_on_frame(&car, 395800, frame, frame_len, lmode(&car, 0), false, 3.0f, 0);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

void test_opening_floor_control_holds_until_peer_recovers(void)
{
    floor_ctl();
    frame[1] |= 1;
    car_seed_snr(&car, 0.0f, 0.0f);
    uint64_t t = S_FALLBACK_MS;
    car_on_frame(&car, t, frame, frame_len, lmode(&car, 0), false, 0.0f, 0);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_HARD, car.ctl_deaf);
    car_on_frame(&car, t + 1, frame, frame_len, lmode(&car, 0), false, 3.0f, 0);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_HARD, car.ctl_deaf);
    floor_ctl();
    car_on_frame(&car, t + 2, frame, frame_len, lmode(&car, 0), false, 3.0f, 0);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

void test_missing_snr_does_not_replace_an_estimate(void)
{
    floor_ctl();
    car_seed_snr(&car, -3.0f, NAN);
    car_on_frame(&car, 5000, frame, frame_len, lmode(&car, 0), false, NAN, 0);
    TEST_ASSERT_EQUAL_UINT64(5000, car.heard_ms);
    TEST_ASSERT_EQUAL_FLOAT(-3.0f, car.snr_ema);
    TEST_ASSERT_EQUAL_UINT64(0, car.snr_ms);
}

void test_a_corrupt_floor_control_frame_is_dropped(void)
{
    corrupt_floor_ctl();
    TEST_ASSERT_FALSE(car_on_frame(&car, 5000, frame, frame_len, lmode(&car, 0), false, 0.0f, 0));
    TEST_ASSERT_EQUAL_UINT64(0, car.heard_ms);
    for (int o = 0; o < CAR_WIN; o++) TEST_ASSERT_FALSE(car.rb[o].known);   /* no block opened */
}

void test_a_corrupt_floor_control_frame_opens_no_linger_slot(void)
{
    corrupt_floor_ctl();
    uint64_t open_ms = 0;
    uint32_t room_ms = 0;
    bool peer_deaf = false;
    TEST_ASSERT_FALSE(car_linger_slot(&car, 5000, frame, frame_len, lmode(&car, 0), false, 0,
                                      &open_ms, &room_ms, &peer_deaf));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_floor_control_frame_is_heard);
    RUN_TEST(test_first_mfsk_reading_below_control_replaces_connect_estimate);
    RUN_TEST(test_opening_floor_control_needs_silence_and_a_peer_report);
    RUN_TEST(test_opening_floor_control_holds_until_peer_recovers);
    RUN_TEST(test_inline_mfsk_poll_is_not_control_recovery);
    RUN_TEST(test_earlier_ofdm_delivery_survives_a_later_psk_reading);
    RUN_TEST(test_missing_snr_does_not_replace_an_estimate);
    RUN_TEST(test_a_corrupt_floor_control_frame_is_dropped);
    RUN_TEST(test_a_corrupt_floor_control_frame_opens_no_linger_slot);
    return UNITY_END();
}
