/* HERMES Modem
 *
 * Copyright (C) 2025 Rhizomatica
 * Author: Rafael Diniz <rafael@riseup.net>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <math.h>

#ifdef __linux__
#include <sched.h>
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif


#include "freedv_api.h"
#include "ldpc_codes.h"
#include "arq.h"
#include "arq_trace.h"
#include "modem.h"
#include "broadcast.h"
#include "defines_modem.h"
#include "audioio/audioio.h"
#include "tcp_interfaces.h"
#include "hermes_log.h"
#include "radio_io.h"
#include "gui_interface/ui_communication.h"
#include "cfg_utils.h"
#include "mercury_engine.h"
#include "mercury_cli.h"
#include "mercury_version.h"

extern cbuf_handle_t capture_buffer;
extern cbuf_handle_t playback_buffer;

static volatile sig_atomic_t g_signal_count = 0;
/* Once the engine is up, the first signal asks for the stop instead of
 * setting mercury_stop itself: a session is then ended on the air first
 * (mercury_engine_say_goodbye), which needs the modem still keying.  Before
 * that (init), mercury_stop at once, as always. */
static volatile sig_atomic_t g_engine_up = 0;
static volatile sig_atomic_t g_stop_requested = 0;

/* How long after start an audio path that FAILED ends Mercury (#505).
 * The Hermes-Lite 2 asks for a radio in 4.8 s cycles (4 x 700 ms, then a 2 s
 * sleep), so its third round ends about 12.4 s in: any radio switched on by
 * 10 s is found before this. */
#define AUDIO_START_CHECK_MS 13000

#ifndef _WIN32
/* A forced exit must never leave the transmitter keyed.
 *
 * The first signal starts an orderly shutdown, which finishes the frame in
 * flight and unkeys.  A second one used to _exit() on the spot -- mid-frame,
 * PTT still asserted.  On a hermes_shm station the radio daemon then held the
 * key: an IC-7100 stayed in transmit for 4 h 40 min after `sudo timeout -s INT
 * ... mercury -t` delivered its one SIGINT twice (timeout signals the whole
 * process group and sudo relays it too).
 *
 * So: a second signal within DUPLICATE_WINDOW_MS of the first is the same
 * request delivered twice, and is ignored.  A later one -- someone insisting --
 * still forces the exit, but through a thread that drops PTT first: unkeying
 * takes locks (radio_cmd's shared mutexes, hamlib), which a signal handler must
 * not touch, while write() is async-signal-safe.
 *
 * The handler wakes the thread through a pipe, not an unnamed semaphore:
 * macOS declares sem_init() but does not implement it (it returns -1 with
 * ENOSYS), so with a semaphore the thread was never started there and a forced
 * exit on a Mac left PTT as it stood.
 *
 * alarm() is the backstop if even the unkey hangs, and it BOUNDS the hang: it
 * does not guarantee the unkey.  SIGALRM's default action ends the process as
 * it stands, and no handler could do better -- the unkey needs the very locks
 * that may be what is stuck.  The grace is therefore long enough for a slow
 * CAT unkey with hamlib retries, the same bound main() gives an orderly
 * shutdown. */
#include <fcntl.h>
#include <pthread.h>
#include <time.h>

#define DUPLICATE_WINDOW_MS 1000
#define FORCED_EXIT_GRACE_S 10
static int                   g_force_exit_pipe[2] = { -1, -1 };
static struct timespec       g_first_signal_ts;
static volatile sig_atomic_t g_force_exit_ready = 0;  /* the unkey thread is up */
static volatile sig_atomic_t g_forcing          = 0;  /* a forced exit is under way */

static void *forced_exit_thread(void *arg)
{
    (void)arg;
    char c;
    while (read(g_force_exit_pipe[0], &c, 1) != 1)
        ;                                   /* EINTR */
    if (radio_io_enabled())
        radio_io_key_off();
    static const char msg[] = "Transmitter unkeyed; exiting.\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
    return NULL;
}

static void start_forced_exit_thread(void)
{
    pthread_t th;
    if (g_force_exit_ready)
        return;
    if (pipe(g_force_exit_pipe) != 0)
        return;
    (void)fcntl(g_force_exit_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(g_force_exit_pipe[1], F_SETFD, FD_CLOEXEC);
    if (pthread_create(&th, NULL, forced_exit_thread, NULL) != 0)
    {
        close(g_force_exit_pipe[0]);
        close(g_force_exit_pipe[1]);
        g_force_exit_pipe[0] = g_force_exit_pipe[1] = -1;
        return;
    }
    pthread_detach(th);
    g_force_exit_ready = 1;
}
#endif

#ifndef _WIN32
/* The orderly shutdown's backstop: say which step hung, then die of SIGALRM
 * as before (write() and raise() are async-signal-safe). */
static void shutdown_watchdog(int sig)
{
    static const char pre[] = "Shutdown watchdog: stuck in ";
    const char *step = mercury_engine_shutdown_step();
    if (!step) step = "(not started)";
    (void)!write(STDERR_FILENO, pre, sizeof(pre) - 1);
    (void)!write(STDERR_FILENO, step, strlen(step));
    (void)!write(STDERR_FILENO, "\n", 1);
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

static void handle_termination_signal(int sig)
{
    (void)sig;
    if (g_signal_count)
    {
#ifndef _WIN32
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (long)(now.tv_sec - g_first_signal_ts.tv_sec) * 1000L +
                  (now.tv_nsec - g_first_signal_ts.tv_nsec) / 1000000L;
        if (ms < DUPLICATE_WINDOW_MS)
            return;                         /* the same request, delivered twice */
        if (g_forcing)
            return;                         /* already on its way out */
        g_forcing = 1;
        if (!g_force_exit_ready)
        {
            /* No unkey thread (it could not be created): the old behaviour,
             * rather than write() to a pipe that may not exist. */
            static const char msg[] = "Caught second signal, forcing exit.\n";
            (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
            _exit(1);
        }
        static const char msg[] = "Caught second signal, unkeying and forcing exit.\n";
        (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
        alarm(FORCED_EXIT_GRACE_S);
        (void)!write(g_force_exit_pipe[1], "x", 1);
        return;
#else
        /* Windows still exits here with PTT as it stands. */
        static const char msg[] = "Caught second signal, forcing exit.\n";
        (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
        _exit(1);
#endif
    }
#ifndef _WIN32
    /* Timestamp first: a duplicate that lands right after the count flips must
     * find it.  (The handlers also block each other; see below.) */
    clock_gettime(CLOCK_MONOTONIC, &g_first_signal_ts);
#endif
    g_signal_count = 1;
    static const char msg[] = "Signal received, shutting down...\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    if (g_engine_up)
        g_stop_requested = 1;
    else
        mercury_stop = true;
}

/* SIGINT/SIGTERM -> handle_termination_signal.  On POSIX via sigaction, with
 * each signal blocking the other while the handler runs: they are distinct
 * signals, so without the mask a SIGTERM could interrupt the SIGINT handler
 * half-way and read its state half-written.  Also brings up the unkey thread,
 * only on the paths that can transmit (not -h/-V/-l). */
static void install_termination_handlers(void)
{
#ifndef _WIN32
    start_forced_exit_thread();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_termination_signal;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGINT);
    sigaddset(&sa.sa_mask, SIGTERM);
    /* What signal() gave us on glibc.  On BSD/macOS signal() did not restart
     * interrupted syscalls, so this makes them restart there too (at most one
     * more msleep() before the shutdown loop sees the flag). */
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
#else
    signal(SIGINT, handle_termination_signal);
    signal(SIGTERM, handle_termination_signal);
#endif
}

#ifdef _WIN32
/* Without -L, Windows has the log the GUI writes: <exe dir>\logs\mercury_engine.log,
 * appended to.  Run directly, mercury.exe logged only to its console, and
 * operators had no log to send: field reports came as screen videos (#392,
 * #393), the log they looked for was the GUI's.  NULL when the directory
 * cannot be found. */
static const char *win_default_log_path(void)
{
    static char path[MAX_PATH + 32];
    char dir[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, dir, sizeof dir);
    if (n == 0 || n >= sizeof dir)
        return NULL;
    char *slash = strrchr(dir, '\\');
    if (!slash)
        return NULL;
    *slash = '\0';
    snprintf(path, sizeof path, "%s\\logs", dir);
    CreateDirectoryA(path, NULL);          /* there already: fine */
    snprintf(path, sizeof path, "%s\\logs\\mercury_engine.log", dir);
    return path;
}
#endif

int main(int argc, char *argv[])
{
#ifdef _WIN32
    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return EXIT_FAILURE;
    }
#endif

    /* Parse CLI + config into one struct (shared with the UI bridge). */
    mercury_cli_t cli;
    if (mercury_cli_parse(argc, argv, "mercury.ini", &cli) != 0)
        return EXIT_FAILURE;

    if (cli.action == MERCURY_CLI_TEST_PTT)
    {
        install_termination_handlers();
        return mercury_cli_run_ptt_test(&cli) == 0
                   ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /* -h/-l/-z/-K/-V print and exit. */
    if (mercury_cli_run_info_action(&cli, argv[0]))
        return EXIT_SUCCESS;

    /* Announce the version only when the modem is actually starting, not for
     * the informational actions above (so -V etc. print a single line). */
    mercury_print_version_banner();

    install_termination_handlers();

    if (cli.cpu_nr != -1)
    {
#if defined(__linux__)
        cpu_set_t mask;
        CPU_ZERO(&mask);
        CPU_SET(cli.cpu_nr, &mask);
        sched_setaffinity(0, sizeof(mask), &mask);
        printf("RUNNING ON CPU Nr %d\n", sched_getcpu());
#endif
    }

#ifdef _WIN32
    if (!cli.log_file_path && (cli.log_file_path = win_default_log_path()) != NULL)
        printf("Logging to %s (-L chooses another file)\n", cli.log_file_path);
#endif

    /* Bring up the logger before engine init so the banner/printf context and
     * the engine's own startup logs share one destination. */
    hermes_log_set_utc(cli.cfg.log_utc);
    hermes_log_set_max_bytes((unsigned long long)cli.cfg.log_max_mb * 1024ULL * 1024ULL);
    hermes_log_set_daily(cli.cfg.log_daily, cli.cfg.log_keep_days);
    char build[64];
    snprintf(build, sizeof(build), "Mercury %s (git %.8s)", MERCURY_VERSION, GIT_HASH);
    hermes_log_set_build(build);
    if (hermes_log_init(1024) == 0)
    {
        hermes_log_level_t min_level = cli.cfg.trace ? HERMES_LOG_LEVEL_TRACE
                                      : cli.cfg.verbose ? HERMES_LOG_LEVEL_DEBUG
                                                        : HERMES_LOG_LEVEL_INFO;
        hermes_log_set_level(min_level);
        if (cli.log_file_path)
            hermes_log_set_file(cli.log_file_path,
                                cli.cfg.trace ? HERMES_LOG_LEVEL_TRACE
                                : cli.cfg.verbose ? HERMES_LOG_LEVEL_DEBUG
                                                  : HERMES_LOG_LEVEL_TIMING,
                                cli.log_file_jsonl);
        HLOGI("main", "Async logger initialized (min_level=%s)",
              cli.cfg.trace ? "TRACE" : cli.cfg.verbose ? "DEBUG" : "INFO");
        HLOGI("main", "%s", build);
    }
    else
    {
        fprintf(stderr, "Warning: async logger unavailable\n");
    }

    mercury_engine_set_keep_on_radio_fail(cli.keep_on_audio_fail);
    if (mercury_engine_init(&cli.cfg, cli.cfg_path, cli.log_file_path, cli.log_file_jsonl,
                            cli.startup_mode, cli.test_mode) != 0)
    {
        fprintf(stderr, "Mercury engine init failed.\n");
        hermes_log_shutdown();
        return EXIT_FAILURE;
    }

    g_engine_up = 1;
    /* From the command line, an audio path that fails to start ends Mercury
     * with a non-zero exit (#505): otherwise the TNC answers every command
     * but neither hears nor transmits, and a supervisor sees it healthy.  The
     * GUI runs the engine in-process, not through here, and keeps running so
     * the operator can pick another device.  Judged once, at the end of
     * AUDIO_START_CHECK_MS, unless both paths run before: the Hermes-Lite 2
     * backend reports FAILED while it goes on looking for a radio being
     * switched on.  Only a path that FAILED counts: one not up yet (RTP before
     * the radio streams, the test backends, which report nothing) is not a
     * failure.  -N keeps it running, as the GUI does, and -G implies it: the
     * web and Qt interfaces drive this engine and need it alive to set
     * another device.  The flag only, not ui_enabled in mercury.ini, which the
     * GUI writes there itself.  Either direction failing is enough: a modem
     * that cannot transmit cannot answer a call. */
    int exit_code = 0;
    /* The first sample is immediate. Count it in addition to the sleeps. */
    const int service_ms = 500;
    int audio_checks = cli.keep_on_audio_fail ? 0 : 1 + AUDIO_START_CHECK_MS / service_ms;
    while (!mercury_stop && !g_stop_requested)
    {
        if (audio_checks > 0)
        {
            char why[400];   /* Check both directions and read their reasons under one lock. */
            if (audioio_capture_health() == AUDIO_HEALTH_RUNNING &&
                audioio_playback_health() == AUDIO_HEALTH_RUNNING)
                audio_checks = 0;
            else if (--audio_checks == 0 && !audioio_health_ok(why, sizeof(why)))
            {
                HLOGE("main", "Audio failed to start (%s): exiting.  Set the sound card with -i/-o, "
                      "or input_device/output_device in mercury.ini (mercury -z lists them); "
                      "-N keeps Mercury running", why);
                exit_code = EXIT_FAILURE;
                break;
            }
        }
        radio_io_service();         /* e.g. a PTT OFF lost while rigctld was down */
        msleep(service_ms);
    }

    /* A session up: end it on the air before the watchdog below starts
     * counting (a second signal still forces the exit). */
    mercury_engine_say_goodbye();
    mercury_stop = true;

    /* Diagnosis build only: the answerer never disconnects, so its trace would
     * otherwise be lost.  No-op unless ARQ_TRACE_ENABLED. */
    ARQ_TRACE_DUMP("shutdown");

#ifndef _WIN32
    signal(SIGALRM, shutdown_watchdog);
    alarm(10);
#endif

    mercury_engine_shutdown();
    hermes_log_shutdown();          /* ours: started above, before the engine */

    return exit_code;
}
