/* The age of the frame a decoder is locked onto (modem/rx_inflight.h).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "rx_inflight.h"

void setUp(void) {}
void tearDown(void) {}

/* An MFSK decoder reports on every second pass of the RX loop. */
void test_a_pass_with_no_report_keeps_the_lock(void)
{
    uint64_t since = 0, heard = 0;
    for (uint64_t now = 1000; now <= 15000; now += 20)
    {
        bool reported = (now / 20) % 2 == 0;
        since = rx_inflight_next(since, heard, reported, reported, false, now);
        if (reported)
            heard = now;
    }
    TEST_ASSERT_EQUAL_UINT64(1000, since);
}

void test_a_report_of_no_sync_ends_it(void)
{
    TEST_ASSERT_EQUAL_UINT64(0, rx_inflight_next(1000, 1980, true, false, false, 2000));
}

void test_a_decoded_frame_ends_it(void)
{
    TEST_ASSERT_EQUAL_UINT64(0, rx_inflight_next(1000, 1980, true, true, true, 2000));
}

void test_a_silent_decoder_lets_go_after_the_stale_bound(void)
{
    TEST_ASSERT_EQUAL_UINT64(1000, rx_inflight_next(1000, 2000, false, false, false, 2749));
    TEST_ASSERT_EQUAL_UINT64(0, rx_inflight_next(1000, 2000, false, false, false, 2750));
}

void test_no_lock_stays_none_without_a_report(void)
{
    TEST_ASSERT_EQUAL_UINT64(0, rx_inflight_next(0, 0, false, false, false, 5000));
}

/* One MFSK frame's sync, reported on every second pass, is one preamble: the
 * reservation runs from the frame's start, not from its last report. */
void test_a_steady_sync_is_one_preamble(void)
{
    bool was = false;
    int caught = 0;
    uint64_t last = 0;
    for (uint64_t now = 1000; now <= 14000; now += 20)
    {
        bool reported = (now / 20) % 2 == 0;
        if (rx_preamble_caught(&was, reported, reported, false))
        {
            caught++;
            last = now;
        }
    }
    TEST_ASSERT_EQUAL_INT(1, caught);
    TEST_ASSERT_EQUAL_UINT64(1000, last);
}

void test_a_sync_after_a_report_of_none_is_a_new_preamble(void)
{
    bool was = false;
    TEST_ASSERT_TRUE(rx_preamble_caught(&was, true, true, false));
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, false, false, false));
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, true, false, false));
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, false, false, false));
    TEST_ASSERT_TRUE(rx_preamble_caught(&was, true, true, false));
}

/* A decoder can report sync and the frame at once, and keep its sync a report
 * longer: neither is a preamble. */
void test_a_sync_that_outlasts_its_frame_is_no_preamble(void)
{
    bool was = false;
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, true, true, true));
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, false, false, false));
    TEST_ASSERT_FALSE(rx_preamble_caught(&was, true, true, false));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_pass_with_no_report_keeps_the_lock);
    RUN_TEST(test_a_report_of_no_sync_ends_it);
    RUN_TEST(test_a_decoded_frame_ends_it);
    RUN_TEST(test_a_silent_decoder_lets_go_after_the_stale_bound);
    RUN_TEST(test_no_lock_stays_none_without_a_report);
    RUN_TEST(test_a_steady_sync_is_one_preamble);
    RUN_TEST(test_a_sync_after_a_report_of_none_is_a_new_preamble);
    RUN_TEST(test_a_sync_that_outlasts_its_frame_is_no_preamble);
    return UNITY_END();
}
