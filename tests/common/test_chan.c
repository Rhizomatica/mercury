/* Channel select and closed-channel unit tests
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <time.h>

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

/* Two threads select on the same channel at once, with room (or a value) for
 * only one of them.  One must proceed and the other get -1; neither may wait. */
typedef struct {
    chan_t *ch;
    int send;
    atomic_int ready, done, won;
} race_t;

static int race_value = 7;

static void *race_worker(void *arg)
{
    race_t *r = arg;
    chan_t *chans[1] = { r->ch };
    void *msgs[1] = { &race_value };
    void *got = NULL;

    atomic_fetch_add(&r->ready, 1);
    while (atomic_load(&r->ready) < 2)
        sched_yield();

    int idx = r->send ? chan_select(NULL, 0, NULL, chans, 1, msgs)
                      : chan_select(chans, 1, &got, NULL, 0, NULL);
    if (idx == 0)
        atomic_fetch_add(&r->won, 1);
    atomic_fetch_add(&r->done, 1);
    return NULL;
}

/* Returns 1 when both threads came back by themselves and one of them won. */
static int race_once(chan_t *ch, int send)
{
    race_t r = { .ch = ch, .send = send };
    pthread_t t[2];
    for (int i = 0; i < 2; i++)
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&t[i], NULL, race_worker, &r));

    /* Up to 3 s: a thread that waits in the select never gets there. */
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (atomic_load(&r.done) < 2 && now.tv_sec - start.tv_sec < 3);
    int came_back = atomic_load(&r.done) == 2;

    if (!came_back)
        chan_close(ch);   /* let it go, so the join ends */
    for (int i = 0; i < 2; i++)
        pthread_join(t[i], NULL);
    return came_back && atomic_load(&r.won) == 1;
}

#define RACES 3000

void test_chan_select_send_never_waits_for_room(void)
{
    chan_t *ch = chan_init(1);
    TEST_ASSERT_NOT_NULL(ch);
    for (int i = 0; i < RACES; i++) {
        TEST_ASSERT_TRUE_MESSAGE(race_once(ch, 1), "a select waited for room");
        TEST_ASSERT_EQUAL_INT(1, chan_size(ch));
        TEST_ASSERT_EQUAL_INT(0, chan_recv(ch, NULL));
    }
    chan_dispose(ch);
}

void test_chan_select_recv_never_waits_for_a_value(void)
{
    chan_t *ch = chan_init(1);
    TEST_ASSERT_NOT_NULL(ch);
    for (int i = 0; i < RACES; i++) {
        TEST_ASSERT_EQUAL_INT(0, chan_send(ch, &race_value));
        TEST_ASSERT_TRUE_MESSAGE(race_once(ch, 0), "a select waited for a value");
        TEST_ASSERT_EQUAL_INT(0, chan_size(ch));
    }
    chan_dispose(ch);
}

static void *blocking_sender(void *ch)
{
    return chan_send(ch, &race_value) == 0 ? ch : NULL;
}

static void *blocking_receiver(void *ch)
{
    void *got = NULL;
    return chan_recv(ch, &got) == 0 ? got : NULL;
}

/* An unbuffered channel hands over to, or from, a thread already waiting on
 * it, and says it is not ready when there is none. */
void test_chan_select_unbuffered_hand_over(void)
{
    chan_t *ch = chan_init(0);
    TEST_ASSERT_NOT_NULL(ch);
    chan_t *chans[1] = { ch };
    void *msgs[1] = { &race_value };
    void *got = NULL, *ret = NULL;
    pthread_t t;

    TEST_ASSERT_EQUAL_INT(-1, chan_select(chans, 1, &got, NULL, 0, NULL));
    TEST_ASSERT_EQUAL_INT(-1, chan_select(NULL, 0, NULL, chans, 1, msgs));

    for (int i = 0; i < 200; i++) {
        got = NULL;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, blocking_sender, ch));
        while (chan_select(chans, 1, &got, NULL, 0, NULL) != 0)
            sched_yield();
        pthread_join(t, &ret);
        TEST_ASSERT_EQUAL_PTR(&race_value, got);
        TEST_ASSERT_EQUAL_PTR(ch, ret);

        TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, blocking_receiver, ch));
        while (chan_select(NULL, 0, NULL, chans, 1, msgs) != 0)
            sched_yield();
        pthread_join(t, &ret);
        TEST_ASSERT_EQUAL_PTR(&race_value, ret);
    }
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
    RUN_TEST(test_chan_select_send_never_waits_for_room);
    RUN_TEST(test_chan_select_recv_never_waits_for_a_value);
    RUN_TEST(test_chan_select_unbuffered_hand_over);
    return UNITY_END();
}
