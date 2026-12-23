/*
 * A cut must follow a carousel keydown across the action queue, even
 * when the TX worker is preempted immediately after dequeue.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "arq_modem.h"

void setUp(void)
{
    TEST_ASSERT_EQUAL_INT(0, arq_modem_queue_init(4));
}

void tearDown(void)
{
    arq_modem_queue_shutdown();
}

static void test_cut_before_dequeue(void)
{
    arq_action_t data = {.type = ARQ_ACTION_TX_KEYDOWN};
    arq_action_t disconnect = {.type = ARQ_ACTION_TX_CONTROL};
    arq_action_t taken;
    unsigned before = arq_modem_cut_generation();

    TEST_ASSERT_EQUAL_INT(0, arq_modem_enqueue(&data));
    arq_modem_cut_tx("ABORT");
    TEST_ASSERT_EQUAL_INT(0, arq_modem_enqueue(&disconnect));

    /* Control takes priority. Moving the old action in the ring must
     * preserve its generation, not give it the DISCONNECT's. */
    TEST_ASSERT_TRUE(arq_modem_dequeue(&taken, 0));
    TEST_ASSERT_EQUAL_INT(ARQ_ACTION_TX_CONTROL, taken.type);
    TEST_ASSERT_EQUAL_UINT(arq_modem_cut_generation(), taken.cut_gen);
    TEST_ASSERT_NOT_EQUAL(before, taken.cut_gen);
    TEST_ASSERT_TRUE(arq_modem_dequeue(&taken, 0));
    TEST_ASSERT_EQUAL_INT(ARQ_ACTION_TX_KEYDOWN, taken.type);
    TEST_ASSERT_EQUAL_UINT(before, taken.cut_gen);
}

static void test_cut_after_dequeue(void)
{
    arq_action_t data = {.type = ARQ_ACTION_TX_KEYDOWN};
    arq_action_t taken;
    TEST_ASSERT_EQUAL_INT(0, arq_modem_enqueue(&data));
    TEST_ASSERT_TRUE(arq_modem_dequeue(&taken, 0));
    TEST_ASSERT_EQUAL_UINT(arq_modem_cut_generation(), taken.cut_gen);
    arq_modem_cut_tx("link lost");
    TEST_ASSERT_NOT_EQUAL(arq_modem_cut_generation(), taken.cut_gen);

    TEST_ASSERT_EQUAL_INT(0, arq_modem_enqueue(&data));
    TEST_ASSERT_TRUE(arq_modem_dequeue(&taken, 0));
    TEST_ASSERT_EQUAL_UINT(arq_modem_cut_generation(), taken.cut_gen);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_cut_before_dequeue);
    RUN_TEST(test_cut_after_dequeue);
    return UNITY_END();
}
