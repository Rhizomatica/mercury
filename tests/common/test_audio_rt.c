/*
 * Real-time audio scheduling (common/audio_rt.c) unit tests.
 *
 * #481: real-time scheduling is off by default, and off it must change
 * nothing: the audio threads keep their scheduling policy, and the audio
 * rings keep the ordinary lock (audio_rt_wanted() is false).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
*/

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"
#include "audio_rt.h"

void setUp(void)
{
    unsetenv("MERCURY_RT_PRIORITY");
    audio_rt_set_priority(AUDIO_RT_DEFAULT_PRIORITY);
}

void tearDown(void)
{
    unsetenv("MERCURY_RT_PRIORITY");
    audio_rt_set_priority(AUDIO_RT_DEFAULT_PRIORITY);
}

void test_off_by_default(void)
{
    TEST_ASSERT_EQUAL_INT(0, AUDIO_RT_DEFAULT_PRIORITY);
    TEST_ASSERT_FALSE(audio_rt_wanted());
}

/* Off, audio_rt_enter() leaves the calling thread's policy and priority as
 * they were. */
void test_enter_when_off_changes_nothing(void)
{
    int pol0, pol1;
    struct sched_param sp0, sp1;
    memset(&sp0, 0, sizeof sp0);
    memset(&sp1, 0, sizeof sp1);
    TEST_ASSERT_EQUAL_INT(0, pthread_getschedparam(pthread_self(), &pol0, &sp0));
    audio_rt_enter("test");
    TEST_ASSERT_EQUAL_INT(0, pthread_getschedparam(pthread_self(), &pol1, &sp1));
    TEST_ASSERT_EQUAL_INT(pol0, pol1);
    TEST_ASSERT_EQUAL_INT(sp0.sched_priority, sp1.sched_priority);
}

/* The configured priority turns it on where it is supported, and
 * MERCURY_RT_PRIORITY overrides it either way; an invalid value is ignored. */
void test_config_and_environment_decide(void)
{
#if defined(AUDIO_RT_SUPPORTED)
    const bool on = true;
#else
    const bool on = false;
#endif
    audio_rt_set_priority(20);
    TEST_ASSERT_EQUAL(on, audio_rt_wanted());

    setenv("MERCURY_RT_PRIORITY", "0", 1);
    TEST_ASSERT_FALSE(audio_rt_wanted());

    audio_rt_set_priority(0);
    setenv("MERCURY_RT_PRIORITY", "20", 1);
    TEST_ASSERT_EQUAL(on, audio_rt_wanted());

    setenv("MERCURY_RT_PRIORITY", "abc", 1);
    TEST_ASSERT_FALSE(audio_rt_wanted());

    setenv("MERCURY_RT_PRIORITY", "", 1);
    TEST_ASSERT_FALSE(audio_rt_wanted());
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_by_default);
    RUN_TEST(test_enter_when_off_changes_nothing);
    RUN_TEST(test_config_and_environment_decide);
    return UNITY_END();
}
