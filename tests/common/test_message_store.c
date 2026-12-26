/* Message store unit tests
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "message_store.h"
#include "hermes_log.h"

#include "unity.h"

/* hermes_log stub so message_store.c links without the async logger. */
void hermes_logf(hermes_log_level_t level, const char *component,
                 const char *fmt, ...)
{
    (void)level; (void)component; (void)fmt;
}

static char TEST_PATH[] = "mercury_msgstore_test_XXXXXX";

static char get_buf[8192];

void setUp(void)
{
    remove(TEST_PATH);
}

void tearDown(void)
{
    msg_store_shutdown();
    remove(TEST_PATH);
}

void test_append_and_get_roundtrip(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_TX, "MYCALL", "hello world");

    TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"plane\":\"arq\""));
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"dir\":\"tx\""));
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"peer\":\"MYCALL\""));
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"hello world\""));
}

void test_feed_splits_on_newlines(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    const uint8_t data[] = "one\ntwo\nthree\n";
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "PEER", data, sizeof(data) - 1);

    TEST_ASSERT_EQUAL_size_t(3, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"one\""));
}

void test_feed_filters_binary(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    /* Control bytes (< 0x20) are not printable text. */
    const uint8_t binary[] = { 'A', 'B', 0x00, 'C', 'D', '\n', 'E', 0x01, '\n' };
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "PEER", binary, sizeof(binary));

    TEST_ASSERT_EQUAL_size_t(0, msg_store_count());
}

/* The 2026-09-12 case: a binary broadcast frame whose 0x0A bytes split it into
 * short runs that each contain no other control byte.  Checked line by line,
 * those runs were stored as chat. */
void test_feed_drops_binary_frame_whose_pieces_look_like_text(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 50));

    uint8_t frame[256];
    uint32_t x = 12345;
    for (size_t i = 0; i < sizeof(frame); i++)
    {
        x = x * 1103515245u + 12345u;
        frame[i] = (uint8_t)(x >> 16);
    }
    /* Plant newlines around a control-free run of high bytes, as found in the
     * polluted history, and make sure the frame also carries a control byte. */
    frame[40] = '\n';
    for (size_t i = 41; i < 52; i++) frame[i] |= 0x80;
    frame[52] = '\n';
    frame[100] = 0x01;
    /* A piece that is perfectly good text on its own.  Only dropping the whole
     * chunk keeps it out; the per-line checks would accept it. */
    frame[120] = '\n';
    frame[121] = 'o';
    frame[122] = 'k';
    frame[123] = '\n';

    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "", frame, sizeof(frame));

    TEST_ASSERT_EQUAL_size_t(0, msg_store_count());
}

void test_feed_rejects_invalid_utf8_line(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    /* No control bytes at all, but not UTF-8: a lone continuation byte, a lead
     * byte cut short, and an overlong encoding of '/'. */
    const uint8_t lone[]     = { 'a', 0x95, 'b', '\n' };
    const uint8_t cut[]      = { 'a', 0xE2, 0x9C, '\n' };
    const uint8_t overlong[] = { 0xC0, 0xAF, '\n' };
    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "P", lone, sizeof(lone));
    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "P", cut, sizeof(cut));
    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "P", overlong, sizeof(overlong));

    TEST_ASSERT_EQUAL_size_t(0, msg_store_count());
}

void test_feed_keeps_utf8_text_even_split_across_chunks(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    const char *whole = "Ol\xc3\xa1, Jos\xc3\xa9 \xe2\x9c\x93 73\n";
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "P", (const uint8_t *)whole, strlen(whole));
    /* The ARQ byte stream can cut a multi-byte character in two. */
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "P", (const uint8_t *)"Ol\xc3", 3);
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "P", (const uint8_t *)"\xa1\n", 2);

    TEST_ASSERT_EQUAL_size_t(2, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "Ol\xc3\xa1, Jos\xc3\xa9 \xe2\x9c\x93 73"));
    TEST_ASSERT_TRUE(msg_store_get(1, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"Ol\xc3\xa1\""));
}

void test_chat_right_after_a_binary_frame_is_kept(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    const uint8_t binary[] = { 'x', 0x00, 0xFF, 'y' };   /* no trailing newline */
    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "P", binary, sizeof(binary));
    msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, "P", (const uint8_t *)"hi\n", 3);

    TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"hi\""));
}

void test_feed_filters_overlong_line(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    static uint8_t longline[4096];
    memset(longline, 'x', sizeof(longline) - 1);
    longline[sizeof(longline) - 2] = '\n';
    longline[sizeof(longline) - 1] = '\0';

    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_TX, "P", longline, sizeof(longline) - 1);

    TEST_ASSERT_EQUAL_size_t(0, msg_store_count());
}

void test_persistence_reload(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    msg_store_append(MSG_PLANE_BCAST, MSG_DIR_TX, "ME", "persist me");
    TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
    msg_store_shutdown();

    /* Re-open the same file: the message must be loaded back. */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"persist me\""));
}

void test_ring_capacity(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 2));

    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", "m1");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", "m2");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", "m3");

    /* Only the two newest survive; oldest-first order is m2, m3. */
    TEST_ASSERT_EQUAL_size_t(2, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m2\""));
    TEST_ASSERT_TRUE(msg_store_get(1, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m3\""));
}

void test_get_out_of_range(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_size_t(0, msg_store_get(0, get_buf, sizeof(get_buf)));
    TEST_ASSERT_EQUAL_size_t(0, msg_store_get(5, get_buf, sizeof(get_buf)));
}

void test_reset_discards_partial_line(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    /* Session ends without a trailing newline; a reset must drop that residue
     * so the next session's message is stored alone with its own peer. */
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "AAA", (const uint8_t *)"hello", 5);
    msg_store_reset(MSG_PLANE_ARQ, MSG_DIR_RX);
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_RX, "BBB", (const uint8_t *)"hi\n", 3);

    TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"hi\""));
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"peer\":\"BBB\""));
    TEST_ASSERT_NULL(strstr(get_buf, "hello"));
}

void test_snapshot(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", "m1");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", "m2");

    size_t count = 0, len = 0;
    char *snap = msg_store_snapshot(&count, &len);
    TEST_ASSERT_NOT_NULL(snap);
    TEST_ASSERT_EQUAL_size_t(2, count);
    TEST_ASSERT_TRUE(len > 0);
    TEST_ASSERT_NOT_NULL(strstr(snap, "\"text\":\"m1\""));
    TEST_ASSERT_NOT_NULL(strstr(snap, "\"text\":\"m2\""));
    free(snap);
}

void test_snapshot_empty(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));

    size_t count = 99, len = 99;
    char *snap = msg_store_snapshot(&count, &len);
    TEST_ASSERT_NULL(snap);
    TEST_ASSERT_EQUAL_size_t(0, count);
    TEST_ASSERT_EQUAL_size_t(0, len);
}

void test_file_trimmed_at_shutdown(void)
{
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    for (int i = 1; i <= 20; i++)
    {
        char m[8];
        snprintf(m, sizeof(m), "m%d", i);
        msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", m);
    }

    /* In-memory ring keeps the last 3. */
    TEST_ASSERT_EQUAL_size_t(3, msg_store_count());

    /* During the session the file grows (bounded only by session traffic);
     * a clean shutdown trims it back down to the ring. */
    msg_store_shutdown();

    FILE *f = fopen(TEST_PATH, "r");
    TEST_ASSERT_NOT_NULL(f);
    int lines = 0;
    char line[8192];
    while (fgets(line, sizeof(line), f))
        lines++;
    fclose(f);
    TEST_ASSERT_EQUAL_INT(3, lines);

    /* A reload keeps exactly those last 3, oldest first. */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    TEST_ASSERT_EQUAL_size_t(3, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m18\""));
    TEST_ASSERT_TRUE(msg_store_get(2, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m20\""));
}

void test_file_trimmed_at_init(void)
{
    /* A first session writes 10 messages with a cap of 10 (no trim). */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    for (int i = 1; i <= 10; i++)
    {
        char m[8];
        snprintf(m, sizeof(m), "m%d", i);
        msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "P", m);
    }
    msg_store_shutdown();

    /* Re-opening with a smaller cap trims the oversized file to the last 3. */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    TEST_ASSERT_EQUAL_size_t(3, msg_store_count());
    TEST_ASSERT_TRUE(msg_store_get(0, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m8\""));
    TEST_ASSERT_TRUE(msg_store_get(2, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"text\":\"m10\""));

    /* The file is now 3 lines on disk too. */
    FILE *f = fopen(TEST_PATH, "r");
    TEST_ASSERT_NOT_NULL(f);
    int lines = 0;
    char line[8192];
    while (fgets(line, sizeof(line), f))
        lines++;
    fclose(f);
    TEST_ASSERT_EQUAL_INT(3, lines);
}

/* A client reads new messages by seq: every line has one, in order, never
 * reused -- across a restart and past the ring rolling over. */
void test_since_follows_seq_across_restart_and_rollover(void)
{
    char out[4096];
    uint64_t last = 99;

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "PU2UIT", "one");
    msg_store_append(MSG_PLANE_BCAST, MSG_DIR_TX, "PU2UIT", "two");
    TEST_ASSERT_EQUAL_UINT64(2, msg_store_last_seq());
    TEST_ASSERT_GREATER_THAN(0, msg_store_since(0, out, sizeof(out), &last));
    TEST_ASSERT_EQUAL_UINT64(2, last);
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":1,"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":2,"));
    TEST_ASSERT_EQUAL_UINT(0, msg_store_since(2, out, sizeof(out), &last));   /* nothing new */
    TEST_ASSERT_EQUAL_UINT64(2, last);
    msg_store_shutdown();

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));                   /* restart */
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "PU2UIT", "three");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "PU2UIT", "four");           /* "one" rolls off */
    TEST_ASSERT_EQUAL_UINT64(4, msg_store_last_seq());
    msg_store_since(1, out, sizeof(out), &last);
    TEST_ASSERT_EQUAL_UINT64(4, last);
    TEST_ASSERT_NULL(strstr(out, "\"text\":\"one\""));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":2,"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":4,"));
    msg_store_since(0, out, 40, &last);           /* too small for one line */
    TEST_ASSERT_EQUAL_UINT64(0, last);
    msg_store_shutdown();
}

/* A file from before seq gets one per line in load order, written back, so
 * the numbers stay put when old lines are trimmed off later. */
void test_legacy_file_is_numbered_and_kept(void)
{
    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"old1\"}\n", f);
    fputs("{\"ts\":2,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"old2\"}\n", f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_UINT64(2, msg_store_last_seq());
    msg_store_shutdown();

    char buf[512] = {0};
    f = fopen(TEST_PATH, "r");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_NOT_NULL(fgets(buf, sizeof(buf), f));
    fclose(f);
    const char *want = "{\"seq\":1,\"ts\":1,";
    TEST_ASSERT_EQUAL_INT(0, strncmp(buf, want, strlen(want)));
}

void test_out_of_order_and_negative_seq_are_renumbered(void)
{
    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"seq\":5,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"first\"}\n", f);
    fputs("{\"seq\":3,\"ts\":2,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"second\"}\n", f);
    fputs("{\"seq\":-1,\"ts\":3,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"third\"}\n", f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_UINT64(7, msg_store_last_seq());

    char out[4096];
    uint64_t last = 0;
    TEST_ASSERT_GREATER_THAN(0, msg_store_since(5, out, sizeof(out), &last));
    TEST_ASSERT_EQUAL_UINT64(7, last);
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":6,"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":7,"));
    TEST_ASSERT_NULL(strstr(out, "\"seq\":3,"));
    TEST_ASSERT_NULL(strstr(out, "\"seq\":-1,"));
    msg_store_shutdown();

    char buf[512] = {0};
    f = fopen(TEST_PATH, "r");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_NOT_NULL(fgets(buf, sizeof(buf), f));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"seq\":5,"));
    TEST_ASSERT_NOT_NULL(fgets(buf, sizeof(buf), f));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"seq\":6,"));
    TEST_ASSERT_NOT_NULL(fgets(buf, sizeof(buf), f));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"seq\":7,"));
    fclose(f);
}

void test_uint64_max_seq_is_renumbered(void)
{
    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"seq\":5,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"first\"}\n", f);
    fputs("{\"seq\":18446744073709551615,\"ts\":2,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"corrupt\"}\n", f);
    fputs("{\"seq\":12abc,\"ts\":3,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"garbage\"}\n", f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_UINT64(7, msg_store_last_seq());

    msg_store_append("arq", "rx", "A", "after");
    TEST_ASSERT_EQUAL_UINT64(8, msg_store_last_seq());

    char out[4096];
    uint64_t last = 0;
    TEST_ASSERT_GREATER_THAN(0, msg_store_since(5, out, sizeof(out), &last));
    TEST_ASSERT_EQUAL_UINT64(8, last);
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":6,"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":7,"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"seq\":8,"));
    TEST_ASSERT_NULL(strstr(out, "18446744073709551615"));
    TEST_ASSERT_NULL(strstr(out, "12abc"));
    msg_store_shutdown();
}

/* A seq just below UINT64_MAX is as corrupt: taken, it wraps last_seq to 0 a
 * message or two later, and a client's cursor then never sees a new line. */
void test_seq_near_uint64_max_does_not_wrap_later(void)
{
    static const char *const corrupt[] = {
        "18446744073709551614",     /* UINT64_MAX - 1 */
        "18446744069414584320",     /* the first one refused */
    };

    for (size_t i = 0; i < sizeof(corrupt) / sizeof(corrupt[0]); i++)
    {
        FILE *f = fopen(TEST_PATH, "w");
        TEST_ASSERT_NOT_NULL(f);
        fputs("{\"seq\":5,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"first\"}\n", f);
        fprintf(f, "{\"seq\":%s,\"ts\":2,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"corrupt\"}\n", corrupt[i]);
        fclose(f);

        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        TEST_ASSERT_EQUAL_UINT64(6, msg_store_last_seq());

        /* A client at the newest line gets each one stored after it. */
        uint64_t cursor = msg_store_last_seq();
        for (uint64_t want = 7; want <= 9; want++)
        {
            char out[1024];
            msg_store_append("arq", "rx", "A", "after");
            TEST_ASSERT_GREATER_THAN(0, msg_store_since(cursor, out, sizeof(out), &cursor));
            TEST_ASSERT_EQUAL_UINT64(want, cursor);
        }
        msg_store_shutdown();

        /* The file was rewritten with the good numbers. */
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        TEST_ASSERT_EQUAL_UINT64(9, msg_store_last_seq());
        TEST_ASSERT_TRUE(msg_store_get(1, get_buf, sizeof(get_buf)) > 0);
        TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"seq\":6,"));
        msg_store_shutdown();
    }
}

/* INT64_MAX is a likely value for a corrupt seq to have.  It is taken, so the
 * ones counted on from it are too, at each load: refused, they would start from
 * 1 again once the corrupt line is trimmed off, behind every client's cursor. */
void test_seq_past_int64_max_goes_on_after_a_restart(void)
{
    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"seq\":9223372036854775807,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"corrupt\"}\n", f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    for (int i = 0; i < 5; i++)
        msg_store_append("arq", "rx", "A", "before");
    uint64_t cursor = msg_store_last_seq();
    TEST_ASSERT_EQUAL_UINT64((uint64_t)INT64_MAX + 5, cursor);
    msg_store_shutdown();                           /* trims the corrupt line */

    char out[1024];
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 3));
    TEST_ASSERT_EQUAL_UINT64(cursor, msg_store_last_seq());
    msg_store_append("arq", "rx", "A", "after");
    TEST_ASSERT_GREATER_THAN(0, msg_store_since(cursor, out, sizeof(out), &cursor));
    TEST_ASSERT_NOT_NULL(strstr(out, "\"text\":\"after\""));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)INT64_MAX + 6, cursor);
    msg_store_shutdown();
}

/* Whitespace on either side of the number is valid JSON (Python's json.dumps
 * puts a space after every colon): such a seq is kept.  Whitespace followed by
 * anything else is not. */
void test_seq_with_whitespace_around_it_is_kept(void)
{
    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"seq\": 50,\"ts\":0,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"dumps\"}\n", f);
    fputs("{\"seq\":\t 60 ,\"ts\":0,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"both\"}\n", f);
    fputs("{\"seq\":100 ,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"space\"}\n", f);
    fputs("{\"seq\":200\t ,\"ts\":2,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"tab\"}\n", f);
    fputs("{\"seq\":900 x,\"ts\":3,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"garbage\"}\n", f);
    fputs("{\"seq\": -7,\"ts\":3,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"negative\"}\n", f);
    fputs("{\"ts\":4,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"last\",\"seq\":300 }\n", f);
    fclose(f);

    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_size_t(7, msg_store_count());
    TEST_ASSERT_EQUAL_UINT64(300, msg_store_last_seq());

    static const uint64_t want[] = { 50, 60, 100, 200, 201, 202, 300 };
    char out[4096];
    uint64_t last = 0;
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
    {
        /* Only this line and the later ones come after want[i] - 1. */
        TEST_ASSERT_GREATER_THAN(0, msg_store_since(want[i] - 1, out, sizeof(out), &last));
        TEST_ASSERT_EQUAL_UINT64(300, last);
        TEST_ASSERT_TRUE(msg_store_get(i, get_buf, sizeof(get_buf)) > 0);
        TEST_ASSERT_EQUAL_INT(0, strncmp(out, get_buf, strlen(get_buf)));
    }
    TEST_ASSERT_TRUE(msg_store_get(4, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"seq\":201,"));
    TEST_ASSERT_TRUE(msg_store_get(5, get_buf, sizeof(get_buf)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(get_buf, "\"seq\":202,"));
    msg_store_shutdown();
}

int main(void)
{
    /* Concurrent suites must not share the store or its .tmp rewrite. */
    int fd = mkstemp(TEST_PATH);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);
    UNITY_BEGIN();
    RUN_TEST(test_append_and_get_roundtrip);
    RUN_TEST(test_since_follows_seq_across_restart_and_rollover);
    RUN_TEST(test_legacy_file_is_numbered_and_kept);
    RUN_TEST(test_out_of_order_and_negative_seq_are_renumbered);
    RUN_TEST(test_uint64_max_seq_is_renumbered);
    RUN_TEST(test_seq_near_uint64_max_does_not_wrap_later);
    RUN_TEST(test_seq_past_int64_max_goes_on_after_a_restart);
    RUN_TEST(test_seq_with_whitespace_around_it_is_kept);
    RUN_TEST(test_feed_splits_on_newlines);
    RUN_TEST(test_feed_filters_binary);
    RUN_TEST(test_feed_drops_binary_frame_whose_pieces_look_like_text);
    RUN_TEST(test_feed_rejects_invalid_utf8_line);
    RUN_TEST(test_feed_keeps_utf8_text_even_split_across_chunks);
    RUN_TEST(test_chat_right_after_a_binary_frame_is_kept);
    RUN_TEST(test_feed_filters_overlong_line);
    RUN_TEST(test_persistence_reload);
    RUN_TEST(test_ring_capacity);
    RUN_TEST(test_get_out_of_range);
    RUN_TEST(test_reset_discards_partial_line);
    RUN_TEST(test_snapshot);
    RUN_TEST(test_snapshot_empty);
    RUN_TEST(test_file_trimmed_at_shutdown);
    RUN_TEST(test_file_trimmed_at_init);
    return UNITY_END();
}
