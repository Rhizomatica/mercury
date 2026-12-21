/* Channel select and closed-channel unit tests
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "chan.h"
#include "unity.h"

void setUp(void) {}
void tearDown(void) {}

void test_chan_select_skips_closed_send_channel(void)
{
    chan_t *closed_ch = chan_init(2);
    chan_t *open_ch = chan_init(2);
    TEST_ASSERT_NOT_NULL(closed_ch);
    TEST_ASSERT_NOT_NULL(open_ch);
    TEST_ASSERT_EQUAL_INT(0, chan_close(closed_ch));

    int a = 1, b = 2;
    chan_t *send_chans[2] = { closed_ch, open_ch };
    void *send_msgs[2] = { &a, &b };

    for (int i = 0; i < 16; i++) {
        int idx = chan_select(NULL, 0, NULL, send_chans, 2, send_msgs);
        TEST_ASSERT_EQUAL_INT(1, idx);
        void *got = NULL;
        TEST_ASSERT_EQUAL_INT(0, chan_recv(open_ch, &got));
        TEST_ASSERT_EQUAL_PTR(&b, got);
    }

    chan_dispose(closed_ch);
    chan_dispose(open_ch);
}

void test_chan_select_empty_returns_minus_one(void)
{
    TEST_ASSERT_EQUAL_INT(-1, chan_select(NULL, 0, NULL, NULL, 0, NULL));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_chan_select_skips_closed_send_channel);
    RUN_TEST(test_chan_select_empty_returns_minus_one);
    return UNITY_END();
}
