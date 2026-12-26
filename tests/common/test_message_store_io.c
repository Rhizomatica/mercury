/* Message store unit tests: read and write errors of its files.
 *
 * Builds message_store.c in, with getc(), ferror() and fopen() replaced.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unity.h"

static long fail_read_at = -1;      /* the read of this byte fails, once there */
static long bytes_read;
static bool read_failed;
static bool fail_bad_file;          /* "<path>.bad" cannot be opened */

static int test_getc(FILE *f)
{
    if (fail_read_at >= 0 && bytes_read >= fail_read_at)
    {
        read_failed = true;
        return EOF;
    }
    bytes_read++;
    return fgetc(f);
}

static int test_ferror(FILE *f)
{
    return read_failed || ferror(f);
}

static FILE *test_fopen(const char *path, const char *mode)
{
    size_t len = strlen(path);
    if (fail_bad_file && len > 4 && strcmp(path + len - 4, ".bad") == 0)
    {
        errno = EACCES;
        return NULL;
    }
    return fopen(path, mode);
}

#undef getc
#undef ferror
#define getc(f)         test_getc(f)
#define ferror(f)       test_ferror(f)
#define fopen(p, m)     test_fopen(p, m)
#include "../../common/message_store.c"
#undef getc
#undef ferror
#undef fopen

/* hermes_log stub so message_store.c links without the async logger. */
void hermes_logf(hermes_log_level_t level, const char *component,
                 const char *fmt, ...)
{
    (void)level; (void)component; (void)fmt;
}

static char TEST_PATH[] = "mercury_msgstore_test_XXXXXX";
static char BAD_PATH[sizeof(TEST_PATH) + 4];

#define LINES 20

static char before[8192], after[8192];

static void start(int max_lines)
{
    bytes_read = 0;
    read_failed = false;
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(TEST_PATH, max_lines));
}

static void read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    TEST_ASSERT_NOT_NULL(f);
    buf[fread(buf, 1, cap - 1, f)] = '\0';
    fclose(f);
}

void setUp(void)
{
    snprintf(BAD_PATH, sizeof(BAD_PATH), "%s.bad", TEST_PATH);
    remove(TEST_PATH);
    remove(BAD_PATH);
    fail_read_at = -1;
    fail_bad_file = false;

    FILE *f = fopen(TEST_PATH, "w");
    TEST_ASSERT_NOT_NULL(f);
    for (int i = 1; i <= LINES; i++)
        fprintf(f, "{\"seq\":%d,\"ts\":1,\"ms\":0,\"plane\":\"arq\",\"dir\":\"rx\","
                   "\"peer\":\"A\",\"text\":\"message %d\"}\n", i, i);
    fclose(f);
    read_file(TEST_PATH, before, sizeof(before));
}

void tearDown(void)
{
    msg_store_shutdown();
    remove(TEST_PATH);
    remove(BAD_PATH);
}

/* What could not be read is still in the file: it must stay there, whatever
 * the session does, for a start at which the read works. */
void test_read_error_does_not_change_the_file(void)
{
    const long line = (long)(strchr(before, '\n') + 1 - before);

    /* In a line, at the end of one, at its start, and in the first. */
    const long at[] = { 5 * line + 30, 5 * line - 1, 5 * line, 10, 0 };
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++)
    {
        fail_read_at = at[i];
        start(500);
        TEST_ASSERT_TRUE(msg_store_count() < LINES);
        msg_store_shutdown();
        read_file(TEST_PATH, after, sizeof(after));
        TEST_ASSERT_EQUAL_STRING(before, after);
    }

    /* Also with more messages stored than the ring holds. */
    fail_read_at = 5 * line + 30;
    start(3);
    for (int i = 0; i < 5; i++)
        msg_store_append(MSG_PLANE_ARQ, MSG_DIR_RX, "A", "new");
    msg_store_shutdown();
    read_file(TEST_PATH, after, sizeof(after));
    TEST_ASSERT_EQUAL_INT(0, strncmp(before, after, strlen(before)));

    fail_read_at = -1;
    start(500);
    TEST_ASSERT_EQUAL_size_t(LINES + 5, msg_store_count());
}

/* Damaged lines are removed only once they are saved. */
void test_file_is_not_rewritten_when_damage_cannot_be_saved(void)
{
    FILE *f = fopen(TEST_PATH, "a");
    TEST_ASSERT_NOT_NULL(f);
    fputs("{\"seq\":21,\"ts\":17\n", f);
    fputs("{\"seq\":22,\"text\":\"last\"}\n", f);
    fclose(f);
    read_file(TEST_PATH, before, sizeof(before));

    fail_bad_file = true;
    start(500);
    TEST_ASSERT_EQUAL_size_t(LINES + 1, msg_store_count());
    msg_store_shutdown();
    read_file(TEST_PATH, after, sizeof(after));
    TEST_ASSERT_EQUAL_STRING(before, after);

    fail_bad_file = false;
    start(500);
    TEST_ASSERT_EQUAL_size_t(LINES + 1, msg_store_count());
    msg_store_shutdown();
    read_file(BAD_PATH, after, sizeof(after));
    TEST_ASSERT_EQUAL_STRING("{\"seq\":21,\"ts\":17\n", after);
    read_file(TEST_PATH, after, sizeof(after));
    TEST_ASSERT_NULL(strstr(after, "\"seq\":21,"));
}

int main(void)
{
    /* Concurrent suites must not share the store or its .tmp rewrite. */
    int fd = mkstemp(TEST_PATH);
    if (fd < 0)
        return 1;
    close(fd);

    UNITY_BEGIN();
    RUN_TEST(test_read_error_does_not_change_the_file);
    RUN_TEST(test_file_is_not_rewritten_when_damage_cannot_be_saved);
    return UNITY_END();
}
