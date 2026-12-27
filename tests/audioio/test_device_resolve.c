/*
 * Unit tests for saved audio device resolution.
 *
 * Verifies that when an ALSA plughw:X,Y index is occupied by a different card
 * than the saved friendly name, ONLY a unique (1) match opens automatically;
 * zero (0) and multiple (>=2) matches return a mismatch status and keep the
 * configured id intact (never clearing to "" / default).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>

#include "unity.h"
#include "device_resolve.h"
#include "audioio.h"

void setUp(void) {}
void tearDown(void) {}

void test_alsa_reused_index_zero_matches_refuses_open(void)
{
    const char ids[][AUDIO_DEV_STR_MAX] = {
        "plughw:0,0",
        "plughw:2,0",
    };
    const char names[][AUDIO_DEV_STR_MAX] = {
        "PCH Analog",
        "HDA Intel HDMI",
    };
    char out_id[AUDIO_DEV_STR_MAX] = "";
    int matches = -1;

    audio_resolve_result_t r = audio_resolve_reused_alsa_index(
        "plughw:2,0", "HDA Intel HDMI", "USB Audio CODEC",
        ids, names, 2, out_id, sizeof(out_id), &matches);

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_MISMATCH_NONE, r);
    TEST_ASSERT_EQUAL_INT(0, matches);
    /* Must keep configured id (never clear to "" or "default"). */
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", out_id);
}

void test_alsa_reused_index_one_match_opens_automatically(void)
{
    const char ids[][AUDIO_DEV_STR_MAX] = {
        "plughw:0,0",
        "plughw:2,0",
        "plughw:3,0",
    };
    const char names[][AUDIO_DEV_STR_MAX] = {
        "PCH Analog",
        "HDA Intel HDMI",
        "USB Audio CODEC",
    };
    char out_id[AUDIO_DEV_STR_MAX] = "";
    int matches = -1;

    audio_resolve_result_t r = audio_resolve_reused_alsa_index(
        "plughw:2,0", "HDA Intel HDMI", "USB Audio CODEC",
        ids, names, 3, out_id, sizeof(out_id), &matches);

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_OK, r);
    TEST_ASSERT_EQUAL_INT(1, matches);
    TEST_ASSERT_EQUAL_STRING("plughw:3,0", out_id);
}

void test_alsa_reused_index_two_matches_refuses_open(void)
{
    const char ids[][AUDIO_DEV_STR_MAX] = {
        "plughw:1,0",
        "plughw:2,0",
        "plughw:3,0",
    };
    const char names[][AUDIO_DEV_STR_MAX] = {
        "USB Audio CODEC",
        "HDA Intel HDMI",
        "USB Audio CODEC",
    };
    char out_id[AUDIO_DEV_STR_MAX] = "";
    int matches = -1;

    audio_resolve_result_t r = audio_resolve_reused_alsa_index(
        "plughw:2,0", "HDA Intel HDMI", "USB Audio CODEC",
        ids, names, 3, out_id, sizeof(out_id), &matches);

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_MISMATCH_AMBIGUOUS, r);
    TEST_ASSERT_EQUAL_INT(2, matches);
    /* Must keep configured id (never guess plughw:1,0/3,0 or clear to default). */
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", out_id);
}

void test_alsa_same_index_matching_name_opens_unchanged(void)
{
    const char ids[][AUDIO_DEV_STR_MAX] = {
        "plughw:2,0",
        "plughw:3,0",
    };
    const char names[][AUDIO_DEV_STR_MAX] = {
        "USB Audio CODEC",
        "USB Audio CODEC",
    };
    char out_id[AUDIO_DEV_STR_MAX] = "";
    int matches = -1;

    audio_resolve_result_t r = audio_resolve_reused_alsa_index(
        "plughw:2,0", "USB Audio CODEC", "usb audio codec",
        ids, names, 2, out_id, sizeof(out_id), &matches);

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_OK, r);
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", out_id);
}

void test_alsa_empty_saved_name_opens_unchanged(void)
{
    const char ids[][AUDIO_DEV_STR_MAX] = {
        "plughw:2,0",
    };
    const char names[][AUDIO_DEV_STR_MAX] = {
        "HDA Intel HDMI",
    };
    char out_id[AUDIO_DEV_STR_MAX] = "";

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_OK,
        audio_resolve_reused_alsa_index("plughw:2,0", "HDA Intel HDMI", "",
                                        ids, names, 1, out_id, sizeof(out_id), NULL));
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", out_id);

    TEST_ASSERT_EQUAL_INT(AUDIO_RESOLVE_OK,
        audio_resolve_reused_alsa_index("plughw:2,0", "HDA Intel HDMI", NULL,
                                        ids, names, 1, out_id, sizeof(out_id), NULL));
    TEST_ASSERT_EQUAL_STRING("plughw:2,0", out_id);
}

void test_instance_renumbering_is_windows_only(void)
{
    const char names[][AUDIO_DEV_STR_MAX] = { "Other", "Radio (2- RX)" };
    const char *saved = "Radio (1- RX)";
    int hit = -1;

    TEST_ASSERT_EQUAL_INT(0, audio_match_windows_instances(AUDIO_SUBSYSTEM_ALSA, saved, names, 2, &hit));
    TEST_ASSERT_EQUAL_INT(0, audio_match_windows_instances(AUDIO_SUBSYSTEM_PULSE, saved, names, 2, &hit));
    TEST_ASSERT_EQUAL_INT(0, audio_match_windows_instances(AUDIO_SUBSYSTEM_COREAUDIO, saved, names, 2, &hit));
    TEST_ASSERT_EQUAL_INT(1, audio_match_windows_instances(AUDIO_SUBSYSTEM_WASAPI, saved, names, 2, &hit));
    TEST_ASSERT_EQUAL_INT(1, hit);
    hit = -1;
    TEST_ASSERT_EQUAL_INT(1, audio_match_windows_instances(AUDIO_SUBSYSTEM_DSOUND, saved, names, 2, &hit));
    TEST_ASSERT_EQUAL_INT(1, hit);
}

void test_windows_instance_matches_report_ambiguity(void)
{
    const char names[][AUDIO_DEV_STR_MAX] = { "Radio (2- RX)", "Radio (3- RX)" };
    int hit = -1;

    TEST_ASSERT_EQUAL_INT(2, audio_match_windows_instances(
        AUDIO_SUBSYSTEM_WASAPI, "Radio (RX)", names, 2, &hit));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_instance_renumbering_is_windows_only);
    RUN_TEST(test_windows_instance_matches_report_ambiguity);
    RUN_TEST(test_alsa_reused_index_zero_matches_refuses_open);
    RUN_TEST(test_alsa_reused_index_one_match_opens_automatically);
    RUN_TEST(test_alsa_reused_index_two_matches_refuses_open);
    RUN_TEST(test_alsa_same_index_matching_name_opens_unchanged);
    RUN_TEST(test_alsa_empty_saved_name_opens_unchanged);
    return UNITY_END();
}
