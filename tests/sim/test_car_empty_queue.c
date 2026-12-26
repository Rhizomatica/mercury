/* tests/sim/test_car_empty_queue.c -- the application's queue is emptied
 * (CLEANTXBUFFER) after the round being built saw bytes in it and before it
 * reads them.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static car_frame_t fr[CAR_KEYDOWN_MAX];
static size_t have;          /* what a read gives */
static int reads;

/* The check sees bytes; whether they are still there is the read's answer.
 * It stops after a few reads, so a build that goes on asking still ends. */
static size_t pending(void *ctx) { (void)ctx; return reads < 5 ? 100 : 0; }
static size_t take(void *ctx, uint8_t *buf, size_t len)
{
    (void)ctx;
    size_t n = have < len ? have : len;
    memset(buf, 'x', n);
    have -= n;
    reads++;
    return n;
}

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.tx_pending = pending;
    io.tx_read = take;
    have = 0;
    reads = 0;
    car_init(&car, &io, 3, 3);
}
void tearDown(void) {}

/* No block is open and none opens: there is no last block to look at. */
void test_nothing_to_read_and_no_block_open(void)
{
    TEST_ASSERT_EQUAL_INT(0, build_round(&car, 3, 4, 1, fr, 0));
    TEST_ASSERT_EQUAL_INT(1, reads);
    TEST_ASSERT_EQUAL_INT(0, car.nsb);
}

/* A block is open: the round carries it, and it is not counted twice. */
void test_nothing_more_to_read_behind_an_open_block(void)
{
    have = 100;
    TEST_ASSERT_GREATER_THAN_INT(0, build_round(&car, 3, 4, 1, fr, 0));
    TEST_ASSERT_EQUAL_INT(1, car.nsb);
    TEST_ASSERT_EQUAL_INT(2, reads);      /* the block, then the empty queue */
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_nothing_to_read_and_no_block_open);
    RUN_TEST(test_nothing_more_to_read_behind_an_open_block);
    return UNITY_END();
}
