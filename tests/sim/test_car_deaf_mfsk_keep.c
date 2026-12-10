/* tests/sim/test_car_deaf_mfsk_keep.c -- [arq] deaf_mfsk_keep: on, a
 * receiver that hears the peer's control only on MFSK keeps an MFSK rung
 * above the floor that has delivered, for whole rounds; off, it asks for
 * the floor after a one-frame probe exactly as before.  Receiver only:
 * nothing on the wire.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdlib.h>
#include "unity.h"
#include "carousel_sim.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static int mfsk_lv;      /* MFSK2K's rung on the session's ladder */
static void pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.pattern = pattern;
    car_init(&car, &io, 0, 0);
    car.master = false;
    car.snr_valid = true; car.snr_ema = car.snr_last = -6.0f; car.snr_ms = 1;
    mfsk_lv = -1;
    for (int lv = 1; lv <= car.max_level; lv++)
        if (mercury_mode_is_mfsk(lmode(&car, lv))) { mfsk_lv = lv; break; }
}
void tearDown(void) { car_set_deaf_mfsk_keep(false); }

/* The rung's record: sent frames, of which lost. */
static void record(int lv, double sent, double lost)
{
    car.rung[lv].sent = sent; car.rung[lv].lost = lost; car.rung[lv].rounds = 1;
}

void test_the_ladder_has_an_mfsk_rung_above_the_floor(void)
{
    TEST_ASSERT_TRUE(mfsk_lv > 0);
}

/* Deaf by evidence, MFSK2K delivered 4 of 4: off, the floor (the probe's
 * one frame was its only allowance), as upstream; on, MFSK2K. */
void test_hard_deaf_delivered_off_floor_on_keeps(void)
{
    car.ctl_deaf = CAR_DEAF_HARD;
    record(mfsk_lv, 4, 0);
    TEST_ASSERT_TRUE(level_earned(&car, mfsk_lv) > 1);
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, mfsk_lv));
    car_set_deaf_mfsk_keep(true);
    TEST_ASSERT_EQUAL_INT(mfsk_lv, deaf_rung(&car, mfsk_lv));
}

/* Deaf by the reading alone, a probe that came whole: off, the floor; on,
 * MFSK2K. */
void test_snr_deaf_one_frame_off_floor_on_keeps(void)
{
    car.ctl_deaf = CAR_DEAF_SNR;
    record(mfsk_lv, 1, 0);
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, mfsk_lv));
    car_set_deaf_mfsk_keep(true);
    TEST_ASSERT_EQUAL_INT(mfsk_lv, deaf_rung(&car, mfsk_lv));
}

/* Deaf by the reading, a rung that loses most of what it is sent, or one
 * never tried: the floor either way. */
void test_snr_deaf_poor_or_untried_rung_goes_to_the_floor(void)
{
    car_set_deaf_mfsk_keep(true);
    car.ctl_deaf = CAR_DEAF_SNR;
    record(mfsk_lv, 10, 5);
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, mfsk_lv));
    record(mfsk_lv, 0, 0);
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, mfsk_lv));
}

/* Only the receiver of the turn (not M, whose peer's control is not put on
 * the rung), and only an MFSK rung: an OFDM rung is no surer than the
 * control mode. */
void test_on_neither_the_master_nor_an_ofdm_rung(void)
{
    car_set_deaf_mfsk_keep(true);
    car.ctl_deaf = CAR_DEAF_SNR;
    record(mfsk_lv, 4, 0);
    car.master = true;
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, mfsk_lv));
    car.master = false;
    int ofdm = mfsk_lv + 1;
    while (ofdm <= car.max_level && mercury_mode_is_mfsk(lmode(&car, ofdm))) ofdm++;
    TEST_ASSERT_TRUE(ofdm <= car.max_level);
    record(ofdm, 4, 0);
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, ofdm));
}

/* Not deaf: the switch changes nothing. */
void test_not_deaf_unchanged(void)
{
    record(mfsk_lv, 4, 0);
    TEST_ASSERT_EQUAL_INT(mfsk_lv, deaf_rung(&car, mfsk_lv));
    car_set_deaf_mfsk_keep(true);
    TEST_ASSERT_EQUAL_INT(mfsk_lv, deaf_rung(&car, mfsk_lv));
}

/* A whole session after a connect that got through only on MFSK (sim,
 * cliff:-5, 8 KB): on, it is delivered intact, and sooner than off, where
 * every frame after the MFSK2K probe goes on the floor. */
static uint64_t mfsk_connect_session(const char *keep)
{
    car_sim_result_t r;
    setenv("CAR_MFSK_CONNECT", "1", 1);
    setenv("CAR_DEAF_MFSK_KEEP", keep, 1);
    carousel_sim_run(1, "cliff:-5", false, 1800000, &r);
    unsetenv("CAR_DEAF_MFSK_KEEP");
    unsetenv("CAR_MFSK_CONNECT");
    car_set_deaf_mfsk_keep(false);
    TEST_ASSERT_TRUE(r.intact);
    return r.done_ms ? r.done_ms : UINT64_MAX;
}

void test_mfsk_connect_session_is_sooner_on(void)
{
    uint64_t off = mfsk_connect_session("0"), on = mfsk_connect_session("1");
    printf("cliff:-5 after an MFSK connect, 8 KB: off %llu ms, on %llu ms\n",
           (unsigned long long)off, (unsigned long long)on);
    TEST_ASSERT_TRUE(on < UINT64_MAX);
    TEST_ASSERT_TRUE(on < off);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_the_ladder_has_an_mfsk_rung_above_the_floor);
    RUN_TEST(test_hard_deaf_delivered_off_floor_on_keeps);
    RUN_TEST(test_snr_deaf_one_frame_off_floor_on_keeps);
    RUN_TEST(test_snr_deaf_poor_or_untried_rung_goes_to_the_floor);
    RUN_TEST(test_on_neither_the_master_nor_an_ofdm_rung);
    RUN_TEST(test_not_deaf_unchanged);
    RUN_TEST(test_mfsk_connect_session_is_sooner_on);
    return UNITY_END();
}
