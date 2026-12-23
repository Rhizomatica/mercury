/* Channel select and closed-channel unit tests
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stddef.h>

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

void test_chan_select_skips_closed_unbuffered_send_channel(void)
{
    chan_t *closed_ch = chan_init(0);
    chan_t *open_ch = chan_init(2);
    TEST_ASSERT_NOT_NULL(closed_ch);
    TEST_ASSERT_NOT_NULL(open_ch);
    TEST_ASSERT_EQUAL_INT(0, chan_close(closed_ch));
    /* A receiver blocked at close time stays counted until it wakes up.  Set
     * the count by hand to hold the channel in that short-lived state. */
    closed_ch->r_waiting = 1;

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

    closed_ch->r_waiting = 0;
    chan_dispose(closed_ch);
    chan_dispose(open_ch);
}

void test_chan_select_skips_closed_unbuffered_recv_channel(void)
{
    chan_t *closed_ch = chan_init(0);
    chan_t *open_ch = chan_init(2);
    TEST_ASSERT_NOT_NULL(closed_ch);
    TEST_ASSERT_NOT_NULL(open_ch);
    TEST_ASSERT_EQUAL_INT(0, chan_close(closed_ch));
    /* A sender blocked at close time stays counted until it wakes up.  Set
     * the count by hand to hold the channel in that short-lived state. */
    closed_ch->w_waiting = 1;

    int a = 42;
    chan_t *recv_chans[2] = { closed_ch, open_ch };

    for (int i = 0; i < 16; i++) {
        TEST_ASSERT_EQUAL_INT(0, chan_send(open_ch, &a));
        void *got = NULL;
        int idx = chan_select(recv_chans, 2, &got, NULL, 0, NULL);
        TEST_ASSERT_EQUAL_INT(1, idx);
        TEST_ASSERT_EQUAL_PTR(&a, got);
    }

    closed_ch->w_waiting = 0;
    chan_dispose(closed_ch);
    chan_dispose(open_ch);
}

void test_chan_select_empty_returns_minus_one(void)
{
    TEST_ASSERT_EQUAL_INT(-1, chan_select(NULL, 0, NULL, NULL, 0, NULL));
}

/* A negative count must do nothing, even when the other list has a ready channel. */
void test_chan_select_negative_count_does_nothing(void)
{
    chan_t *ch = chan_init(2);
    TEST_ASSERT_NOT_NULL(ch);

    int a = 1;
    chan_t *chans[1] = { ch };
    void *msgs[1] = { &a };
    void *got = NULL;

    TEST_ASSERT_EQUAL_INT(-1, chan_select(NULL, -1, NULL, chans, 1, msgs));
    TEST_ASSERT_EQUAL_INT(0, chan_size(ch));

    TEST_ASSERT_EQUAL_INT(0, chan_send(ch, &a));
    TEST_ASSERT_EQUAL_INT(-1, chan_select(chans, 1, &got, NULL, -1, NULL));
    TEST_ASSERT_EQUAL_INT(1, chan_size(ch));
    TEST_ASSERT_NULL(got);

    chan_dispose(ch);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_chan_select_skips_closed_send_channel);
    RUN_TEST(test_chan_select_skips_closed_unbuffered_send_channel);
    RUN_TEST(test_chan_select_skips_closed_unbuffered_recv_channel);
    RUN_TEST(test_chan_select_empty_returns_minus_one);
    RUN_TEST(test_chan_select_negative_count_does_nothing);
    return UNITY_END();
}
