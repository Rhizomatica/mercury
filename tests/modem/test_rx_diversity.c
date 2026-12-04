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

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_main_repeats_are_never_filtered);
    RUN_TEST(test_extra_copy_after_main_is_dropped_and_measures_delay);
    RUN_TEST(test_extra_first_then_main_copy_is_dropped);
    RUN_TEST(test_genuine_repeat_after_a_pair_is_delivered);
    RUN_TEST(test_repeat_after_extra_only_copy_is_delivered);
    RUN_TEST(test_different_bytes_or_mode_are_not_duplicates);
    RUN_TEST(test_copy_outside_tolerance_is_delivered);
    RUN_TEST(test_measured_delay_narrows_the_window);
    RUN_TEST(test_delay_median_ignores_an_outlier);
    RUN_TEST(test_negative_delay_reports_zero);
    RUN_TEST(test_out_of_range_branch_is_delivered);
    RUN_TEST(test_history_forgets_the_oldest);
    return UNITY_END();
}
