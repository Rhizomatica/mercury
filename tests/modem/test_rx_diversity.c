/*
 * Receive-diversity duplicate filter tests (modem/rx_diversity.c, #532)
 *
 * Pins when a frame heard by two receivers is delivered once, and that
 * nothing the main radio alone would deliver is ever dropped: its own
 * repeats, a genuine repeat after a matched pair, a frame on another mode.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <string.h>

#include "unity.h"
#include "rx_diversity.h"

#define MAIN  0
#define EXTRA 1
#define MODE  19   /* any mode int; the filter only compares it */

static const uint8_t P[]  = { 0x10, 0x22, 0x33, 0x44, 0x55 };
static const uint8_t Q[]  = { 0x10, 0x22, 0x33, 0x44, 0x56 };

void setUp(void) { rxdiv_reset(300); }
void tearDown(void) {}

static bool admit(int branch, const uint8_t *b, uint64_t t)
{
    return rxdiv_admit(branch, b, 5, MODE, t);
}

/* Calibrate EXTRA's delay to `d` ms with a pair on its own bytes. */
static void calibrate(int d, uint64_t t)
{
    uint8_t cal[5] = { 0xC0, 0xFF, 0xEE, (uint8_t)d, (uint8_t)(t & 0xFF) };
    TEST_ASSERT_TRUE(rxdiv_admit(MAIN, cal, 5, MODE, t));
    TEST_ASSERT_FALSE(rxdiv_admit(EXTRA, cal, 5, MODE, t + (uint64_t)d));
}

static void test_main_repeats_are_never_filtered(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_TRUE(admit(MAIN, P, 1100));
    TEST_ASSERT_TRUE(admit(MAIN, P, 1200));
}

static void test_extra_copy_after_main_is_dropped_and_measures_delay(void)
{
    TEST_ASSERT_FALSE(rxdiv_branch_delay_measured(EXTRA));
    TEST_ASSERT_EQUAL_UINT32(300, rxdiv_branch_delay_ms(EXTRA));
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_FALSE(admit(EXTRA, P, 1450));
    TEST_ASSERT_TRUE(rxdiv_branch_delay_measured(EXTRA));
    TEST_ASSERT_EQUAL_UINT32(450, rxdiv_branch_delay_ms(EXTRA));
    rxdiv_stats_t s;
    rxdiv_get_stats(&s);
    TEST_ASSERT_EQUAL_UINT32(1, s.delivered[MAIN]);
    TEST_ASSERT_EQUAL_UINT32(1, s.dropped[EXTRA]);
}

/* The main radio faded: only the extra receiver delivers; the main radio's
 * later-decoded copy of the same frame is then the duplicate. */
static void test_extra_first_then_main_copy_is_dropped(void)
{
    TEST_ASSERT_TRUE(admit(EXTRA, P, 1300));
    TEST_ASSERT_FALSE(admit(MAIN, P, 1000));
}

/* The extra receiver decoded first but its copy went up as data only (its
 * delay not yet known well enough to answer from): the main radio's copy
 * after it is delivered too, and the frame is answered from it. */
static void test_main_copy_follows_a_data_only_extra_copy(void)
{
    bool own, again;
    TEST_ASSERT_TRUE(rxdiv_admit_ex(EXTRA, P, 5, MODE, 1010, false, &own, &again));
    TEST_ASSERT_FALSE(again);
    TEST_ASSERT_TRUE(rxdiv_admit_ex(MAIN, P, 5, MODE, 1000, true, &own, &again));
    TEST_ASSERT_TRUE(again);
    TEST_ASSERT_TRUE(rxdiv_branch_delay_measured(EXTRA));
    TEST_ASSERT_EQUAL_UINT32(10, rxdiv_branch_delay_ms(EXTRA));
    rxdiv_stats_t s;
    rxdiv_get_stats(&s);
    TEST_ASSERT_EQUAL_UINT32(1, s.again[EXTRA]);
    TEST_ASSERT_EQUAL_UINT32(0, s.delivered[EXTRA] - s.dropped[MAIN] - s.again[EXTRA]);
}

/* The same when the extra copy was answered: the main copy is the
 * duplicate, and says it came after an extra-first copy. */
static void test_main_copy_after_an_answered_extra_copy_is_dropped(void)
{
    bool own, again;
    TEST_ASSERT_TRUE(rxdiv_admit_ex(EXTRA, P, 5, MODE, 1010, true, &own, &again));
    TEST_ASSERT_FALSE(rxdiv_admit_ex(MAIN, P, 5, MODE, 1000, true, &own, &again));
    TEST_ASSERT_TRUE(again);
    TEST_ASSERT_FALSE(own);
    rxdiv_stats_t s;
    rxdiv_get_stats(&s);
    TEST_ASSERT_EQUAL_UINT32(0, s.again[EXTRA]);
    TEST_ASSERT_EQUAL_UINT32(1, s.dropped[MAIN]);
}

/* After a matched pair the same bytes again are a new transmission. */
static void test_genuine_repeat_after_a_pair_is_delivered(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_FALSE(admit(EXTRA, P, 1300));
    TEST_ASSERT_TRUE(admit(MAIN, P, 6000));
    TEST_ASSERT_FALSE(admit(EXTRA, P, 6300));
}

/* The main radio missed the first transmission and the extra receiver
 * delivered it; the main radio's copy of the repeat, seconds later, is NOT
 * that frame and must be delivered. */
static void test_repeat_after_extra_only_copy_is_delivered(void)
{
    calibrate(300, 100);
    TEST_ASSERT_TRUE(admit(EXTRA, P, 1300));    /* sent at 1000, main lost it */
    TEST_ASSERT_TRUE(admit(MAIN, P, 4000));     /* the repeat, sent at 4000  */
    TEST_ASSERT_FALSE(admit(EXTRA, P, 4300));   /* ...and its extra copy     */
}

static void test_different_bytes_or_mode_are_not_duplicates(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_TRUE(admit(EXTRA, Q, 1300));
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, P, 5, MODE + 1, 1300));
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, P, 4, MODE, 1300));
}

/* A copy far from where the delay puts it is another transmission. */
static void test_copy_outside_tolerance_is_delivered(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_TRUE(admit(EXTRA, P, 1000 + 300 + RXDIV_TOL_DEFAULT_MS + 1));
}

/* Measured, the tolerance narrows to RXDIV_TOL_MEASURED_MS. */
static void test_measured_delay_narrows_the_window(void)
{
    calibrate(300, 100);
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_TRUE(admit(EXTRA, P, 1000 + 300 + RXDIV_TOL_MEASURED_MS + 1));
}

/* The delay is the median: one stray pair does not move it. */
static void test_delay_median_ignores_an_outlier(void)
{
    for (int i = 0; i < 6; i++) calibrate(400, 1000 + 20000ULL * (uint64_t)i);
    TEST_ASSERT_TRUE(admit(MAIN, P, 200000));
    TEST_ASSERT_FALSE(admit(EXTRA, P, 200000 + 950));   /* within 600 of 400 */
    TEST_ASSERT_EQUAL_UINT32(400, rxdiv_branch_delay_ms(EXTRA));
}

/* An extra receiver decoding ahead of the main radio reads as a negative
 * delay, which is reported as 0 (the frame is not older than it says). */
static void test_negative_delay_reports_zero(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_FALSE(admit(EXTRA, P, 900));
    TEST_ASSERT_EQUAL_UINT32(0, rxdiv_branch_delay_ms(EXTRA));
    TEST_ASSERT_EQUAL_INT32(-100, rxdiv_branch_delay_signed_ms(EXTRA));   /* the log's */
}

static void test_out_of_range_branch_is_delivered(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    TEST_ASSERT_TRUE(admit(RXDIV_MAX_BRANCHES, P, 1300));
    TEST_ASSERT_TRUE(admit(-1, P, 1300));
}

/* The history is a ring: a burst of other frames pushes the old one out. */
static void test_history_forgets_the_oldest(void)
{
    TEST_ASSERT_TRUE(admit(MAIN, P, 1000));
    for (int i = 0; i < RXDIV_HISTORY; i++) {
        uint8_t f[5] = { 0xAB, (uint8_t)i, 0, 0, 0 };
        TEST_ASSERT_TRUE(rxdiv_admit(MAIN, f, 5, MODE, 1001 + (uint64_t)i));
    }
    TEST_ASSERT_TRUE(admit(EXTRA, P, 1300));
}

/* Our own frame heard back by an extra receiver is dropped whatever its
 * timing; the main radio is never filtered on it; the CRC bytes (the last
 * two) and the mode do not matter; the memory runs out. */
static void test_own_frame_from_extra_is_dropped(void)
{
    const uint8_t pay[3] = { 0x10, 0x22, 0x33 };
    const uint8_t heard[5] = { 0x10, 0x22, 0x33, 0xAB, 0xCD };   /* + CRC */
    rxdiv_note_tx(pay, 3, 1000);
    TEST_ASSERT_FALSE(rxdiv_admit(EXTRA, heard, 5, MODE, 1000 + 9000));
    TEST_ASSERT_FALSE(rxdiv_admit(EXTRA, heard, 5, MODE + 7, 1000 + 20000));
    TEST_ASSERT_TRUE(rxdiv_admit(MAIN, heard, 5, MODE, 1500));
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, heard, 5, MODE, 1000 + RXDIV_TX_MEMORY_MS + 1));
    rxdiv_stats_t s;
    rxdiv_get_stats(&s);
    TEST_ASSERT_EQUAL_UINT32(2, s.own[EXTRA]);
}

/* A peer frame that merely shares a prefix with ours is not ours. */
static void test_own_frame_match_is_exact(void)
{
    const uint8_t pay[3] = { 0x10, 0x22, 0x33 };
    rxdiv_note_tx(pay, 3, 1000);
    const uint8_t other[5] = { 0x10, 0x22, 0x34, 0xAB, 0xCD };    /* last payload byte differs */
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, other, 5, MODE, 2000));
    const uint8_t longer[6] = { 0x10, 0x22, 0x33, 0x44, 0xAB, 0xCD };
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, longer, 6, MODE, 2000));
}

static void test_delay_range(void)
{
    int32_t lo = 1, hi = 1;
    TEST_ASSERT_EQUAL_INT(0, rxdiv_branch_delay_range(EXTRA, &lo, &hi));
    TEST_ASSERT_EQUAL_INT32(0, lo);
    calibrate(300, 100);
    calibrate(340, 20000);
    calibrate(280, 40000);
    TEST_ASSERT_EQUAL_INT(3, rxdiv_branch_delay_range(EXTRA, &lo, &hi));
    TEST_ASSERT_EQUAL_INT32(280, lo);
    TEST_ASSERT_EQUAL_INT32(340, hi);
    TEST_ASSERT_EQUAL_INT(0, rxdiv_branch_delay_range(MAIN, &lo, &hi));
}

/* An extra receiver that decodes AHEAD of the main radio (same-host RTP, or
 * a main path with latency of its own): its frame comes first, the main
 * radio's copy is the duplicate, and the range keeps the sign -- taking it
 * as 0 would time its frames early by that much (modem.c div_frame_age). */
static void calibrate_ahead(int ahead, uint64_t t)
{
    uint8_t cal[5] = { 0xA0, 0xFF, 0xEE, (uint8_t)ahead, (uint8_t)(t & 0xFF) };
    TEST_ASSERT_TRUE(rxdiv_admit(EXTRA, cal, 5, MODE, t - (uint64_t)ahead));
    TEST_ASSERT_FALSE(rxdiv_admit(MAIN, cal, 5, MODE, t));
}

static void test_delay_range_keeps_the_sign(void)
{
    rxdiv_reset(0);
    calibrate_ahead(35, 10000);
    calibrate_ahead(45, 30000);
    calibrate_ahead(40, 50000);
    int32_t lo = 0, hi = 0;
    TEST_ASSERT_EQUAL_INT(3, rxdiv_branch_delay_range(EXTRA, &lo, &hi));
    TEST_ASSERT_EQUAL_INT32(-45, lo);
    TEST_ASSERT_EQUAL_INT32(-35, hi);
}

/* A measurement more than the margin under the lowest before it is reported
 * once, and only after RXDIV_ANCHOR_MIN_PAIRS measurements. */
static void test_delay_drop_is_reported(void)
{
    int32_t d = 1, lo = 1;
    calibrate(300, 100);
    calibrate(100, 20000);                 /* only one before it: not a drop */
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(EXTRA, &d, &lo));
    calibrate(320, 40000);
    calibrate(310, 60000);
    calibrate(30, 80000);                  /* 70 under 100: within the margin */
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(EXTRA, &d, &lo));
    calibrate(400, 100000);
    calibrate(0, 120000);                  /* 30 under the margin  */
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(EXTRA, &d, &lo));

    rxdiv_reset(300);
    calibrate(500, 100);
    calibrate(520, 20000);
    calibrate(510, 40000);
    calibrate(390, 60000);                 /* 110 under 500 */
    TEST_ASSERT_TRUE(rxdiv_take_delay_drop(EXTRA, &d, &lo));
    TEST_ASSERT_EQUAL_INT32(390, d);
    TEST_ASSERT_EQUAL_INT32(500, lo);
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(EXTRA, &d, &lo));   /* cleared */
    calibrate(400, 80000);                 /* the range now starts at 390 */
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(EXTRA, &d, &lo));
    TEST_ASSERT_FALSE(rxdiv_take_delay_drop(MAIN, &d, &lo));
    rxdiv_stats_t st;
    rxdiv_get_stats(&st);
    TEST_ASSERT_EQUAL_UINT32(1, st.delay_drops[EXTRA]);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_main_repeats_are_never_filtered);
    RUN_TEST(test_extra_copy_after_main_is_dropped_and_measures_delay);
    RUN_TEST(test_extra_first_then_main_copy_is_dropped);
    RUN_TEST(test_main_copy_follows_a_data_only_extra_copy);
    RUN_TEST(test_main_copy_after_an_answered_extra_copy_is_dropped);
    RUN_TEST(test_genuine_repeat_after_a_pair_is_delivered);
    RUN_TEST(test_repeat_after_extra_only_copy_is_delivered);
    RUN_TEST(test_different_bytes_or_mode_are_not_duplicates);
    RUN_TEST(test_copy_outside_tolerance_is_delivered);
    RUN_TEST(test_measured_delay_narrows_the_window);
    RUN_TEST(test_delay_median_ignores_an_outlier);
    RUN_TEST(test_negative_delay_reports_zero);
    RUN_TEST(test_out_of_range_branch_is_delivered);
    RUN_TEST(test_history_forgets_the_oldest);
    RUN_TEST(test_own_frame_from_extra_is_dropped);
    RUN_TEST(test_own_frame_match_is_exact);
    RUN_TEST(test_delay_range);
    RUN_TEST(test_delay_range_keeps_the_sign);
    RUN_TEST(test_delay_drop_is_reported);
    return UNITY_END();
}
