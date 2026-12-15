/*
 * Unit tests for audio_fallback_should_probe() and audio_fallback_select().
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <string.h>

#include "unity.h"
#include "audio_fallback.h"

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    int  pass_subsys;
    int  tried[8];
    int  n_tried;
    const char *errors[8];
    int  rcs[8];
} mock_ctx_t;

static const char *mock_name(int subsys)
{
    switch (subsys) {
    case 0: return "alsa";
    case 1: return "pulse";
    case 2: return "oss";
    case 3: return "wasapi";
    case 4: return "dsound";
    default: return "unknown";
    }
}

static int mock_try(int subsys, char *errbuf, size_t errsz, void *ctx_ptr)
{
    mock_ctx_t *m = (mock_ctx_t *)ctx_ptr;
    int idx = m->n_tried;
    if (idx < 8)
        m->tried[idx] = subsys;
    m->n_tried++;

    if (subsys == m->pass_subsys)
        return 0;

    if (idx < 8 && m->errors[idx])
        snprintf(errbuf, errsz, "%s", m->errors[idx]);
    return (idx < 8 && m->rcs[idx] != 0) ? m->rcs[idx] : -1;
}

void test_should_probe_only_when_auto_and_no_explicit_devices(void)
{
    TEST_ASSERT_TRUE(audio_fallback_should_probe(-1, NULL, NULL));
    TEST_ASSERT_TRUE(audio_fallback_should_probe(-1, "", ""));
    TEST_ASSERT_FALSE(audio_fallback_should_probe(0, "", ""));
    TEST_ASSERT_FALSE(audio_fallback_should_probe(1, NULL, NULL));
    TEST_ASSERT_FALSE(audio_fallback_should_probe(-1, "plughw:0,0", ""));
    TEST_ASSERT_FALSE(audio_fallback_should_probe(-1, "", "hw:1,0"));
    TEST_ASSERT_FALSE(audio_fallback_should_probe(-1, "default", "default"));
}

void test_select_stops_on_first_healthy(void)
{
    int cands[] = {0, 1, 2};
    mock_ctx_t m = {.pass_subsys = 0};
    int chosen = -1;
    char summary[192] = "dirty";

    int rc = audio_fallback_select(cands, 3, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_EQUAL_INT(0, chosen);
    TEST_ASSERT_EQUAL_INT(1, m.n_tried);
    TEST_ASSERT_EQUAL_STRING("", summary);
}

void test_select_falls_back_alsa_to_pulse(void)
{
    int cands[] = {0, 1};
    mock_ctx_t m = {
        .pass_subsys = 1,
        .errors = {"Invalid argument", NULL},
    };
    int chosen = -1;
    char summary[192] = "dirty";

    int rc = audio_fallback_select(cands, 2, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_EQUAL_INT(1, chosen);
    TEST_ASSERT_EQUAL_INT(2, m.n_tried);
    TEST_ASSERT_EQUAL_INT(0, m.tried[0]);
    TEST_ASSERT_EQUAL_INT(1, m.tried[1]);
    TEST_ASSERT_EQUAL_STRING("", summary);
}

void test_select_timeout_moves_to_third_candidate(void)
{
    int cands[] = {0, 1, 2};
    mock_ctx_t m = {
        .pass_subsys = 2,
        .errors = {"Invalid argument", "timed out after 3000 ms", NULL},
    };
    int chosen = -1;
    char summary[192];

    int rc = audio_fallback_select(cands, 3, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_EQUAL_INT(2, chosen);
    TEST_ASSERT_EQUAL_INT(3, m.n_tried);
}

void test_select_all_fail_sanitizes_json_chars(void)
{
    int cands[] = {0, 1};
    mock_ctx_t m = {
        .pass_subsys = -99,
        .errors = {"bad \"quote\"\nand\\slash", "Connection refused"},
    };
    int chosen = -1;
    char summary[192];

    int rc = audio_fallback_select(cands, 2, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_EQUAL_INT(1, chosen);
    TEST_ASSERT_NOT_NULL(strstr(summary, "all audio subsystems failed:"));
    TEST_ASSERT_NULL(strchr(summary, '"'));
    TEST_ASSERT_NULL(strchr(summary, '\\'));
    TEST_ASSERT_NULL(strchr(summary, '\n'));
}

void test_select_empty_error_falls_back_to_default_phrase(void)
{
    int cands[] = {0, 1};
    mock_ctx_t m = {.pass_subsys = -99};
    int chosen = -1;
    char summary[192];

    int rc = audio_fallback_select(cands, 2, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_NOT_NULL(strstr(summary, "alsa (failed to start)"));
    TEST_ASSERT_NOT_NULL(strstr(summary, "pulse (failed to start)"));
}

void test_select_single_candidate_omits_all_prefix(void)
{
    int cands[] = {3};
    mock_ctx_t m = {
        .pass_subsys = -99,
        .errors = {"no audio endpoint"},
    };
    int chosen = -1;
    char summary[192];

    int rc = audio_fallback_select(cands, 1, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_EQUAL_INT(3, chosen);
    TEST_ASSERT_NULL(strstr(summary, "all audio subsystems failed"));
    TEST_ASSERT_EQUAL_STRING("no audio endpoint", summary);
}

void test_select_empty_candidates_safe(void)
{
    mock_ctx_t m = {.pass_subsys = 0};
    int chosen = 42;
    char summary[192];

    int rc = audio_fallback_select(NULL, 0, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_EQUAL_INT(-1, chosen);
    TEST_ASSERT_EQUAL_INT(0, m.n_tried);
}

void test_select_timeout_rc_minus_two_uses_timed_out_phrase(void)
{
    int cands[] = {0, 1};
    mock_ctx_t m = {
        .pass_subsys = -99,
        .errors = {NULL, "timed out after 3000 ms"},
        .rcs = {-2, -2},
    };
    int chosen = -1;
    char summary[192];

    int rc = audio_fallback_select(cands, 2, mock_try, &m, mock_name,
                                   &chosen, summary, sizeof(summary));
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_NOT_NULL(strstr(summary, "alsa (timed out)"));
    TEST_ASSERT_NOT_NULL(strstr(summary, "pulse (timed out after 3000 ms)"));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_should_probe_only_when_auto_and_no_explicit_devices);
    RUN_TEST(test_select_stops_on_first_healthy);
    RUN_TEST(test_select_falls_back_alsa_to_pulse);
    RUN_TEST(test_select_timeout_moves_to_third_candidate);
    RUN_TEST(test_select_all_fail_sanitizes_json_chars);
    RUN_TEST(test_select_empty_error_falls_back_to_default_phrase);
    RUN_TEST(test_select_single_candidate_omits_all_prefix);
    RUN_TEST(test_select_empty_candidates_safe);
    RUN_TEST(test_select_timeout_rc_minus_two_uses_timed_out_phrase);
    return UNITY_END();
}
