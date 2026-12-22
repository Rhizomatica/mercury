/* Aggregation across receiver workers (modem/rx_metrics.h).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include "unity.h"
#include "rx_metrics.h"

void setUp(void) {}
void tearDown(void) {}

void test_idle_decoder_cannot_override_a_negative_reading(void)
{
    rx_metrics_accum_t idle = {0}, decoded = {0}, result = {0};
    rx_metrics_update(&idle, 1, 0.0f, 1, false);
    TEST_ASSERT_TRUE(idle.reported);
    TEST_ASSERT_FALSE(idle.snr_valid);
    rx_metrics_update(&decoded, 0, -6.0f, 2, true);
    rx_metrics_update(&decoded, 0, 15.0f, 0, false);
    rx_metrics_merge(&result, &idle);
    rx_metrics_merge(&result, &decoded);
    rx_metrics_merge(&result, &idle);
    TEST_ASSERT_TRUE(result.frame_decoded);
    TEST_ASSERT_TRUE(result.snr_valid);
    TEST_ASSERT_EQUAL_FLOAT(-6.0f, result.snr_est);
    TEST_ASSERT_EQUAL_INT(1, result.sync);
    TEST_ASSERT_EQUAL_INT(3, result.rx_status);
}

void test_zero_is_valid_and_a_missing_estimate_does_not_mask_it(void)
{
    rx_metrics_accum_t invalid = {0}, decoded = {0}, result = {0};
    rx_metrics_update(&invalid, 0, NAN, 0, true);
    rx_metrics_update(&invalid, 0, 100.0f, 0, true);
    rx_metrics_update(&invalid, 0, -100.0f, 0, true);
    rx_metrics_merge(&result, &invalid);
    TEST_ASSERT_TRUE(result.frame_decoded);
    TEST_ASSERT_FALSE(result.snr_valid);
    rx_metrics_update(&decoded, 0, -6.0f, 0, true);
    rx_metrics_update(&decoded, 0, 0.0f, 0, true);
    rx_metrics_update(&decoded, 0, -3.0f, 0, true);
    rx_metrics_merge(&result, &decoded);
    TEST_ASSERT_TRUE(result.snr_valid);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, result.snr_est);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_idle_decoder_cannot_override_a_negative_reading);
    RUN_TEST(test_zero_is_valid_and_a_missing_estimate_does_not_mask_it);
    return UNITY_END();
}
