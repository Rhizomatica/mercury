/* tests/sim/test_car_poll_size.c -- how many frames a poll asks for when the
 * peer has said it holds little.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    car_init(&car, &io, 3, 3);
}
void tearDown(void) {}

/* On the rung it already had, a small answer is asked for in the frames it takes. */
void test_small_answer_shrinks_the_poll_on_the_same_rung(void)
{
    int n = 7;
    TEST_ASSERT_EQUAL_INT(3, short_rung(&car, 3, BL_SMALL_BYTES, &n));
    TEST_ASSERT_EQUAL_INT(1, n);
}

/* A medium backlog (N3JXB-K7EK, 2026-11-19: asked for 7 DATAC3 frames) takes
 * fewer than a full keydown. */
void test_medium_answer_shrinks_the_poll(void)
{
    car.loss_est = 0.1;
    int n = 7;
    TEST_ASSERT_EQUAL_INT(3, short_rung(&car, 3, BL_MEDIUM_BYTES, &n));
    TEST_ASSERT_EQUAL_INT(5, n);
}

/* The hint never asks for more than the rung has earned. */
void test_hint_does_not_grow_the_poll(void)
{
    int n = 1;
    TEST_ASSERT_EQUAL_INT(3, short_rung(&car, 3, BL_MEDIUM_BYTES, &n));
    TEST_ASSERT_EQUAL_INT(1, n);
}

/* No hint, no change: a large or unknown backlog keeps the full poll. */
void test_no_hint_keeps_the_poll(void)
{
    int n = 7;
    TEST_ASSERT_EQUAL_INT(3, short_rung(&car, 3, 0, &n));
    TEST_ASSERT_EQUAL_INT(7, n);
}

/* How the peer hears me rides in each of its polls, in whole dB, and the UI
 * reads it back (car_ui_peer_snr: the status JSON's peer_snr). */
void test_poll_carries_the_peers_snr_to_the_ui(void)
{
    float db = 99.0f;
    uint64_t at = 99;
    TEST_ASSERT_FALSE(car_ui_peer_snr(&car, &db, &at));    /* nothing said yet */

    msg_t m, k;
    uint8_t b[CAR_POLL_BYTES];
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.level = 3; m.n = 1; m.snr_db = 7.4f;
    encode_ctl(&m, b);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &k));
    take_peer_snr(&car, 1000, &k);
    TEST_ASSERT_TRUE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_EQUAL_FLOAT(7.0f, db);
    TEST_ASSERT_EQUAL_UINT64(1000, at);               /* when it said it */

    m.snr_db = -30.0f;                                /* below the code's range */
    encode_ctl(&m, b);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &k));
    take_peer_snr(&car, 2000, &k);
    TEST_ASSERT_TRUE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_EQUAL_FLOAT(-24.0f, db);              /* the code's floor: -24 or worse */

    car.peer_snr_ms = 1;                              /* the connect's (car_seed_snr) */
    TEST_ASSERT_TRUE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_EQUAL_UINT64(0, at);
}

/* The short answer follows the same readings as the rungs (#501).
 * A narrow control frame can read low while the data still gets through. */
void test_short_disconnect_uses_the_carousel_readings(void)
{
    car.master = true;
    car.end_req = CAR_END_WISH;
    car.peer_hi_known = true;
    car.peer_hi = (uint8_t)(car.rbase - 1);
    car.snr_valid = true;
    car.snr_last = car.snr_ema = 12.0f;
    car.snr_ms = car.peer_data_ms = 1000;
    car.peer_snr_ms = 1000;
    car.peer_snr_db = car.peer_snr_mine = 12.0f;
    TEST_ASSERT_TRUE(car_short_disconnect(&car, 2000));
    msg_t m = { .type = M_POLL, .level = 3, .n = 1, .ending = true,
                .hi = car.peer_hi, .snr_db = 12.0f, .gap = -1 };
    for (int o = 0; o < CAR_WIN; o++) m.need[o] = FB_UNSEEN;
    uint8_t b[CAR_POLL_BYTES];
    encode_ctl(&m, b);
    for (int i = 1; i <= 4; i++)
        car_on_frame(&car, 1000 + 3000 * i, b, sizeof(b), ARQ_CONTROL_MODE, true, 0.0f, 0);
    TEST_ASSERT_EQUAL_UINT64(13000, car.datac16_ms);
    TEST_ASSERT_EQUAL_UINT64(1000, car.snr_ms);
    TEST_ASSERT_EQUAL_FLOAT(12.0f, car.snr_last);
    TEST_ASSERT_EQUAL_FLOAT(12.0f, car.snr_ema);
    TEST_ASSERT_TRUE(car_short_disconnect(&car, 26000));
    /* The controls must not renew the local data reading. */
    TEST_ASSERT_FALSE(car_short_disconnect(&car, 32000));
    /* Without recent data the same controls supply the estimate. */
    car.peer_data_ms = 0;
    for (int i = 1; i <= 4; i++)
        car_on_frame(&car, 32000 + 3000 * i, b, sizeof(b), ARQ_CONTROL_MODE, true, 0.0f, 0);
    TEST_ASSERT_EQUAL_UINT64(44000, car.snr_ms);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, car.snr_last);
    TEST_ASSERT_EQUAL_FLOAT(12.0f, car.peer_snr_db);
    TEST_ASSERT_FALSE(car_short_disconnect(&car, 44000));
}

/* The caller's seed from the ACCEPT: a 0 dB report is a report, with or
 * without a reading of its own (#761 review); NAN is none. */
void test_connect_report_of_0_db_is_kept(void)
{
    float db = 99.0f;
    uint64_t at = 99;
    car_seed_snr(&car, NAN, NAN);                     /* no report */
    TEST_ASSERT_FALSE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_FALSE(car.snr_valid);

    car_seed_snr(&car, NAN, 0.0f);                    /* 0 dB, no reading of mine */
    TEST_ASSERT_TRUE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, db);
    TEST_ASSERT_EQUAL_UINT64(0, at);                  /* the connect's */
    TEST_ASSERT_TRUE(isnan(peer_hears_me_db(&car)));  /* raw until the peer reports again */

    car_seed_snr(&car, 0.0f, -3.0f);
    TEST_ASSERT_TRUE(car.snr_valid);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, car.snr_ema);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, car.peer_snr_mine);

    car_seed_snr(&car, 5.0f, -3.0f);                  /* with a reading of mine */
    TEST_ASSERT_TRUE(car_ui_peer_snr(&car, &db, &at));
    TEST_ASSERT_EQUAL_FLOAT(-3.0f, db);
    TEST_ASSERT_EQUAL_FLOAT(5.0f, car.peer_snr_mine);
}

/* What S says it holds in its ack of a round of M's: a banner M has had but
 * not yet acked by a poll is not counted beside new bytes (KG9NI <- K7EK,
 * 18 Dec 2026 14:11:58Z: 86 bytes before a 3-byte message made it a medium
 * backlog, and the poll for it asked for 7 DATAC3 frames). */
static size_t pending;
static size_t pending_bytes(void *ctx) { (void)ctx; return pending; }
static void banner_out(int sent)
{
    car.io.tx_pending = pending_bytes;
    pending = 3;
    car.nsb = 1;
    car.sb[0].K = car.sb[0].need = 12;
    car.sb[0].round_sent = sent;
    car.anc.on = true;
    car.anc.kind = ANC_ROUND;                         /* M took its turn */
}

void test_an_answered_banner_is_not_backlog(void)
{
    banner_out(12);
    TEST_ASSERT_EQUAL_INT(BL_SMALL, my_backlog(&car));
}

void test_unretired_data_still_counts_otherwise(void)
{
    banner_out(11);                                   /* not all of it went */
    TEST_ASSERT_EQUAL_INT(BL_MEDIUM, my_backlog(&car));
    banner_out(12);
    car.anc.kind = ANC_POLL;                          /* M polled: it says what it needs */
    TEST_ASSERT_EQUAL_INT(BL_MEDIUM, my_backlog(&car));
    banner_out(12);
    car.master = true;                                /* S answers M's rounds with polls */
    TEST_ASSERT_EQUAL_INT(BL_MEDIUM, my_backlog(&car));
    banner_out(12);
    pending = 0;                                      /* nothing new: never "none" */
    TEST_ASSERT_NOT_EQUAL(BL_NONE, my_backlog(&car));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_small_answer_shrinks_the_poll_on_the_same_rung);
    RUN_TEST(test_medium_answer_shrinks_the_poll);
    RUN_TEST(test_hint_does_not_grow_the_poll);
    RUN_TEST(test_no_hint_keeps_the_poll);
    RUN_TEST(test_an_answered_banner_is_not_backlog);
    RUN_TEST(test_unretired_data_still_counts_otherwise);
    RUN_TEST(test_poll_carries_the_peers_snr_to_the_ui);
    RUN_TEST(test_short_disconnect_uses_the_carousel_readings);
    RUN_TEST(test_connect_report_of_0_db_is_kept);
    return UNITY_END();
}
