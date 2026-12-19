/*
 * hermes_log file-sink unit tests
 *
 * Regression guard for a silent -L failure: hermes_log_set_file() must return
 * -1 AND name the offending path on stderr when the file cannot be opened.
 * Before this, an operator who ran `mercury -v -L session.log` with a bad or
 * unwritable path got no file and no warning, so there was nothing to send
 * when something went wrong.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>

#include "unity.h"
#include "hermes_log.h"

/* The logger's clock (tests/Makefile builds it with clock_gettime renamed to
 * this): the real time, or g_fake_now while that is set. */
static _Atomic long long g_fake_now = 0;
int test_clock_gettime(clockid_t id, struct timespec *ts)
{
    (void)id;
    long long fake = g_fake_now;
    if (!fake)
        return timespec_get(ts, TIME_UTC) == TIME_UTC ? 0 : -1;
    ts->tv_sec = (time_t)fake;
    ts->tv_nsec = 0;
    return 0;
}

/* The logger's fclose (tests/Makefile builds it with fclose renamed to this).
 * Normally it closes.  While g_hold_closes is set, it keeps the FILE alive
 * instead and points it at the graveyard file: a line the logger writes
 * through a FILE it has already closed then lands there, where a test can see
 * it.  A real fclose frees the FILE, and that write is a use-after-free that
 * ASan cannot see (it happens inside libc).  Each held FILE keeps a
 * descriptor, so at most HELD_MAX are held: release_held_closes() closes them
 * for real, once nothing can write through them any more. */
#undef fclose
int fclose(FILE *fp);

#define HELD_MAX 32

static atomic_bool     g_hold_closes = false;
static pthread_mutex_t g_held_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE           *g_held[HELD_MAX];
static size_t          g_held_count = 0;
static atomic_int      g_hold_failures = 0;   /* closes that could not be held */
static char            g_graveyard[64];

int test_fclose(FILE *fp)
{
    if (!atomic_load(&g_hold_closes))
        return fclose(fp);

    pthread_mutex_lock(&g_held_lock);
    if (g_held_count == HELD_MAX)
    {
        /* No room: close it for real (the stream is untouched), and say so. */
        pthread_mutex_unlock(&g_held_lock);
        atomic_fetch_add(&g_hold_failures, 1);
        return fclose(fp);
    }
    if (!freopen(g_graveyard, "a", fp))
    {
        /* freopen has closed the stream: it must not be used, or closed, again. */
        pthread_mutex_unlock(&g_held_lock);
        atomic_fetch_add(&g_hold_failures, 1);
        return EOF;
    }
    g_held[g_held_count++] = fp;
    pthread_mutex_unlock(&g_held_lock);
    return 0;
}

static void hold_closes(void)
{
    snprintf(g_graveyard, sizeof(g_graveyard), "/tmp/mercury_closed_fp_XXXXXX");
    int fd = mkstemp(g_graveyard);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    atomic_store(&g_hold_failures, 0);
    atomic_store(&g_hold_closes, true);
}

/* Closes the FILEs held so far, for real.  Only once nothing can write
 * through them: queued entries holding them have been written. */
static void close_held(void)
{
    pthread_mutex_lock(&g_held_lock);
    for (size_t i = 0; i < g_held_count; i++)
        fclose(g_held[i]);
    g_held_count = 0;
    pthread_mutex_unlock(&g_held_lock);
}

/* Bytes written through FILEs after the logger closed them. */
static long graveyard_bytes(void)
{
    struct stat st;
    return g_graveyard[0] && stat(g_graveyard, &st) == 0 ? (long)st.st_size : 0;
}

/* Stops holding, closes what is held and returns graveyard_bytes(); 0 when
 * hold_closes() was not called. */
static long release_held_closes(void)
{
    atomic_store(&g_hold_closes, false);
    close_held();
    long written = graveyard_bytes();
    if (g_graveyard[0])
        unlink(g_graveyard);
    g_graveyard[0] = '\0';
    return written;
}

/* Run hermes_log_set_file() with fd 2 redirected to a scratch file and copy
 * what it wrote into `out`.  Restores stderr before returning, so a failed
 * assertion below still reaches the test output.  Returns -2 if the capture
 * plumbing itself failed. */
static int set_file_capturing_stderr(const char *path, char *out, size_t outlen)
{
    char tmpl[] = "/tmp/mercury_stderr_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
    {
        if (outlen) out[0] = '\0';
        return -2;
    }

    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    if (saved < 0 || dup2(fd, STDERR_FILENO) < 0)
    {
        if (saved >= 0) close(saved);
        close(fd);
        unlink(tmpl);
        if (outlen) out[0] = '\0';
        return -2;
    }

    int rc = hermes_log_set_file(path, HERMES_LOG_LEVEL_DEBUG, false);

    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);

    lseek(fd, 0, SEEK_SET);
    ssize_t n = outlen ? read(fd, out, outlen - 1) : 0;
    if (n < 0) n = 0;
    if (outlen) out[(size_t)n] = '\0';
    close(fd);
    unlink(tmpl);
    return rc;
}

static atomic_bool g_stress_stop = false;
static atomic_bool g_stress_pause = false;
static atomic_int  g_stress_busy = 0;    /* writers inside hermes_logf */

void setUp(void) {}

/* A failed assertion leaves its test at once, before its own clean-up: put
 * back what the tests change, so one failure is not reported again by the
 * tests after it. */
void tearDown(void)
{
    atomic_store(&g_stress_stop, true);
    atomic_store(&g_stress_pause, false);
    hermes_log_shutdown();            /* nothing to do when it is stopped */
    release_held_closes();
    g_fake_now = 0;
    hermes_log_set_max_bytes(0);
    hermes_log_set_daily(false, 0);
    hermes_log_set_utc(false);
}

/* A NULL path is rejected quietly; there is nothing useful to name. */
void test_set_file_null_path_is_rejected(void)
{
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(-1, hermes_log_set_file(NULL, HERMES_LOG_LEVEL_DEBUG, false));
    TEST_ASSERT_NULL(hermes_log_file_status());
    hermes_log_shutdown();
}

/* An unopenable path reports the path and the reason on stderr, and leaves the
 * same message in the status the GUI reads (its stderr is invisible). */
void test_set_file_unopenable_path_warns_on_stderr(void)
{
    const char *bad = "/nonexistent-mercury-test-dir/session.log";
    char msg[512];

    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(-1, set_file_capturing_stderr(bad, msg, sizeof(msg)));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(msg, bad), "warning does not name the path");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(msg, "cannot open"),
                                 "warning does not say the file could not be opened");

    const char *status = hermes_log_file_status();
    TEST_ASSERT_NOT_NULL(status);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(status, bad),
                                 "status does not name the path");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(status, "cannot open"),
                                 "status does not say the file could not be opened");
    hermes_log_shutdown();
}

/* The happy path still works end to end: an entry logged after set_file()
 * lands in the file, and the status names the (absolute) file. */
void test_set_file_records_entries(void)
{
    char tmpl[] = "/tmp/mercury_log_XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);

    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));

    /* The status must carry an absolute path: a relative -L that resolved
     * somewhere unexpected is only diagnosable if we say where it went. */
    const char *status = hermes_log_file_status();
    TEST_ASSERT_NOT_NULL(status);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(status, "writing log to"),
                                 "status does not say the log was opened");
    TEST_ASSERT_EQUAL_INT_MESSAGE('/', status[strlen("writing log to ")],
                                 "reported log path is not absolute");

    /* Keep INFO lines off stderr so this test does not clutter the run; they
     * still reach the file, whose sink is at DEBUG. */
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    HLOGI("test", "hello-from-hermes-log");
    hermes_log_shutdown();

    FILE *fp = fopen(tmpl, "r");
    TEST_ASSERT_NOT_NULL(fp);
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    fclose(fp);
    unlink(tmpl);

    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(buf, "hello-from-hermes-log"),
                                 "logged entry missing from the file sink");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(buf, "writing log to"),
                                 "the file does not record its own location");
}

/* Log a line with main:log_utc as given and return the file's contents. */
static void log_one_line(bool utc, char *buf, size_t len)
{
    char tmpl[] = "/tmp/mercury_log_XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    hermes_log_set_utc(utc);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    HLOGI("test", "stamp-check");
    hermes_log_shutdown();
    hermes_log_set_utc(false);
    FILE *fp = fopen(tmpl, "r");
    TEST_ASSERT_NOT_NULL(fp);
    size_t n = fread(buf, 1, len - 1, fp);
    buf[n] = '\0';
    fclose(fp);
    unlink(tmpl);
}

/* Local time by default (no Z); UTC with a Z when main:log_utc is set.  The
 * stamp is followed by a space and the uptime, as utils/onair_logs.py reads it. */
void test_timestamps_local_by_default_utc_with_z(void)
{
    char buf[2048];
    log_one_line(false, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "stamp-check"));
    TEST_ASSERT_NULL_MESSAGE(strstr(buf, "Z [+"), "a local-time stamp carries a Z");

    log_one_line(true, buf, sizeof buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "stamp-check"));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(buf, "Z [+"), "a UTC stamp has no Z before the uptime");
}

/* The daemon sets the same path twice (main() then engine init); that must not
 * duplicate the "writing log to" header. */
void test_set_file_same_path_announced_once(void)
{
    char tmpl[] = "/tmp/mercury_log_XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);

    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));
    hermes_log_shutdown();

    FILE *fp = fopen(tmpl, "r");
    TEST_ASSERT_NOT_NULL(fp);
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    fclose(fp);
    unlink(tmpl);

    int count = 0;
    for (const char *p = buf; (p = strstr(p, "writing log to")) != NULL; p++)
        count++;
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, count, "log location announced more than once");
}

/* A logger already running belongs to whoever started it: a second init says
 * so (1), and leaves it running with its settings -- the embedded engine under
 * a host that runs its own (hermes-radio-daemon). */
void test_init_reports_a_logger_already_running(void)
{
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    hermes_log_set_level(HERMES_LOG_LEVEL_WARN);
    TEST_ASSERT_EQUAL_INT(1, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(1, hermes_log_init(1024));
    hermes_log_shutdown();
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));   /* stopped: starts again */
    hermes_log_shutdown();
}

/* Count the lines of a file holding a marker, and whether it holds another. */
static int count_lines_with(const char *path, const char *marker, const char *also, bool *has_also)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    char line[1024];
    int n = 0;
    *has_also = false;
    while (fgets(line, sizeof line, fp))
    {
        if (strstr(line, marker)) n++;
        if (also && strstr(line, also)) *has_also = true;
    }
    fclose(fp);
    return n;
}

/* Past the cap the file moves to <path>.1 and a new one starts, each saying
 * where the other is; no line is lost, and neither file outgrows the cap by
 * more than a line.  Cap 0: one file, however long. */
void test_file_rotates_past_the_cap(void)
{
    char tmpl[] = "/tmp/mercury_log_XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    char old[sizeof tmpl + 2];
    snprintf(old, sizeof old, "%s.1", tmpl);
    unlink(old);

    const unsigned long long cap = 4096;
    hermes_log_set_max_bytes(cap);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    const int lines = 100;   /* ~10 kB: rotates twice, and .1 is the second */
    for (int i = 0; i < lines; i++)
        HLOGI("test", "rotation-line %03d ................................", i);
    hermes_log_shutdown();
    hermes_log_set_max_bytes(0);

    bool cur_note = false, old_note = false;
    int in_cur = count_lines_with(tmpl, "rotation-line", "earlier lines are in", &cur_note);
    int in_old = count_lines_with(old, "rotation-line", "continued in", &old_note);
    TEST_ASSERT_TRUE_MESSAGE(in_old > 0, "nothing was moved to <path>.1");
    TEST_ASSERT_TRUE_MESSAGE(in_cur > 0, "no new file after the move");
    TEST_ASSERT_TRUE_MESSAGE(cur_note, "the new file does not say where the earlier lines are");
    TEST_ASSERT_TRUE_MESSAGE(old_note, "the moved file does not say where the log went on");

    /* The newest lines, in order and with none missing across the two files:
     * the last line of .1 is followed by the first line of the new file. */
    FILE *fp = fopen(tmpl, "r");
    char line[1024];
    int first = -1, last = -1;
    while (fgets(line, sizeof line, fp))
    {
        const char *m = strstr(line, "rotation-line ");
        if (!m) continue;
        int v = atoi(m + strlen("rotation-line "));
        if (first < 0) first = v;
        TEST_ASSERT_TRUE(last < 0 || v == last + 1);
        last = v;
    }
    fclose(fp);
    TEST_ASSERT_EQUAL_INT(lines - 1, last);
    TEST_ASSERT_EQUAL_INT(lines - in_cur, first);

    struct stat st;
    TEST_ASSERT_EQUAL_INT(0, stat(old, &st));
    TEST_ASSERT_TRUE(st.st_size < (off_t)(cap + 1024));
    unlink(tmpl);
    unlink(old);

    /* No cap: a single file with every line. */
    strcpy(tmpl + strlen(tmpl) - 6, "XXXXXX");
    fd = mkstemp(tmpl);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    snprintf(old, sizeof old, "%s.1", tmpl);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(tmpl, HERMES_LOG_LEVEL_DEBUG, false));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    for (int i = 0; i < lines; i++)
        HLOGI("test", "rotation-line %03d ................................", i);
    hermes_log_shutdown();
    TEST_ASSERT_EQUAL_INT(lines, count_lines_with(tmpl, "rotation-line", NULL, &cur_note));
    TEST_ASSERT_EQUAL_INT(-1, stat(old, &st));
    unlink(tmpl);
}

/* ---- main:log_daily ---- */

#define DEC13_2359Z 1797206399LL   /* 2026-12-13 23:59:59 UTC */

static char g_dir[64], g_log_path[96];

static void daily_begin(int keep_days)
{
    strcpy(g_dir, "/tmp/mercury_daily_XXXXXX");
    TEST_ASSERT_NOT_NULL(mkdtemp(g_dir));
    snprintf(g_log_path, sizeof g_log_path, "%s/engine.log", g_dir);
    hermes_log_set_daily(true, keep_days);
    hermes_log_set_build("Mercury test-build");
}

static void daily_open(void)
{
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(g_log_path, HERMES_LOG_LEVEL_DEBUG, false));
}

static void daily_end(void)
{
    g_fake_now = 0;
    hermes_log_set_daily(false, 0);
    hermes_log_set_build(NULL);
    hermes_log_set_max_bytes(0);
    DIR *d = opendir(g_dir);
    TEST_ASSERT_NOT_NULL(d);
    struct dirent *e;
    char path[400];
    while ((e = readdir(d)) != NULL)
    {
        snprintf(path, sizeof path, "%s/%s", g_dir, e->d_name);
        unlink(path);
    }
    closedir(d);
    rmdir(g_dir);
}

static const char *in_dir(const char *name)
{
    static char path[160];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    return path;
}

static void make_file(const char *name)
{
    FILE *fp = fopen(in_dir(name), "w");
    TEST_ASSERT_NOT_NULL(fp);
    fputs("left here\n", fp);
    fclose(fp);
}

static bool there(const char *name)
{
    struct stat st;
    return stat(in_dir(name), &st) == 0;
}

/* A line at 23:59:59Z and one at 00:00:00Z are in two files, each with its own
 * day only; the new one names the build.  Stamps are UTC without log_utc. */
void test_daily_file_ends_at_0000z(void)
{
    bool other;
    daily_begin(0);
    g_fake_now = DEC13_2359Z;
    daily_open();
    HLOGI("test", "last-of-13");
    g_fake_now = DEC13_2359Z + 1;
    HLOGI("test", "first-of-14");
    g_fake_now = DEC13_2359Z;          /* the clock stepped back: no new file */
    HLOGI("test", "stepped-back");
    g_fake_now = DEC13_2359Z + 2;
    HLOGI("test", "second-of-14");
    hermes_log_shutdown();

    TEST_ASSERT_EQUAL_INT(1, count_lines_with(in_dir("engine-2026-12-13.log"),
                                              "2026-12-13 23:59:59.000Z [+0.000s] [INF] [test] last-of-13",
                                              "2026-12-14", &other));
    TEST_ASSERT_FALSE_MESSAGE(other, "the finished day's file has a line of the next day");
    TEST_ASSERT_EQUAL_INT(2, count_lines_with(g_log_path, "-of-14", "Mercury test-build", &other));
    TEST_ASSERT_TRUE_MESSAGE(other, "the new file does not name the build");
    TEST_ASSERT_EQUAL_INT(1, count_lines_with(g_log_path, "stepped-back", "engine-2026-12-13.log", &other));
    TEST_ASSERT_TRUE_MESSAGE(other, "the new file does not say where the earlier lines are");
    TEST_ASSERT_FALSE(there("engine-2026-12-13.2.log"));
    TEST_ASSERT_FALSE(there("engine-2026-12-14.log"));
    daily_end();
}

/* A file last written on an earlier day moves at startup, under that day; one
 * of today goes on. */
void test_daily_file_left_from_an_earlier_day_moves_at_startup(void)
{
    bool other;
    daily_begin(0);
    make_file("engine.log");
    struct utimbuf t = { .actime = DEC13_2359Z - 3 * 86400, .modtime = DEC13_2359Z - 3 * 86400 };
    TEST_ASSERT_EQUAL_INT(0, utime(g_log_path, &t));
    g_fake_now = DEC13_2359Z;
    daily_open();
    hermes_log_shutdown();
    TEST_ASSERT_EQUAL_INT(1, count_lines_with(in_dir("engine-2026-12-10.log"), "left here", NULL, &other));
    TEST_ASSERT_EQUAL_INT(0, count_lines_with(g_log_path, "left here", NULL, &other));

    t.actime = t.modtime = DEC13_2359Z;
    TEST_ASSERT_EQUAL_INT(0, utime(g_log_path, &t));
    daily_open();
    HLOGI("test", "after-restart");
    hermes_log_shutdown();
    TEST_ASSERT_EQUAL_INT(1, count_lines_with(g_log_path, "after-restart", "writing log to", &other));
    TEST_ASSERT_FALSE(there("engine-2026-12-13.log"));
    daily_end();
}

/* Past the cap the day goes on in numbered files: no line is replaced. */
void test_daily_file_past_the_cap_keeps_the_whole_day(void)
{
    bool other;
    daily_begin(0);
    hermes_log_set_max_bytes(4096);
    g_fake_now = DEC13_2359Z;
    daily_open();
    const int lines = 120;
    for (int i = 0; i < lines; i++)
        HLOGI("test", "day-line %03d ....................................", i);
    g_fake_now = DEC13_2359Z + 1;
    HLOGI("test", "next day");
    hermes_log_shutdown();

    TEST_ASSERT_TRUE(there("engine-2026-12-13.2.log"));
    TEST_ASSERT_FALSE(there("engine.log.1"));
    int n = count_lines_with(in_dir("engine-2026-12-13.log"), "day-line", "day-line 000", &other);
    TEST_ASSERT_TRUE_MESSAGE(other, "the unnumbered file is not the day's first");
    for (int part = 2; part < 20; part++)
    {
        char name[64];
        snprintf(name, sizeof name, "engine-2026-12-13.%d.log", part);
        if (there(name))
            n += count_lines_with(in_dir(name), "day-line", NULL, &other);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(lines, n, "lines of the day are missing");
    daily_end();
}

/* main:log_keep_days keeps the newest days that have files, every part of
 * them, and deletes nothing that is not a daily file of this log. */
void test_daily_files_keep_the_newest_days(void)
{
    static const char *const gone[] = { "engine-2026-12-10.log", "engine-2026-12-10.2.log",
                                        "engine-2025-01-01.log" };
    static const char *const kept[] = { "engine-2026-12-11.log", "engine-2026-12-11.2.log",
                                        "engine-2025-01-01-notes.log", "engine-2025-01-01.log.bak",
                                        "engine-2025-01-01.x.log", "engine-2025-01-01..log",
                                        "engine-2025-1-01.log", "other-2025-01-01.log",
                                        "engine-2025-01-01", "engine.log.1", "ui.log" };
    daily_begin(2);
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) make_file(gone[i]);
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) make_file(kept[i]);
    g_fake_now = DEC13_2359Z;
    daily_open();
    g_fake_now = DEC13_2359Z + 1;
    HLOGI("test", "next day");
    hermes_log_shutdown();

    TEST_ASSERT_TRUE(there("engine-2026-12-13.log"));
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++)
        TEST_ASSERT_FALSE_MESSAGE(there(gone[i]), gone[i]);
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++)
        TEST_ASSERT_TRUE_MESSAGE(there(kept[i]), kept[i]);
    daily_end();
}

/* Off (the default): the log goes through 0000Z in one file. */
void test_no_daily_file_unless_asked(void)
{
    bool other;
    daily_begin(1);
    hermes_log_set_daily(false, 1);
    g_fake_now = DEC13_2359Z;
    daily_open();
    HLOGI("test", "line one");
    g_fake_now = DEC13_2359Z + 1;
    HLOGI("test", "line two");
    hermes_log_shutdown();
    TEST_ASSERT_EQUAL_INT(2, count_lines_with(g_log_path, "[test] line", "Mercury test-build", &other));
    TEST_ASSERT_FALSE(other);
    TEST_ASSERT_FALSE(there("engine-2026-12-13.log"));
    daily_end();
}

static int count_open_fds(void)
{
    int count = 0;
    for (int fd = 0; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) != -1)
            count++;
    return count;
}

void test_repeated_set_file_and_close_releases_all_fds(void)
{
    char paths[4][64];
    for (int i = 0; i < 4; i++)
    {
        snprintf(paths[i], sizeof(paths[i]), "/tmp/mercury_log_leak_%d_XXXXXX", i);
        int fd = mkstemp(paths[i]);
        TEST_ASSERT_TRUE(fd >= 0);
        close(fd);
    }

    int fds_before = count_open_fds();

    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    for (int i = 0; i < 4; i++)
    {
        TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(paths[i], HERMES_LOG_LEVEL_DEBUG, false));
        HLOGI("test", "sink-%d-entry", i);
    }
    hermes_log_close_file();
    hermes_log_shutdown();

    int fds_after = count_open_fds();
    TEST_ASSERT_EQUAL_INT_MESSAGE(fds_before, fds_after,
                                  "retired log FILE handles leaked file descriptors");

    for (int i = 0; i < 4; i++)
    {
        bool unused;
        char marker[32];
        snprintf(marker, sizeof(marker), "sink-%d-entry", i);
        TEST_ASSERT_EQUAL_INT(1, count_lines_with(paths[i], marker, NULL, &unused));
        unlink(paths[i]);
    }
}

void test_rotation_closes_retired_sinks_without_leaking(void)
{
    char p1[] = "/tmp/mercury_rot_ret1_XXXXXX";
    char p2[] = "/tmp/mercury_rot_ret2_XXXXXX";
    int fd1 = mkstemp(p1);
    int fd2 = mkstemp(p2);
    TEST_ASSERT_TRUE(fd1 >= 0 && fd2 >= 0);
    close(fd1);
    close(fd2);
    char old2[sizeof p2 + 2];
    snprintf(old2, sizeof old2, "%s.1", p2);
    unlink(old2);

    int fds_before = count_open_fds();

    hermes_log_set_max_bytes(2048);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(p1, HERMES_LOG_LEVEL_DEBUG, false));
    HLOGI("test", "first-sink-line");
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(p2, HERMES_LOG_LEVEL_DEBUG, false));
    for (int i = 0; i < 60; i++)
        HLOGI("test", "rot-retired-line %03d ................................", i);
    hermes_log_shutdown();
    hermes_log_set_max_bytes(0);

    int fds_after = count_open_fds();
    TEST_ASSERT_EQUAL_INT_MESSAGE(fds_before, fds_after,
                                  "rotation with retired sinks leaked file descriptors");

    bool unused;
    TEST_ASSERT_EQUAL_INT(1, count_lines_with(p1, "first-sink-line", NULL, &unused));
    TEST_ASSERT_TRUE(count_lines_with(old2, "rot-retired-line", NULL, &unused) > 0);
    TEST_ASSERT_TRUE(count_lines_with(p2, "rot-retired-line", NULL, &unused) > 0);
    unlink(p1);
    unlink(p2);
    unlink(old2);
}

/* Room for 8 entries, so more than the 5 threads that fill it (4 writers and
 * hermes_log_set_file's own line): a smaller queue can stop the logger
 * outright (all threads waiting on its one condition variable), a separate
 * problem from the one this test is about.  The switches run in rounds, and
 * the FILEs closed in a round are closed for real before the next, so at most
 * STRESS_ROUND are held open at once (the test runs under ulimit -n 128).
 * Against the logger without the fix (sink snapshot taken before the wait),
 * this fails on every run. */
#define STRESS_QUEUE     8
#define STRESS_PRODUCERS 4
#define STRESS_SWITCHES  200
#define STRESS_ROUND     16
#define STRESS_PAUSE_US  200

static void *stress_producer(void *arg)
{
    int id = *(int *)arg;
    unsigned int seq = 0;
    while (!atomic_load(&g_stress_stop))
    {
        atomic_fetch_add(&g_stress_busy, 1);
        if (atomic_load(&g_stress_pause))
        {
            atomic_fetch_sub(&g_stress_busy, 1);
            usleep(100);
            continue;
        }
        HLOGI("stress", "p%d-%u", id, seq++);
        atomic_fetch_sub(&g_stress_busy, 1);
    }
    return NULL;
}

/* Pause the writers and wait until everything queued so far is written: a
 * marker logged after the last of their entries reaches `path` (the sink),
 * and the queue is in order.  True when it did within 10 s. */
static bool stress_quiesce(const char *path, int round)
{
    atomic_store(&g_stress_pause, true);
    while (atomic_load(&g_stress_busy) != 0)
        usleep(50);

    char marker[32];
    snprintf(marker, sizeof(marker), "stress-drained-%d", round);
    HLOGI("stress", "%s", marker);
    for (int i = 0; i < 10000; i++)
    {
        bool unused;
        if (count_lines_with(path, marker, NULL, &unused) > 0)
            return true;
        usleep(1000);
    }
    return false;
}

/* A producer that waits for room in a full queue must not push an entry
 * holding a sink that was replaced (and closed, once the queue drained) while
 * it waited.  The writers keep the queue full, so they are nearly always
 * waiting, and each switch of sink has a good chance to catch one. */
void test_concurrent_set_file_with_full_queue_does_not_use_closed_fp(void)
{
    char paths[2][64];
    for (int i = 0; i < 2; i++)
    {
        snprintf(paths[i], sizeof(paths[i]), "/tmp/mercury_stress_%d_XXXXXX", i);
        int fd = mkstemp(paths[i]);
        TEST_ASSERT_TRUE(fd >= 0);
        close(fd);
    }

    int fds_before = count_open_fds();

    hold_closes();
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(STRESS_QUEUE));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(paths[0], HERMES_LOG_LEVEL_DEBUG, false));

    atomic_store(&g_stress_stop, false);
    atomic_store(&g_stress_pause, false);
    pthread_t threads[STRESS_PRODUCERS];
    int ids[STRESS_PRODUCERS];
    for (int i = 0; i < STRESS_PRODUCERS; i++)
    {
        ids[i] = i;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&threads[i], NULL, stress_producer, &ids[i]));
    }

    int sink = 0;
    for (int i = 0; i < STRESS_SWITCHES; i++)
    {
        sink = (i + 1) & 1;
        TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(paths[sink], HERMES_LOG_LEVEL_DEBUG, false));
        usleep(STRESS_PAUSE_US);
        if ((i + 1) % STRESS_ROUND == 0 || i + 1 == STRESS_SWITCHES)
        {
            TEST_ASSERT_TRUE_MESSAGE(stress_quiesce(paths[sink], i),
                                     "the logger did not drain its queue");
            close_held();
            atomic_store(&g_stress_pause, false);
        }
    }

    atomic_store(&g_stress_stop, true);
    for (int i = 0; i < STRESS_PRODUCERS; i++)
        pthread_join(threads[i], NULL);

    hermes_log_shutdown();
    long written = release_held_closes();

    int fds_after = count_open_fds();
    unlink(paths[0]);
    unlink(paths[1]);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, atomic_load(&g_hold_failures),
                                  "a closed FILE could not be held: the check is incomplete");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, written,
                                  "the logger wrote through a FILE it had already closed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(fds_before, fds_after,
                                  "concurrent set_file leaked file descriptors");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_set_file_null_path_is_rejected);
    RUN_TEST(test_init_reports_a_logger_already_running);
    RUN_TEST(test_set_file_unopenable_path_warns_on_stderr);
    RUN_TEST(test_set_file_records_entries);
    RUN_TEST(test_set_file_same_path_announced_once);
    RUN_TEST(test_timestamps_local_by_default_utc_with_z);
    RUN_TEST(test_file_rotates_past_the_cap);
    RUN_TEST(test_daily_file_ends_at_0000z);
    RUN_TEST(test_daily_file_left_from_an_earlier_day_moves_at_startup);
    RUN_TEST(test_daily_file_past_the_cap_keeps_the_whole_day);
    RUN_TEST(test_daily_files_keep_the_newest_days);
    RUN_TEST(test_no_daily_file_unless_asked);
    RUN_TEST(test_repeated_set_file_and_close_releases_all_fds);
    RUN_TEST(test_rotation_closes_retired_sinks_without_leaking);
    RUN_TEST(test_concurrent_set_file_with_full_queue_does_not_use_closed_fp);
    return UNITY_END();
}
