/* Mercury Modem — async logging implementation
 *
 * Copyright (C) 2025-2026 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "hermes_log.h"

#ifdef _WIN32
/* Windows gmtime_s/localtime_s have reversed argument order from POSIX */
#define gmtime_r(timep, result) gmtime_s((result), (timep))
#define localtime_r(timep, result) localtime_s((result), (timep))
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define HERMES_LOG_DEFAULT_CAPACITY  1024
#define HERMES_LOG_COMPONENT_MAX     32
#define HERMES_LOG_MESSAGE_MAX       480
#define HERMES_LOG_COMP_TABLE_MAX    16
#define HERMES_LOG_STATUS_MAX        512
#define HERMES_LOG_PATH_MAX          1024
#define HERMES_LOG_DAY_PATH_MAX      (HERMES_LOG_PATH_MAX + 32)  /* plus "-YYYY-MM-DD.NN" */
#define HERMES_LOG_DAY_PARTS_MAX     99   /* files one day may be split into by the cap */
#define SECONDS_PER_DAY              86400

/* Per-entry routing flags are stored with the entry so the worker thread
 * needs no further access to shared state when printing. */
typedef struct
{
    struct timespec    ts;           /* wall clock at enqueue */
    uint32_t           uptime_ms;    /* monotonic ms since hermes_log_init() */
    hermes_log_level_t level;
    bool               to_stderr;
    bool               to_file;
    bool               file_jsonl;
    FILE              *file_fp;      /* snapshot of file pointer at enqueue */
    char component[HERMES_LOG_COMPONENT_MAX];
    char message[HERMES_LOG_MESSAGE_MAX];
} hermes_log_entry_t;

typedef struct
{
    char               name[HERMES_LOG_COMPONENT_MAX];
    hermes_log_level_t level;
} hermes_log_comp_t;

typedef struct
{
    pthread_t       worker;
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    hermes_log_entry_t *entries;
    size_t  capacity;
    size_t  head;
    size_t  tail;
    size_t  count;
    bool    running;
    bool    initialized;

    atomic_ulong dropped;
    atomic_int   min_level;
    atomic_int   effective_min; /* fast-path: min of all active thresholds */

    uint64_t startup_mono_ms;   /* CLOCK_MONOTONIC ms at hermes_log_init()  */

    FILE              *file_fp;           /* NULL if no file sink open       */
    FILE             **retired_fps;       /* old fps deferred until drained  */
    size_t             retired_fp_count;
    size_t             retired_fp_cap;
    hermes_log_level_t file_min_level;
    bool               file_jsonl;
    char               file_status[HERMES_LOG_STATUS_MAX]; /* last set_file outcome */
    char               file_path[HERMES_LOG_PATH_MAX];     /* the sink's path, for rotation */
    bool               rotate_failed;     /* a rename failed: stop trying, once said */
    int64_t            file_day;          /* UTC day of the file's lines, -1 while empty */
    char               build[128];        /* first line of each daily file */

    hermes_log_comp_t  comp_table[HERMES_LOG_COMP_TABLE_MAX];
    int                comp_table_size;
} hermes_log_state_t;

static hermes_log_state_t g_log = {
    .lock          = PTHREAD_MUTEX_INITIALIZER,
    .cond          = PTHREAD_COND_INITIALIZER,
    .min_level     = HERMES_LOG_LEVEL_INFO,
    .effective_min = HERMES_LOG_LEVEL_INFO,
};

/* Text timestamps in UTC (with a Z) or local time (the default): main:log_utc. */
static atomic_bool g_log_utc = false;

void hermes_log_set_utc(bool utc) { atomic_store(&g_log_utc, utc); }

/* The file sink's size cap (main:log_max_mb), 0 for none. */
static atomic_ullong g_log_max_bytes = 0;

void hermes_log_set_max_bytes(unsigned long long bytes) { atomic_store(&g_log_max_bytes, bytes); }

/* One file per UTC day (main:log_daily), and how many finished days to keep
 * (main:log_keep_days), 0 for all. */
static atomic_bool g_log_daily = false;
static atomic_int  g_log_keep_days = 0;

void hermes_log_set_daily(bool daily, int keep_days)
{
    atomic_store(&g_log_keep_days, keep_days > 0 ? keep_days : 0);
    atomic_store(&g_log_daily, daily);
}

void hermes_log_set_build(const char *build)
{
    pthread_mutex_lock(&g_log.lock);
    snprintf(g_log.build, sizeof(g_log.build), "%s", build ? build : "");
    pthread_mutex_unlock(&g_log.lock);
}

/* A sink lost when its reopen failed after a rotation: entries queued before
 * it was lost still hold it, and are skipped.  Set by the worker; cleared by
 * set_file should a new fopen return the same address. */
static FILE *_Atomic g_dead_fp = NULL;
/* A file that runs from 0000Z to 2359Z is stamped in UTC. */
bool hermes_log_utc(void) { return atomic_load(&g_log_utc) || atomic_load(&g_log_daily); }

/* "YYYY-MM-DD hh:mm:ss.mmm", and a Z when UTC. */
static void format_stamp(char *buf, size_t len, const struct timespec *ts)
{
    struct tm tmv;
    time_t sec = ts->tv_sec;
    bool utc = hermes_log_utc();
    if (utc)
        gmtime_r(&sec, &tmv);
    else
        localtime_r(&sec, &tmv);
    snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d.%03ld%s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts->tv_nsec / 1000000L, utc ? "Z" : "");
}

/* ---- internal helpers ---- */

static uint64_t mono_ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static const char *level_name(hermes_log_level_t level)
{
    switch (level)
    {
    case HERMES_LOG_LEVEL_TRACE:  return "TRC";
    case HERMES_LOG_LEVEL_DEBUG:  return "DBG";
    case HERMES_LOG_LEVEL_TIMING: return "TMG";
    case HERMES_LOG_LEVEL_INFO:   return "INF";
    case HERMES_LOG_LEVEL_WARN:   return "WRN";
    case HERMES_LOG_LEVEL_ERROR:
    default:                      return "ERR";
    }
}

/* Must be called under g_log.lock. */
static void update_effective_min_locked(void)
{
    int m = atomic_load_explicit(&g_log.min_level, memory_order_relaxed);
    if (g_log.file_fp && (int)g_log.file_min_level < m)
        m = (int)g_log.file_min_level;
    for (int i = 0; i < g_log.comp_table_size; i++)
    {
        if ((int)g_log.comp_table[i].level < m)
            m = (int)g_log.comp_table[i].level;
    }
    atomic_store_explicit(&g_log.effective_min, m, memory_order_relaxed);
}

/* Must be called under g_log.lock. Returns effective stderr threshold. */
static int component_min_locked(const char *component)
{
    int global = atomic_load_explicit(&g_log.min_level, memory_order_relaxed);
    if (!component)
        return global;
    for (int i = 0; i < g_log.comp_table_size; i++)
    {
        if (strcmp(g_log.comp_table[i].name, component) == 0)
            return (int)g_log.comp_table[i].level;
    }
    return global;
}

/* ---- worker thread ---- */

static void format_entry_file(FILE *fp, const hermes_log_entry_t *entry)
{

    if (entry->file_jsonl)
    {
        uint64_t wall_ms = (uint64_t)entry->ts.tv_sec * 1000ULL +
                           (uint64_t)(entry->ts.tv_nsec / 1000000L);
        /* Minimal JSON string escaping: backslash and double-quote. */
        char esc[HERMES_LOG_MESSAGE_MAX * 2];
        const char *src = entry->message;
        char       *dst = esc;
        const char *end = esc + sizeof(esc) - 2;
        while (*src && dst < end)
        {
            if (*src == '"' || *src == '\\')
                *dst++ = '\\';
            *dst++ = *src++;
        }
        *dst = '\0';
        fprintf(fp,
                "{\"t\":%llu,\"up\":%u,\"lv\":\"%s\",\"c\":\"%s\",\"m\":\"%s\"}\n",
                (unsigned long long)wall_ms,
                entry->uptime_ms,
                level_name(entry->level),
                entry->component,
                esc);
    }
    else
    {
        char tsbuf[96];   /* room for the widest the format can produce */
        char upbuf[20];
        format_stamp(tsbuf, sizeof(tsbuf), &entry->ts);
        snprintf(upbuf, sizeof(upbuf), "[+%u.%03us]",
                 entry->uptime_ms / 1000, entry->uptime_ms % 1000);
        fprintf(fp, "%s %s [%s] [%s] %s\n",
                tsbuf, upbuf,
                level_name(entry->level), entry->component, entry->message);
    }
    fflush(fp);
}

/* A note from the worker itself, into the file only: the worker cannot queue
 * one (a full queue would wait on the worker). */
static void note_file(FILE *fp, const hermes_log_entry_t *like, hermes_log_level_t level, const char *msg)
{
    hermes_log_entry_t note = *like;
    note.level = level;
    snprintf(note.component, sizeof(note.component), "log");
    snprintf(note.message, sizeof(note.message), "%.*s", (int)sizeof(note.message) - 1, msg);
    format_entry_file(fp, &note);
}

/* ---- daily files (main:log_daily) ---- */

/* Where the file name starts in a path. */
static const char *path_name(const char *path)
{
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/'
#ifdef _WIN32
            || *p == '\\' || *p == ':'
#endif
        )
            name = p + 1;
    return name;
}

/* The extension of a file name, dot included; "" when it has none. */
static const char *name_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && dot != name ? dot : name + strlen(name);
}

/* Where a finished day's file goes: dir/mercury.log gives
 * dir/mercury-2026-12-13.log, then mercury-2026-12-13.2.log and on when
 * main:log_max_mb split the day.  Past the last number, that one is replaced. */
static void day_path(char *out, size_t len, const char *path, int64_t day)
{
    const char *ext = name_ext(path_name(path));
    time_t sec = (time_t)(day * SECONDS_PER_DAY);
    struct tm tmv;
    gmtime_r(&sec, &tmv);

    char date[48];
    snprintf(date, sizeof(date), "%04d-%02d-%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    struct stat st;
    snprintf(out, len, "%.*s-%s%s", (int)(ext - path), path, date, ext);
    for (int part = 2; part <= HERMES_LOG_DAY_PARTS_MAX && stat(out, &st) == 0; part++)
        snprintf(out, len, "%.*s-%s.%d%s", (int)(ext - path), path, date, part, ext);
}

/* The date, as YYYYMMDD, of a name day_path() gives for the log `name`; 0 for
 * any other.  Strict: what matches may be deleted. */
static int day_file_date(const char *name, const char *file)
{
    const char *ext  = name_ext(name);
    size_t      stem = (size_t)(ext - name);
    if (strncmp(file, name, stem) != 0 || file[stem] != '-')
        return 0;
    const char *p = file + stem + 1;
    int date = 0;
    for (int i = 0; i < 10; i++, p++)
    {
        if (i == 4 || i == 7)
        {
            if (*p != '-')
                return 0;
        }
        else if (isdigit((unsigned char)*p))
            date = date * 10 + (*p - '0');
        else
            return 0;
    }
    if (strcmp(p, ext) == 0)
        return date;
    if (*p++ != '.' || !isdigit((unsigned char)*p))
        return 0;
    while (isdigit((unsigned char)*p))
        p++;
    return strcmp(p, ext) == 0 ? date : 0;
}

static int newest_first(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x < y) - (x > y);
}

/* Delete all but the newest `keep` days' files.  Days that have files are
 * counted, not days back from today: a clock that jumps ahead, or a station
 * off for months, loses nothing. */
static void prune_days(const char *path, int keep)
{
    const char *name = path_name(path);
    char dir[HERMES_LOG_PATH_MAX];
    snprintf(dir, sizeof(dir), "%.*s", (int)(name - path), path);

    DIR *d = opendir(dir[0] ? dir : ".");
    if (!d)
        return;

    int    *dates = NULL;
    size_t  n = 0, room = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        int date = day_file_date(name, e->d_name);
        if (!date)
            continue;
        if (n == room)
        {
            room = room ? room * 2 : 64;
            int *more = realloc(dates, room * sizeof(*dates));
            if (!more)
                goto out;
            dates = more;
        }
        dates[n++] = date;
    }
    if (n == 0)
        goto out;

    qsort(dates, n, sizeof(*dates), newest_first);
    int oldest_kept = dates[0];
    int days = 1;
    for (size_t i = 1; i < n && days < keep; i++)
        if (dates[i] != oldest_kept)
        {
            oldest_kept = dates[i];
            days++;
        }

    rewinddir(d);
    while ((e = readdir(d)) != NULL)
    {
        int date = day_file_date(name, e->d_name);
        if (!date || date >= oldest_kept)
            continue;
        char old[HERMES_LOG_PATH_MAX + sizeof(e->d_name)];
        snprintf(old, sizeof(old), "%s%s", dir, e->d_name);
        remove(old);
    }
out:
    free(dates);
    closedir(d);
}

/* Must be called under g_log.lock. */
static void retire_file_fp_locked(FILE *fp)
{
    if (!fp)
        return;
    if (!g_log.initialized)
    {
        fclose(fp);
        return;
    }
    if (g_log.retired_fp_count == g_log.retired_fp_cap)
    {
        size_t next_cap = g_log.retired_fp_cap ? g_log.retired_fp_cap * 2 : 8;
        FILE **grown = (FILE **)realloc(g_log.retired_fps, next_cap * sizeof(*grown));
        if (!grown)
            return; /* cannot fclose here: queued entries may still reference fp */
        g_log.retired_fps = grown;
        g_log.retired_fp_cap = next_cap;
    }
    g_log.retired_fps[g_log.retired_fp_count++] = fp;
    pthread_cond_signal(&g_log.cond);
}

/* Must be called under g_log.lock from the worker thread (or after join). */
static void close_retired_fps_locked(FILE *keep)
{
    size_t kept = 0;
    for (size_t i = 0; i < g_log.retired_fp_count; i++)
    {
        FILE *old = g_log.retired_fps[i];
        if (old && old != keep)
            fclose(old);
        else if (old)
            g_log.retired_fps[kept++] = old;
    }
    g_log.retired_fp_count = kept;
}

/* Move the file to `old` and start a new one at its path.  Call with
 * g_log.lock held and fp the current sink.  False when the new one could not
 * be opened: the sink is lost, and file logging off.  *err is 0, or why the
 * file could not be moved (it then goes on as it was).
 *
 * The FILE stays the same (freopen): queued entries hold it, so none is lost
 * or written through a closed one.  Worker thread only. */
static bool move_file_locked(FILE *fp, const char *old, int *err)
{
    /* Any sinks replaced earlier have been drained (the queue is in order, and
     * this entry is for the current sink). Close them before renaming. */
    close_retired_fps_locked(fp);

    remove(old);
#ifdef _WIN32
    /* Windows renames no file that is open: let go of it first. */
    if (!freopen("NUL", "a", fp))
        goto lost;
#endif
    *err = rename(g_log.file_path, old) == 0 ? 0 : errno;
    if (freopen(g_log.file_path, "a", fp))
        return true;

#ifdef _WIN32
lost:
#endif
    atomic_store(&g_dead_fp, fp);
    g_log.file_fp = NULL;
    snprintf(g_log.file_status, sizeof(g_log.file_status),
             "cannot reopen log file '%.400s' after rotating it: %s; file logging disabled",
             g_log.file_path, strerror(errno));
    fprintf(stderr, "hermes_log: %s\n", g_log.file_status);
    update_effective_min_locked();
    return false;
}

/* With main:log_daily, the first entry of a new UTC day moves the file to the
 * name of the day it holds and starts a new one, before it is written.  That
 * day is the file's last write when it was there at startup, so a station that
 * was off at 0000Z has its file moved too.
 *
 * Only forward: entries are stamped before they are queued, so one of the old
 * day may come after one of the new, and a clock set back starts no file. */
static void maybe_start_day(FILE *fp, const hermes_log_entry_t *entry)
{
    if (!atomic_load(&g_log_daily))
        return;
    int64_t day = (int64_t)entry->ts.tv_sec / SECONDS_PER_DAY;

    pthread_mutex_lock(&g_log.lock);
    int64_t file_day = g_log.file_day;
    if (fp != g_log.file_fp || !g_log.file_path[0] || day <= file_day)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }
    g_log.file_day = day;
    if (file_day < 0)            /* a new file: its first line */
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    char path[HERMES_LOG_PATH_MAX];
    char build[sizeof(g_log.build)];
    char old[HERMES_LOG_DAY_PATH_MAX];
    int  err = 0;
    snprintf(path, sizeof(path), "%s", g_log.file_path);
    snprintf(build, sizeof(build), "%s", g_log.build);
    day_path(old, sizeof(old), path, file_day);
    bool open = move_file_locked(fp, old, &err);
    if (open && err == 0)
        g_log.rotate_failed = false;
    pthread_mutex_unlock(&g_log.lock);
    if (!open)
        return;

    char msg[HERMES_LOG_DAY_PATH_MAX + 128];
    if (err)                     /* tried again at the next day's first line */
    {
        snprintf(msg, sizeof(msg), "cannot move the log to %s: %s; this day goes on in the same file",
                 old, strerror(err));
        note_file(fp, entry, HERMES_LOG_LEVEL_WARN, msg);
        return;
    }
    /* A day's file is sent on its own: it says which build wrote it. */
    if (build[0])
        note_file(fp, entry, HERMES_LOG_LEVEL_INFO, build);
    snprintf(msg, sizeof(msg), "new UTC day (main:log_daily): earlier lines are in %s", old);
    note_file(fp, entry, HERMES_LOG_LEVEL_INFO, msg);

    int keep = atomic_load(&g_log_keep_days);
    if (keep > 0)
        prune_days(path, keep);
}

/* Past main:log_max_mb, the file moves to <path>.1 (replacing the one before)
 * and a new one starts at <path>: at most twice the cap on disk.  An operator
 * running a scanning host (BPQ32: a LISTEN OFF/ON every ~11 s, 8 lines at
 * DEBUG) had a log of 170 556 lines, deleted by hand.
 *
 * With main:log_daily it moves to the day's name instead, and none of the day
 * is replaced (day_path).  Worker thread only. */
static void maybe_rotate(FILE *fp, const hermes_log_entry_t *entry)
{
    unsigned long long max = atomic_load(&g_log_max_bytes);
    if (max == 0)
        return;
    long pos = ftell(fp);
    if (pos < 0 || (unsigned long long)pos < max)
        return;

    pthread_mutex_lock(&g_log.lock);
    if (fp != g_log.file_fp || !g_log.file_path[0] || g_log.rotate_failed)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }
    char old[HERMES_LOG_DAY_PATH_MAX];
    if (atomic_load(&g_log_daily) && g_log.file_day >= 0)
        day_path(old, sizeof(old), g_log.file_path, g_log.file_day);
    else
        snprintf(old, sizeof(old), "%s.1", g_log.file_path);
    char msg[HERMES_LOG_DAY_PATH_MAX + 128];
    snprintf(msg, sizeof(msg), "log past %llu MB (main:log_max_mb): continued in %s",
             max / (1024ULL * 1024ULL), g_log.file_path);
    note_file(fp, entry, HERMES_LOG_LEVEL_INFO, msg);

    int err = 0;
    if (!move_file_locked(fp, old, &err))
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }
    if (err == 0)
        snprintf(msg, sizeof(msg), "log past %llu MB (main:log_max_mb): earlier lines are in %s",
                 max / (1024ULL * 1024ULL), old);
    else
    {
        g_log.rotate_failed = true;
        snprintf(msg, sizeof(msg), "cannot move the log to %s: %s; it keeps growing",
                 old, strerror(err));
    }
    pthread_mutex_unlock(&g_log.lock);
    note_file(fp, entry, err == 0 ? HERMES_LOG_LEVEL_INFO : HERMES_LOG_LEVEL_WARN, msg);
}

static void write_entry_file(const hermes_log_entry_t *entry)
{
    FILE *fp = entry->file_fp;
    if (!fp || fp == atomic_load(&g_dead_fp))
        return;
    maybe_start_day(fp, entry);
    if (fp == atomic_load(&g_dead_fp))
        return;
    format_entry_file(fp, entry);
    maybe_rotate(fp, entry);
}

static void print_entry(const hermes_log_entry_t *entry)
{
    if (!entry)
        return;

    if (entry->to_stderr)
    {
        char tsbuf[96];   /* room for the widest the format can produce */
        char upbuf[20];
        format_stamp(tsbuf, sizeof(tsbuf), &entry->ts);
        snprintf(upbuf, sizeof(upbuf), "[+%u.%03us]",
                 entry->uptime_ms / 1000, entry->uptime_ms % 1000);

        fprintf(stderr, "%s %s [%s] [%s] %s\n",
                tsbuf, upbuf,
                level_name(entry->level), entry->component, entry->message);

        unsigned long dropped =
            atomic_exchange_explicit(&g_log.dropped, 0, memory_order_relaxed);
        if (dropped > 0)
            fprintf(stderr, "%s %s [WRN] [log] dropped %lu messages\n",
                    tsbuf, upbuf, dropped);
    }

    if (entry->to_file)
        write_entry_file(entry);
}

static void *log_worker(void *arg)
{
    (void)arg;

    for (;;)
    {
        hermes_log_entry_t entry;
        bool have_entry = false;

        pthread_mutex_lock(&g_log.lock);
        while (g_log.running && g_log.count == 0 && g_log.retired_fp_count == 0)
            pthread_cond_wait(&g_log.cond, &g_log.lock);

        /* Retired sinks stay open until the queue drains (or rotation/shutdown). */
        if (g_log.count == 0 && g_log.retired_fp_count > 0)
            close_retired_fps_locked(NULL);

        if (g_log.count > 0)
        {
            entry = g_log.entries[g_log.head];
            g_log.head = (g_log.head + 1) % g_log.capacity;
            g_log.count--;
            pthread_cond_signal(&g_log.cond);
            have_entry = true;
        }
        else if (!g_log.running)
        {
            pthread_mutex_unlock(&g_log.lock);
            break;
        }
        pthread_mutex_unlock(&g_log.lock);

        if (have_entry)
            print_entry(&entry);
    }

    return NULL;
}

/* ---- public API ---- */

int hermes_log_init(size_t capacity)
{
    int rc;

    pthread_mutex_lock(&g_log.lock);
    if (g_log.initialized)
    {
        pthread_mutex_unlock(&g_log.lock);
        return 1;           /* running already: its owner configures and stops it */
    }

    if (capacity == 0)
        capacity = HERMES_LOG_DEFAULT_CAPACITY;

    g_log.entries = (hermes_log_entry_t *)calloc(capacity, sizeof(*g_log.entries));
    if (!g_log.entries)
    {
        pthread_mutex_unlock(&g_log.lock);
        return -1;
    }

    g_log.capacity        = capacity;
    g_log.head            = 0;
    g_log.tail            = 0;
    g_log.count           = 0;
    g_log.running         = true;
    g_log.initialized     = true;
    g_log.startup_mono_ms = mono_ms_now();
    g_log.file_fp          = NULL;
    g_log.retired_fps      = NULL;
    g_log.retired_fp_count = 0;
    g_log.retired_fp_cap   = 0;
    g_log.file_min_level   = HERMES_LOG_LEVEL_DEBUG;
    g_log.file_jsonl      = false;
    g_log.file_status[0]  = '\0';
    g_log.comp_table_size = 0;
    atomic_store_explicit(&g_log.dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&g_log.min_level, HERMES_LOG_LEVEL_INFO, memory_order_relaxed);
    update_effective_min_locked();
    pthread_mutex_unlock(&g_log.lock);

    rc = pthread_create(&g_log.worker, NULL, log_worker, NULL);
    if (rc != 0)
    {
        pthread_mutex_lock(&g_log.lock);
        g_log.running     = false;
        g_log.initialized = false;
        free(g_log.entries);
        g_log.entries  = NULL;
        g_log.capacity = 0;
        pthread_mutex_unlock(&g_log.lock);
        return -1;
    }

    return 0;
}

void hermes_log_shutdown(void)
{
    pthread_t worker;
    bool should_join = false;

    pthread_mutex_lock(&g_log.lock);
    if (!g_log.initialized)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    g_log.running = false;
    worker        = g_log.worker;
    should_join   = true;
    pthread_cond_broadcast(&g_log.cond);
    pthread_mutex_unlock(&g_log.lock);

    if (should_join)
        pthread_join(worker, NULL);

    /* Worker has exited — safe to close files and free memory. */
    pthread_mutex_lock(&g_log.lock);
    if (g_log.file_fp)
    {
        fclose(g_log.file_fp);
        g_log.file_fp = NULL;
    }
    close_retired_fps_locked(NULL);
    free(g_log.retired_fps);
    g_log.retired_fps      = NULL;
    g_log.retired_fp_cap   = 0;
    free(g_log.entries);
    g_log.entries     = NULL;
    g_log.capacity    = 0;
    g_log.count       = 0;
    g_log.head        = 0;
    g_log.tail        = 0;
    g_log.initialized = false;
    pthread_mutex_unlock(&g_log.lock);
}

void hermes_log_set_level(hermes_log_level_t level)
{
    pthread_mutex_lock(&g_log.lock);
    atomic_store_explicit(&g_log.min_level, (int)level, memory_order_relaxed);
    update_effective_min_locked();
    pthread_mutex_unlock(&g_log.lock);
}

void hermes_log_set_component_level(const char *component, hermes_log_level_t level)
{
    if (!component)
        return;

    pthread_mutex_lock(&g_log.lock);
    for (int i = 0; i < g_log.comp_table_size; i++)
    {
        if (strcmp(g_log.comp_table[i].name, component) == 0)
        {
            g_log.comp_table[i].level = level;
            update_effective_min_locked();
            pthread_mutex_unlock(&g_log.lock);
            return;
        }
    }
    if (g_log.comp_table_size < HERMES_LOG_COMP_TABLE_MAX)
    {
        snprintf(g_log.comp_table[g_log.comp_table_size].name,
                 HERMES_LOG_COMPONENT_MAX, "%s", component);
        g_log.comp_table[g_log.comp_table_size].level = level;
        g_log.comp_table_size++;
        update_effective_min_locked();
    }
    pthread_mutex_unlock(&g_log.lock);
}

int hermes_log_set_file(const char *path, hermes_log_level_t min_level, bool jsonl)
{
    if (!path)
        return -1;

    /* The day a file already there was last written, for main:log_daily. */
    struct stat st;
    int64_t file_day = stat(path, &st) == 0 && st.st_size > 0
                           ? (int64_t)st.st_mtime / SECONDS_PER_DAY : -1;

    FILE *fp = fopen(path, "a");
    if (!fp)
    {
        /* The whole point of a file sink is to survive where nobody is
         * watching the terminal, so a silent failure here is the worst
         * outcome: the operator believes the run is being recorded and only
         * finds out when there is nothing to send.  Keep the reason in the
         * status the UI can read and print it to the one stream that does not
         * depend on the file (invisible in a windowsgui build, hence the
         * status).  Return -1 so callers can still react. */
        char status[HERMES_LOG_STATUS_MAX];
        snprintf(status, sizeof(status),
                 "cannot open log file '%s': %s; file logging disabled",
                 path, strerror(errno));

        pthread_mutex_lock(&g_log.lock);
        snprintf(g_log.file_status, sizeof(g_log.file_status), "%s", status);
        pthread_mutex_unlock(&g_log.lock);

        fprintf(stderr, "hermes_log: %s\n", status);
        return -1;
    }

    /* Report where the file actually landed.  A relative path resolves
     * against the process's working directory, which on Windows is often not
     * the folder the operator is looking in -- "no log" is then really "log
     * somewhere else", and only the absolute path tells the two apart. */
    char status[HERMES_LOG_STATUS_MAX];
#if defined(_WIN32)
    char resolved[HERMES_LOG_STATUS_MAX * 8];
    const char *shown =
        _fullpath(resolved, path, sizeof(resolved)) ? resolved : path;
    snprintf(status, sizeof(status), "writing log to %s", shown);
#else
    char *resolved = realpath(path, NULL);
    snprintf(status, sizeof(status), "writing log to %s",
             resolved ? resolved : path);
    free(resolved);
#endif

    pthread_mutex_lock(&g_log.lock);
    /* Defer close of old file until drained (worker may still have queued entries). */
    if (g_log.file_fp)
        retire_file_fp_locked(g_log.file_fp);
    g_log.file_fp        = fp;
    if (strlen(path) < sizeof(g_log.file_path))   /* else: not rotated */
        snprintf(g_log.file_path, sizeof(g_log.file_path), "%s", path);
    else
        g_log.file_path[0] = '\0';
    g_log.rotate_failed  = false;
    g_log.file_day       = file_day;
    if (atomic_load(&g_dead_fp) == fp)
        atomic_store(&g_dead_fp, NULL);
    g_log.file_min_level = min_level;
    g_log.file_jsonl     = jsonl;
    /* Announce only when the outcome changes: the daemon sets the same file
     * twice (main() brings the logger up, then the engine init sets it again),
     * and a duplicate line at the top of every log is noise. */
    bool announce = (strcmp(g_log.file_status, status) != 0);
    snprintf(g_log.file_status, sizeof(g_log.file_status), "%s", status);
    update_effective_min_locked();
    pthread_mutex_unlock(&g_log.lock);

    /* Into the new sink as well: whoever later opens a stray session.log can
     * see from its first line where it was meant to live. */
    if (announce)
        HLOGI("log", "%s", status);
    return 0;
}

const char *hermes_log_file_status(void)
{
    return g_log.file_status[0] ? g_log.file_status : NULL;
}

void hermes_log_close_file(void)
{
    pthread_mutex_lock(&g_log.lock);
    if (g_log.file_fp)
    {
        /* Defer actual fclose() until queued entries drain. */
        retire_file_fp_locked(g_log.file_fp);
        g_log.file_fp = NULL;
    }
    g_log.file_path[0] = '\0';
    update_effective_min_locked();
    pthread_mutex_unlock(&g_log.lock);
}

unsigned long hermes_log_dropped_count(void)
{
    return atomic_load_explicit(&g_log.dropped, memory_order_relaxed);
}

uint64_t hermes_uptime_ms(void)
{
    if (g_log.startup_mono_ms == 0)
        return 0;
    return mono_ms_now() - g_log.startup_mono_ms;
}

void hermes_logf(hermes_log_level_t level, const char *component, const char *fmt, ...)
{
    hermes_log_entry_t entry;
    va_list ap;

    if (!fmt)
        return;

    /* Fast path: skip if below every active threshold. */
    if ((int)level < atomic_load_explicit(&g_log.effective_min, memory_order_relaxed))
        return;

    clock_gettime(CLOCK_REALTIME, &entry.ts);
    entry.uptime_ms = (uint32_t)(mono_ms_now() - g_log.startup_mono_ms);
    entry.level     = level;
    snprintf(entry.component, sizeof(entry.component), "%s",
             component ? component : "core");

    va_start(ap, fmt);
    vsnprintf(entry.message, sizeof(entry.message), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_log.lock);
    if (!g_log.initialized || !g_log.running || !g_log.entries || g_log.capacity == 0)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    entry.to_stderr = ((int)level >= component_min_locked(component));
    entry.to_file   = (g_log.file_fp != NULL &&
                       (int)level >= (int)g_log.file_min_level);
    /* Snapshot file context into the entry so the worker needs no shared state. */
    entry.file_fp   = entry.to_file ? g_log.file_fp : NULL;
    entry.file_jsonl = g_log.file_jsonl;

    if (!entry.to_stderr && !entry.to_file)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    while (g_log.running && g_log.count >= g_log.capacity)
        pthread_cond_wait(&g_log.cond, &g_log.lock);

    if (!g_log.initialized || !g_log.running || !g_log.entries || g_log.capacity == 0)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    /* Re-snapshot sink after wait: the lock was released and the old FILE may be closed. */
    entry.to_file    = (g_log.file_fp != NULL &&
                        (int)level >= (int)g_log.file_min_level);
    entry.file_fp    = entry.to_file ? g_log.file_fp : NULL;
    entry.file_jsonl = g_log.file_jsonl;
    if (!entry.to_stderr && !entry.to_file)
    {
        pthread_mutex_unlock(&g_log.lock);
        return;
    }

    g_log.entries[g_log.tail] = entry;
    g_log.tail = (g_log.tail + 1) % g_log.capacity;
    g_log.count++;
    pthread_cond_signal(&g_log.cond);
    pthread_mutex_unlock(&g_log.lock);
}
