/* Message store unit tests
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdbool.h>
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

static char BAD_PATH[sizeof(TEST_PATH) + 4];    /* where damaged lines go */

static char get_buf[8192];

void setUp(void)
{
    snprintf(BAD_PATH, sizeof(BAD_PATH), "%s.bad", TEST_PATH);
    remove(TEST_PATH);
    remove(BAD_PATH);
}

void tearDown(void)
{
    msg_store_shutdown();
    remove(TEST_PATH);
    remove(BAD_PATH);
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

/* ---- a file damaged by a crash or power loss ---- */

#define REC(seq, text) "{\"seq\":" seq ",\"ts\":1,\"ms\":0,\"plane\":\"arq\"," \
                       "\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"" text "\"}"

static void write_store_file(const char *data, size_t len)
{
    FILE *f = fopen(TEST_PATH, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(len, fwrite(data, 1, len, f));
    TEST_ASSERT_EQUAL_INT(0, fclose(f));
}

static void check_file(const char *path, const char *want, const char *what)
{
    static char buf[32768];
    FILE *f = fopen(path, "r");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, what);
    buf[fread(buf, 1, sizeof(buf) - 1, f)] = '\0';
    fclose(f);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(want, buf, what);
}

/* The store holds exactly these texts, in this order, each in a record that is
 * whole and has a higher seq than the one before. */
static void check_texts(const char *const *texts, size_t n, const char *what)
{
    uint64_t prev = 0;
    TEST_ASSERT_EQUAL_size_t_MESSAGE(n, msg_store_count(), what);
    for (size_t i = 0; i < n; i++)
    {
        char want[64];
        unsigned long long seq = 0;
        size_t len = msg_store_get(i, get_buf, sizeof(get_buf));
        snprintf(want, sizeof(want), "\"text\":\"%s\"}", texts[i]);
        TEST_ASSERT_TRUE_MESSAGE(len > strlen(want), what);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(want, get_buf + len - strlen(want), what);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, sscanf(get_buf, "{\"seq\":%llu,\"ts\":", &seq), what);
        TEST_ASSERT_NULL_MESSAGE(strstr(get_buf + 1, "{\"seq\":"), what);
        TEST_ASSERT_TRUE_MESSAGE(seq > prev, what);
        prev = seq;
    }
}

/* Wherever the last record was cut off, it alone is lost: the ones before it
 * and the ones stored after it are there, also after another restart. */
void test_record_cut_off_at_any_byte_is_dropped(void)
{
    static const char good[] = REC("5", "good") "\n";
    static const char last[] = REC("6", "a \\\"b\\\" \\\\ {");
    const size_t glen = sizeof(good) - 1, llen = sizeof(last) - 1;
    char data[512];

    memcpy(data, good, glen);
    memcpy(data + glen, last, llen);
    for (size_t cut = 1; cut <= llen; cut++)
    {
        char what[32];
        snprintf(what, sizeof(what), "cut at %u", (unsigned)cut);
        const bool complete = (cut == llen);        /* only its '\n' is missing */
        const char *with[]    = { "good", "a \\\"b\\\" \\\\ {", "new1", "new2" };
        const char *without[] = { "good", "new1", "new2" };
        const char *const *want = complete ? with : without;
        const size_t before = complete ? 2 : 1;

        write_store_file(data, glen + cut);
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        check_texts(want, before, what);
        msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new1");
        msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new2");
        check_texts(want, before + 2, what);
        msg_store_shutdown();

        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        check_texts(want, before + 2, what);
        msg_store_shutdown();
    }
}

/* Earlier versions wrote the next record on the line of the one cut off. */
void test_records_joined_after_a_cut_are_taken_apart(void)
{
    static const char good[] = REC("5", "good") "\n";
    static const char last[] = REC("6", "cut");
    static const char rest[] = REC("7", "joined") "\n" REC("8", "next") "\n";
    const size_t glen = sizeof(good) - 1, llen = sizeof(last) - 1, rlen = sizeof(rest) - 1;
    char data[512];

    for (size_t cut = 1; cut <= llen; cut++)
    {
        char what[32];
        snprintf(what, sizeof(what), "cut at %u", (unsigned)cut);
        const char *with[]    = { "good", "cut", "joined", "next" };
        const char *without[] = { "good", "joined", "next" };

        memcpy(data, good, glen);
        memcpy(data + glen, last, cut);
        memcpy(data + glen + cut, rest, rlen);
        write_store_file(data, glen + cut + rlen);
        for (int start = 0; start < 2; start++)     /* as found, and as rewritten */
        {
            TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
            if (cut == llen)
                check_texts(with, 4, what);
            else
                check_texts(without, 3, what);
            msg_store_shutdown();
        }
    }
}

/* A block that was allocated but never written reads as NULs. */
void test_nuls_left_by_a_crash_do_not_hide_the_next_record(void)
{
    static const char good[] = REC("5", "good") "\n";
    static const char next[] = REC("6", "next") "\n";
    const size_t glen = sizeof(good) - 1, nlen = sizeof(next) - 1;
    static char data[12000];
    const char *texts[] = { "good", "next", "new" };

    memset(data, 0, sizeof(data));
    memcpy(data, good, glen);
    memcpy(data + 11000, next, nlen);
    write_store_file(data, 11000 + nlen);
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 2, "NULs before a record");
    msg_store_shutdown();

    memset(data, 0, sizeof(data));
    memcpy(data, good, glen);
    memcpy(data + glen, next, nlen);
    write_store_file(data, 11000);                  /* NULs at the end */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 2, "NULs at the end");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new");
    msg_store_shutdown();
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 3, "NULs at the end, after a restart");
    msg_store_shutdown();
}

/* What was on either side of the NULs is not one message. */
void test_parts_around_nuls_are_not_joined(void)
{
    static const char first[] = "{\"seq\":6,\"ts\":1,\"ms\":0,\"plane\":\"arq\","
                                "\"dir\":\"rx\",\"peer\":\"A\",\"text\":\"do not ";
    static const char second[] = "transmit now\"}\n" REC("9", "next") "\n";
    const char *texts[] = { "good", "next", "new" };
    char data[1024] = REC("5", "good") "\n";
    size_t n = strlen(data);

    memcpy(data + n, first, sizeof(first) - 1);
    n += sizeof(first) - 1 + 300;
    memcpy(data + n, second, sizeof(second) - 1);
    write_store_file(data, n + sizeof(second) - 1);
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 2, "parts around NULs");
    TEST_ASSERT_EQUAL_UINT64(9, msg_store_last_seq());
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new");
    msg_store_shutdown();
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 3, "parts around NULs, after a restart");
    msg_store_shutdown();
}

/* A complete record is kept whatever follows it on its line. */
void test_junk_behind_a_complete_record_does_not_drop_it(void)
{
    static const char *const junk[] = { "}", "garbage", "{", "{\"se", "{\"seq\"", ",{\"x\":", "[1]" };
    const char *texts[] = { "good", "next" };

    for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
    {
        char data[512], bad[32];
        remove(BAD_PATH);
        snprintf(data, sizeof(data), "%s%s\n%s\n", REC("5", "good"), junk[i], REC("8", "next"));
        write_store_file(data, strlen(data));
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        check_texts(texts, 2, junk[i]);
        TEST_ASSERT_EQUAL_UINT64(8, msg_store_last_seq());
        msg_store_shutdown();
        check_file(TEST_PATH, REC("5", "good") "\n" REC("8", "next") "\n", junk[i]);
        snprintf(bad, sizeof(bad), "%s\n", junk[i]);
        check_file(BAD_PATH, bad, junk[i]);
    }
}

/* A line that is not a record has no seq: the records behind it keep theirs. */
void test_junk_between_records_does_not_shift_their_seq(void)
{
    static const char data[] = "\xEF\xBB\xBF" REC("1", "a") "\n" "garbage\n" REC("2", "b") "\n" REC("3", "c") "\n";

    write_store_file(data, sizeof(data) - 1);
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_UINT64(3, msg_store_last_seq());
    msg_store_shutdown();
    check_file(TEST_PATH, REC("1", "a") "\n" REC("2", "b") "\n" REC("3", "c") "\n", "records");
    check_file(BAD_PATH, "\xEF\xBB\xBF\ngarbage\n", "junk");
}

/* Nothing that is removed from the file is lost, and earlier damage stays. */
void test_damaged_lines_are_saved_when_removed(void)
{
    static char data[24000], want[24000];
    const size_t longer = 20000;                    /* than a line buffer */
    const char *texts[] = { "good", "next" };

    snprintf(data, sizeof(data), "%s\n{\"seq\":6,\"ts\":17%s\n", REC("5", "good"), REC("7", "next"));
    write_store_file(data, strlen(data));
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 2, "first damage");
    msg_store_shutdown();
    check_file(BAD_PATH, "{\"seq\":6,\"ts\":17\n", "first damage");

    snprintf(data, sizeof(data), "%s\n", REC("5", "good"));
    size_t n = strlen(data);
    memset(data + n, 'x', longer);
    snprintf(data + n + longer, sizeof(data) - n - longer, "\n%s\n", REC("7", "next"));
    write_store_file(data, strlen(data));
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    check_texts(texts, 2, "a very long line");
    msg_store_shutdown();

    FILE *f = fopen(BAD_PATH, "r");
    TEST_ASSERT_NOT_NULL(f);
    want[fread(want, 1, sizeof(want) - 1, f)] = '\0';
    fclose(f);
    size_t xs = 0;
    for (const char *p = want; *p; p++)
        xs += (*p == 'x');
    TEST_ASSERT_EQUAL_size_t(longer, xs);
    const char *earlier = "{\"seq\":6,\"ts\":17\nx";
    TEST_ASSERT_EQUAL_INT(0, strncmp(want, earlier, strlen(earlier)));
}

/* A [store] path set to some other file by mistake must not empty that file. */
void test_file_without_a_message_is_not_rewritten(void)
{
    static const char config[] = "# settings\n[main]\nkey = {1}\n\nother = 2\n";
    const char *texts[] = { "new", "newer" };

    write_store_file(config, sizeof(config) - 1);
    for (int start = 0; start < 2; start++)
    {
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 2));
        TEST_ASSERT_EQUAL_size_t(0, msg_store_count());
        msg_store_shutdown();
        check_file(TEST_PATH, config, "no message stored");
    }

    /* With messages in it too it is a store: its other lines are moved. */
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 2));
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new");
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "newer");
    msg_store_shutdown();
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 2));
    check_texts(texts, 2, "messages stored");
    msg_store_shutdown();
    check_file(BAD_PATH, "# settings\n[main]\nkey = {1}\nother = 2\n", "messages stored");
}

/* A client may have taken the message before its record was cut off, and it may
 * take several starts until there is a new one. */
void test_seq_of_a_dropped_record_is_not_reused(void)
{
    static const char data[] = REC("5", "good") "\n" "{\"seq\":9,\"ts\":17";
    char out[512];
    uint64_t last = 0;

    write_store_file(data, sizeof(data) - 1);
    for (int start = 0; start < 3; start++)
    {
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        TEST_ASSERT_EQUAL_size_t(1, msg_store_count());
        TEST_ASSERT_EQUAL_UINT64(9, msg_store_last_seq());
        msg_store_shutdown();
    }
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new");
    TEST_ASSERT_GREATER_THAN(0, msg_store_since(9, out, sizeof(out), &last));
    TEST_ASSERT_EQUAL_UINT64(10, last);
    msg_store_shutdown();
    check_file(BAD_PATH, "{\"seq\":9,\"ts\":17\n", "moved once a newer message is stored");
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_size_t(2, msg_store_count());
    TEST_ASSERT_EQUAL_UINT64(10, msg_store_last_seq());
    msg_store_shutdown();
}

/* Valid JSON is kept as it is, also what this store would not write. */
void test_any_complete_record_is_kept(void)
{
    static const char *const lines[] = {
        "{\"seq\":1,\"ts\":-1,\"x\":[],\"y\":{},\"text\":\"a\"}",
        "{\"seq\":2,\"ts\":1.5e-3,\"x\":[1, 0, true,false , null],\"text\":\"\\u00e9\\/\\b\"}",
        "{ \"seq\":3, \"meta\" : {\"ts\":4,\"n\":[{\"seq\":9}]}, \"text\" : \"{\\\"ts\\\":1\" } ",
        "{\"seq\":4,\"text\":\"ol\xc3\xa1\"}",
    };
    static const char *const broken[] = {
        "{\"seq\":4,\"text\":\"a\",}", "{\"seq\":4,\"text\":\"\\x\"}", "{\"seq\":4,\"x\":01}",
        "{\"seq\":4,\"x\":[1,2}", "{\"seq\":4,\"x\":1 \"y\":2}", "{\"seq\":4,\"x\":tru}", "{\"seq\":4,\"x\":1.}",
        "{\"seq\":4,\"x\":-}", "{\"seq\":4,\"text\":\"\\u12g4\"}", "[4]", "4", "text",
        "{\"seq\":4,\"x\":[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]}",
    };
    char data[1024] = "";

    for (size_t i = 0; i < 4; i++)
        snprintf(data + strlen(data), sizeof(data) - strlen(data), "%s\n", lines[i]);
    write_store_file(data, strlen(data));
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
    TEST_ASSERT_EQUAL_size_t(4, msg_store_count());
    for (size_t i = 0; i < 4; i++)
    {
        TEST_ASSERT_TRUE(msg_store_get(i, get_buf, sizeof(get_buf)) > 0);
        TEST_ASSERT_EQUAL_STRING(lines[i], get_buf);
    }
    msg_store_shutdown();

    for (size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); i++)
    {
        snprintf(data, sizeof(data), "%s\n", broken[i]);
        write_store_file(data, strlen(data));
        TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, 10));
        TEST_ASSERT_EQUAL_size_t_MESSAGE(0, msg_store_count(), broken[i]);
        msg_store_shutdown();
    }
}

/* ---- seq of a loaded file ---- */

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
    RUN_TEST(test_record_cut_off_at_any_byte_is_dropped);
    RUN_TEST(test_records_joined_after_a_cut_are_taken_apart);
    RUN_TEST(test_nuls_left_by_a_crash_do_not_hide_the_next_record);
    RUN_TEST(test_parts_around_nuls_are_not_joined);
    RUN_TEST(test_junk_behind_a_complete_record_does_not_drop_it);
    RUN_TEST(test_junk_between_records_does_not_shift_their_seq);
    RUN_TEST(test_damaged_lines_are_saved_when_removed);
    RUN_TEST(test_file_without_a_message_is_not_rewritten);
    RUN_TEST(test_seq_of_a_dropped_record_is_not_reused);
    RUN_TEST(test_any_complete_record_is_kept);
    return UNITY_END();
}
