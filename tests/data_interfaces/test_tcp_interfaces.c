/*
 * TCP TNC Interface Unit Tests
 *
 * Tests for data_interfaces/tcp_interfaces.c — VARA-compatible command
 * parsing (execute_control_command) and status emitter formatting.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <unistd.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <dirent.h>

/* Project headers for type declarations */
#include "os_interop.h"
#include "ring_buffer_posix.h"
#include "net.h"
#include "arq.h"
#include "chan.h"
#include "defines_modem.h"
#include "kiss.h"
#include "hermes_log.h"
#include "radio_io.h"

/* Interpose joins only to schedule the disconnect/read race deterministically. */
static int test_server_join(pthread_t thread, void **result);
#define pthread_join test_server_join
/* The shutdown cases bind port zero. Publish the assigned port only once
 * the real listener is ready, without releasing it between probe and use. */
static atomic_int shutdown_port = -1;
static int test_server_listen(int fd, int backlog)
{
    int rc = listen(fd, backlog);
    if (rc == 0 && shutdown_port == 0)
    {
        struct sockaddr_in bound;
        socklen_t len = sizeof(bound);
        shutdown_port = getsockname(fd, (struct sockaddr *)&bound, &len) == 0
                        ? ntohs(bound.sin_port) : -1;
    }
    return rc;
}
#define listen test_server_listen
/* include source to get access to static functions */
/* The control-line queue: captured here, not put in a ring (see below). */
static int capture_queued_line(const uint8_t *line, size_t len);
#define TNC_TXQ_PUT(q, data, len) capture_queued_line((data), (len))
#include "../../data_interfaces/tcp_interfaces.c"
#undef listen
#undef pthread_join

#include "unity.h"

/* ---- hermes_log stubs ---- */

static _Thread_local char bcast_error[256];

void hermes_logf(hermes_log_level_t level, const char *component,
                 const char *fmt, ...)
{
    if (level != HERMES_LOG_LEVEL_ERROR || !component || strcmp(component, "tcp-bcast"))
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(bcast_error, sizeof(bcast_error), fmt, ap);
    va_end(ap);
}

uint64_t hermes_uptime_ms(void) { return 1000; }

/* ---- arq stubs ---- */

static arq_cmd_msg_t captured_cmd;
static int captured_cmd_count = 0;
static int arq_submit_return = 0;

int arq_submit_tcp_cmd(const arq_cmd_msg_t *cmd)
{
    memcpy(&captured_cmd, cmd, sizeof(arq_cmd_msg_t));
    captured_cmd_count++;
    return arq_submit_return;
}

int arq_submit_tcp_piece(const uint8_t *data, size_t len, uint64_t *ticket)
{
    (void)data; (void)len; (void)ticket;
    return 0;
}

void arq_abandon_tcp_piece(uint64_t *ticket)
{
    *ticket = UINT64_MAX;
}

static arq_runtime_snapshot_t mock_snapshot;
static bool mock_snapshot_valid = true;

bool arq_get_runtime_snapshot(arq_runtime_snapshot_t *snapshot)
{
    if (mock_snapshot_valid && snapshot)
        memcpy(snapshot, &mock_snapshot, sizeof(*snapshot));
    return mock_snapshot_valid;
}

static int mock_bandwidth_hz = 2300;

int arq_reported_bandwidth_hz(void)
{
    return mock_bandwidth_hz;
}

bool arq_is_link_connected(void) { return false; }
bool arq_call_in_progress(void) { return false; }
static bool mock_link_connected, mock_link_busy;
bool arq_link_connected_now(bool *connected)
{
    if (!connected || mock_link_busy) return false;
    *connected = mock_link_connected;
    return true;
}
int arq_buffer_bytes_nowait(void) { return mock_snapshot_valid ? mock_snapshot.tx_backlog_bytes : 0; }
bool arq_rx_open_nowait(void) { return false; }
static atomic_int discard_stale_rx_calls;
void arq_discard_stale_rx(void) { discard_stale_rx_calls++; }
size_t arq_discard_stale_tx(void) { return 0; }

void arq_set_trx(int trx) { arq_conn.TRX = trx; }
int  arq_get_trx(void)    { return arq_conn.TRX; }

/* Station ID (#754): the host's CWID as arq.c gets it, and what a bare CWID
 * is told (arq.c decides it from the setting and MYCALL too). */
static int  mock_cwid_host = -1;      /* -1: never said */
static bool mock_station_id_on;
void arq_station_id_host(bool cwid_on) { mock_cwid_host = cwid_on; }

/* The host's COMPRESSION, as arq.c gets it. */
static bool mock_compression_host;
void arq_compression_set_host(bool on) { mock_compression_host = on; }
bool arq_station_id_query(void) { return mock_station_id_on; }

void arq_conn_get_calls(char *my_call, char *src_addr, char *dst_addr, size_t bufsz)
{
    if (bufsz == 0) return;
    if (my_call)  snprintf(my_call,  bufsz, "%s", arq_conn.my_call_sign);
    if (src_addr) snprintf(src_addr, bufsz, "%s", arq_conn.src_addr);
    if (dst_addr) snprintf(dst_addr, bufsz, "%s", arq_conn.dst_addr);
}

/* ---- message_store stubs ---- */

static char last_feed_plane[8], last_feed_dir[4], last_feed_text[256];
static int  feed_count = 0;
void msg_store_feed(const char *plane, const char *dir, const char *peer,
                    const uint8_t *data, size_t len)
{
    (void)peer;
    snprintf(last_feed_plane, sizeof(last_feed_plane), "%s", plane);
    snprintf(last_feed_dir, sizeof(last_feed_dir), "%s", dir);
    size_t n = len < sizeof(last_feed_text) - 1 ? len : sizeof(last_feed_text) - 1;
    memcpy(last_feed_text, data, n);
    last_feed_text[n] = '\0';
    feed_count++;
}

void msg_store_reset(const char *plane, const char *dir)
{
    (void)plane; (void)dir;
}

/* ---- net stubs ---- */

int cli_ctl_sockfd = -1;
int cli_data_sockfd = -1;
atomic_int status_ctl = 0;
atomic_int status_data = 0;

static uint8_t last_tcp_write_buf[256];
static size_t last_tcp_write_len = 0;
static int tcp_write_call_count = 0;
/* Every control-port write since setUp, for multi-line replies. */
static char tcp_transcript[2048];

ssize_t tcp_write(int port_type, uint8_t *buffer, size_t tx_size)
{
    (void)port_type;
    size_t used = strlen(tcp_transcript);
    if (used + tx_size < sizeof(tcp_transcript)) {
        memcpy(tcp_transcript + used, buffer, tx_size);
        tcp_transcript[used + tx_size] = '\0';
    }
    if (tx_size < sizeof(last_tcp_write_buf)) {
        memcpy(last_tcp_write_buf, buffer, tx_size);
        last_tcp_write_buf[tx_size] = '\0';
        last_tcp_write_len = tx_size;
    }
    tcp_write_call_count++;
    return (ssize_t)tx_size;
}

ssize_t tcp_write_all(int port_type, uint8_t *buffer, size_t tx_size)
{
    return tcp_write(port_type, buffer, tx_size);
}

void net_set_status(int pt, int st) { (void)pt; (void)st; }
static int mock_net_status[8];   /* NET_CONNECTED for every port: setUp */
int net_get_status(int pt) { return (pt >= 0 && pt < 8) ? mock_net_status[pt] : NET_CONNECTED; }
ssize_t tcp_send_some(int port_type, const uint8_t *buffer, size_t len)
{
    (void)port_type; (void)buffer;
    return (ssize_t)len;
}
int net_wait_for_status(int p, int s, int t) { (void)p; (void)s; (void)t; return 0; }
int net_wait_while_status(int p, int s, int t) { (void)p; (void)s; (void)t; return 0; }
int listen4connection(int p) { (void)p; return 0; }
ssize_t tcp_read(int pt, uint8_t *b, size_t s) { (void)pt; (void)b; (void)s; return 0; }
int tcp_close(int pt) { (void)pt; return 0; }

/* ---- radio_io stubs ---- */

bool radio_io_enabled(void) { return false; }
int radio_io_key_on(void) { return 0; }
int radio_io_key_off(void) { return 0; }

/* ---- modem tuning-carrier stubs ---- */

static float mock_tune_start_dbfs  = 0.0f;
static int   mock_tune_start_calls = 0;
static int   mock_tune_start_rc    = 0;     /* what modem_tune_start returns */
static int   mock_tune_stop_calls  = 0;
static float mock_tune_level_dbfs  = -15.0f;

int modem_tune_start(float dbfs)
{
    mock_tune_start_dbfs = dbfs;
    mock_tune_start_calls++;
    return mock_tune_start_rc;
}
void  modem_tune_stop(void)        { mock_tune_stop_calls++; }
bool  modem_tune_active(void)      { return false; }
float modem_tune_level_dbfs(void)  { return mock_tune_level_dbfs; }
static float mock_drive_db = 1.0f;      /* 1.0: never set */
static int   mock_drive_calls = 0;
int modem_set_drive_db(float db) { mock_drive_calls++; mock_drive_db = db; return 0; }

/* ---- modem listen-mode stubs ---- */

static int mock_listen_mode_set    = -1;   /* last mode passed to the setter */
static int mock_listen_mode_calls  = 0;
static int mock_listen_mode_rc     = 0;    /* what modem_set_listen_mode returns */
static int mock_listen_mode_cur    = FREEDV_MODE_DATAC15;

int modem_set_listen_mode(int mode)
{
    mock_listen_mode_calls++;
    if (mock_listen_mode_rc == 0)
        mock_listen_mode_set = mode;
    return mock_listen_mode_rc;
}
int    modem_get_listen_mode(void)          { return mock_listen_mode_cur; }
size_t modem_get_broadcast_frame_size(void) { return 14; }

/* ---- modem station-message (beacon) stubs ---- */

static int mock_beacon_calls = 0;
static int mock_beacon_mode  = -1;
static size_t mock_beacon_len = 0;
static int mock_beacon_rc = 0;

bool modem_beacon_mode_ok(int mode)
{
    return mode == FREEDV_MODE_DATAC16 || mode == FREEDV_MODE_DATAC15 ||
           mode == 100;   /* MERCURY_MODE_MFSK */
}
int modem_beacon_send(const uint8_t *frame, size_t len, int mode)
{
    (void)frame;
    mock_beacon_calls++;
    mock_beacon_mode = mode;
    mock_beacon_len = len;
    return mock_beacon_rc;
}

/* ---- modem monitor-mode stubs ---- */

static bool mock_monitor_enabled = false;
static int  mock_monitor_set_calls = 0;

void modem_set_monitor_enabled(bool enabled)
{
    mock_monitor_enabled = enabled;
    mock_monitor_set_calls++;
}
bool modem_get_monitor_enabled(void) { return mock_monitor_enabled; }

/* ---- busy detector channel change (LISTEN OFF) ---- */

static int mock_busy_channel_changed_calls = 0;
void modem_busy_channel_changed(void) { mock_busy_channel_changed_calls++; }

/* ---- BUSYDETECT / BUSYRESEED switches ---- */

static bool mock_busy_detect    = false;
static int  mock_busy_detect_set_calls = 0;
void modem_set_busy_detect_enabled(bool enabled)
{
    mock_busy_detect = enabled;
    mock_busy_detect_set_calls++;
}
bool modem_get_busy_detect_enabled(void) { return mock_busy_detect; }

static bool mock_busy_reseed    = false;
static int  mock_busy_reseed_set_calls = 0;
void modem_set_busy_reseed_on_hop(bool enabled)
{
    mock_busy_reseed = enabled;
    mock_busy_reseed_set_calls++;
}
bool modem_get_busy_reseed_on_hop(void) { return mock_busy_reseed; }

static float mock_busy_threshold = 10.0f;
static int   mock_busy_threshold_set_calls = 0;
void modem_set_busy_threshold_db(float threshold_db)
{
    mock_busy_threshold = threshold_db;
    mock_busy_threshold_set_calls++;
}
float modem_get_busy_threshold_db(void) { return mock_busy_threshold; }

static float    mock_busy_hysteresis = 3.0f;
static uint32_t mock_busy_hang       = 1500;
static int      mock_busy_hyst_hang_set_calls = 0;   /* hysteresis, hang, debounce */
void modem_set_busy_hysteresis_db(float hysteresis_db)
{
    mock_busy_hysteresis = hysteresis_db;
    mock_busy_hyst_hang_set_calls++;
}
float modem_get_busy_hysteresis_db(void) { return mock_busy_hysteresis; }
void modem_set_busy_hang_ms(uint32_t hang_ms)
{
    mock_busy_hang = hang_ms;
    mock_busy_hyst_hang_set_calls++;
}
uint32_t modem_get_busy_hang_ms(void) { return mock_busy_hang; }
static uint32_t mock_busy_debounce = 300;
void modem_set_busy_on_debounce_ms(uint32_t on_debounce_ms)
{
    mock_busy_debounce = on_debounce_ms;
    mock_busy_hyst_hang_set_calls++;
}
uint32_t modem_get_busy_on_debounce_ms(void) { return mock_busy_debounce; }

/* ---- in-flight frame stub (LISTEN OFF diagnostic) ---- */

static bool mock_inflight = false;

bool modem_rx_frame_in_flight(const char **mode_name, uint64_t *for_ms)
{
    if (!mock_inflight)
        return false;
    if (mode_name) *mode_name = "MFSK";
    if (for_ms)    *for_ms = 2100;
    return true;
}

/* Use the actual ring implementation for the shutdown race; retain command
 * test stubs under their usual names. No audio/modem hardware is linked. */
#define size_buffer real_size_buffer
#define read_buffer real_read_buffer
#define clear_buffer real_clear_buffer
#define write_buffer real_write_buffer
#include "../../common/ring_buffer_posix.c"
#undef size_buffer
#undef read_buffer
#undef clear_buffer
#undef write_buffer

static atomic_bool race_enabled, race_read_entered, race_release_read;
static atomic_int race_reads;
static int race_joins;

static int test_server_join(pthread_t thread, void **result)
{
    if (race_enabled && ++race_joins == 2)
        race_release_read = true; /* server is about to join its sender */
    return pthread_join(thread, result);
}

/* ---- ring_buffer stubs ---- */

size_t size_buffer(cbuf_handle_t cbuf) { return race_enabled ? real_size_buffer(cbuf) : 0; }
int read_buffer(cbuf_handle_t cbuf, uint8_t *data, size_t len)
{
    if (!race_enabled) return 0;
    race_read_entered = true; /* sender has passed both size and done checks */
    while (!race_release_read) usleep(1000);
    int rc = real_read_buffer(cbuf, data, len);
    race_reads++;
    return rc;
}
void clear_buffer(cbuf_handle_t cbuf) { if (race_enabled) real_clear_buffer(cbuf); }

static uint8_t last_write_buffer_data[MAX_PAYLOAD];
static size_t  last_write_buffer_len  = 0;
static int     write_buffer_call_count = 0;

int write_buffer(cbuf_handle_t cbuf, uint8_t *data, size_t len)
{
    (void)cbuf;
    write_buffer_call_count++;
    if (len <= MAX_PAYLOAD)
    {
        memcpy(last_write_buffer_data, data, len);
        last_write_buffer_len = len;
    }
    return 0;
}

/* ---- kiss stubs ---- */

int kiss_write_frame(uint8_t *a, int b, uint8_t cmd, uint8_t *c) { (void)a; (void)b; (void)cmd; (void)c; return 0; }
int kiss_read(uint8_t b, uint8_t *c) { (void)b; (void)c; return 0; }
void kiss_reset_state(void) { }

static uint8_t mock_kiss_last_command_val = CMD_DATA;
uint8_t kiss_last_command(void) { return mock_kiss_last_command_val; }

/* ---- control-line capture (TNC_TXQ_PUT) ---- */

static char last_queued_line[256];
/* How many tcp_write() calls had already happened when a line was queued.
 * Lets a test pin the ORDER of a direct write against a queued notification. */
static int queued_after_tcp_writes = -1;
/* Full sequence, not just the last line: MYCALL acknowledges every callsign
 * it accepted, so a test has to see all of them and in order. */
#define MAX_QUEUED_LINES 8
static char queued_lines[MAX_QUEUED_LINES][256];
static int  queued_line_count = 0;
static int  queued_total = 0;            /* every line queued, never dropped */

static int capture_queued_line(const uint8_t *data, size_t len)
{
    memset(last_queued_line, 0, sizeof(last_queued_line));
    if (len < sizeof(last_queued_line))
        memcpy(last_queued_line, data, len);
    queued_after_tcp_writes = tcp_write_call_count;
    if (queued_line_count < MAX_QUEUED_LINES && len < sizeof(queued_lines[0]))
    {
        memset(queued_lines[queued_line_count], 0, sizeof(queued_lines[0]));
        memcpy(queued_lines[queued_line_count], data, len);
        queued_line_count++;
    }
    queued_total++;
    return 0;
}

/* ---- External globals used by tcp_interfaces.c ---- */

cbuf_handle_t data_tx_buffer_arq = NULL;
cbuf_handle_t data_rx_buffer_arq = NULL;
cbuf_handle_t data_tx_buffer_broadcast = NULL;
cbuf_handle_t data_rx_buffer_broadcast = NULL;

/* Matches the _Atomic definition in common/mercury_engine.c; a plain
 * volatile here is a conflicting declaration of the same object. */
_Atomic bool mercury_stop = false;
arq_info arq_conn = {0};

/* ---- setUp / tearDown ---- */

/* arq_wait_tcp_cmds_handled(): what had happened when MYCALL waited. */
static int  wait_calls;
static int  wait_seen_cmds;       /* commands submitted before the wait */
static int  wait_seen_writes;     /* tcp_write() calls before the wait */
static int  wait_seen_queued;     /* queued lines before the wait */
static bool wait_return = true;
bool arq_wait_tcp_cmds_handled(int timeout_ms)
{
    (void)timeout_ms;
    wait_calls++;
    wait_seen_cmds   = captured_cmd_count;
    wait_seen_writes = tcp_write_call_count;
    wait_seen_queued = queued_line_count;
    return wait_return;
}

void setUp(void)
{
    wait_calls = wait_seen_cmds = wait_seen_writes = wait_seen_queued = 0;
    wait_return = true;
    for (int i = 0; i < 8; i++)
        mock_net_status[i] = NET_CONNECTED;
    atomic_store(&host_holds_tnc, false);
    memset(last_tcp_write_buf, 0, sizeof(last_tcp_write_buf));
    tcp_transcript[0] = '\0';
    atomic_store(&ctl_client_local, false);
    last_tcp_write_len = 0;
    tcp_write_call_count = 0;
    memset(&captured_cmd, 0, sizeof(captured_cmd));
    captured_cmd_count = 0;
    arq_submit_return = 0;
    memset(last_queued_line, 0, sizeof(last_queued_line));
    queued_total = 0;
    queued_after_tcp_writes = -1;
    memset(queued_lines, 0, sizeof(queued_lines));
    queued_line_count = 0;
    memset(&arq_conn, 0, sizeof(arq_conn));
    mock_bandwidth_hz = 2300;
    mock_inflight = false;
    mock_link_connected = mock_link_busy = false;
    atomic_store(&tnc_session_up, false);
    atomic_store(&tnc_disconnect_passed, false);

    /* Broadcast framing state */
    memset(last_write_buffer_data, 0, sizeof(last_write_buffer_data));
    last_write_buffer_len  = 0;
    write_buffer_call_count = 0;
    mock_kiss_last_command_val = CMD_DATA;
    atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);
    atomic_store(&bcast_beacon_mode, FREEDV_MODE_DATAC16);   /* the default */
    mock_beacon_calls = 0;
    mock_beacon_mode = -1;
    mock_beacon_len = 0;

    /* tnc_queue_line() refuses lines until the queue is open */
    atomic_store_explicit(&tnc_txq_open, true, memory_order_release);

    /* Reset dedup */
    atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);

    /* Tuning carrier */
    mock_tune_start_dbfs  = 0.0f;
    mock_tune_start_calls = 0;
    mock_tune_start_rc    = 0;
    mock_tune_stop_calls  = 0;
    mock_tune_level_dbfs  = -15.0f;
    mock_drive_db         = 1.0f;      /* 1.0: never set */
    mock_drive_calls      = 0;
    atomic_store(&mycall_cannot_call, false);

    /* Listen mode */
    mock_listen_mode_set   = -1;
    mock_listen_mode_calls = 0;
    mock_listen_mode_rc    = 0;
    mock_listen_mode_cur   = FREEDV_MODE_DATAC15;

    /* Monitor mode */
    mock_monitor_enabled    = false;
    mock_monitor_set_calls  = 0;

    /* Busy detector switches (both off by default) */
    mock_busy_detect           = false;
    mock_busy_detect_set_calls = 0;
    mock_busy_reseed           = false;
    mock_busy_reseed_set_calls = 0;
    mock_busy_threshold        = 10.0f;
    mock_busy_threshold_set_calls = 0;
    mock_busy_hysteresis       = 3.0f;
    mock_busy_hang             = 1500;
    mock_busy_debounce         = 300;
    mock_busy_hyst_hang_set_calls = 0;
    mock_busy_channel_changed_calls = 0;
}

static char crypto_dir[128];

/* Remove DIR and what the crypto tests put in it (files, one level of
 * subdirectories): runs must not pile up in /tmp. */
static void rm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[512];
    struct stat st;

    if (d == NULL)
        return;
    while ((e = readdir(d)) != NULL)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            rm_tree(path);
        else
            remove(path);
    }
    closedir(d);
    rmdir(dir);
}

void tearDown(void)
{
    if (crypto_dir[0])
        rm_tree(crypto_dir);
    crypto_dir[0] = '\0';
}

/* ---- Helpers ---- */

static void assert_ok_response(void)
{
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("OK\r", (char *)last_tcp_write_buf, 3);
}

static void assert_wrong_response(void)
{
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("WRONG\r", (char *)last_tcp_write_buf, 6);
}

/* ---- Command parser tests ---- */

void test_cmd_mycall(void)
{
    char cmd[] = "MYCALL TEST1";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_CALLSIGN, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("TEST1", captured_cmd.arg0);
}

/* REGISTERED answers MYCALL, so the host must not see it before the OK.
 * OK is a direct tcp_write() while notifications are queued for another
 * thread, so emitting REGISTERED from the ARQ event loop could put it on the
 * wire first -- secondary callsigns widen that window, hence the extra tokens
 * here.  Pin the order, not just the content. */
void test_cmd_mycall_registered_follows_ok(void)
{
    char cmd[] = "MYCALL TEST1 SEC1 SEC2";
    execute_control_command(cmd);

    assert_ok_response();
    /* First line out is the primary; the secondaries follow it. */
    TEST_ASSERT_EQUAL_STRING("REGISTERED TEST1\r", queued_lines[0]);
    TEST_ASSERT_GREATER_THAN_INT(0, queued_after_tcp_writes);
}

/* #818: OK and REGISTERED tell the host its callsigns are set, and it may
 * ask CWID at once, which reads the callsign in the ARQ layer.  So MYCALL
 * waits for the ARQ command thread after queueing every callsign (the primary
 * and both secondaries) and before it writes anything. */
void test_cmd_mycall_waits_for_arq_before_ok(void)
{
    char cmd[] = "MYCALL TEST1 SEC1 SEC2";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL_INT(1, wait_calls);
    TEST_ASSERT_EQUAL_INT(3, wait_seen_cmds);
    TEST_ASSERT_EQUAL_INT(0, wait_seen_writes);
    TEST_ASSERT_EQUAL_INT(0, wait_seen_queued);
    assert_ok_response();
    TEST_ASSERT_EQUAL_STRING("REGISTERED TEST1\r", queued_lines[0]);
}

/* A command thread that does not answer in time only delays the reply: OK
 * and REGISTERED still go out, as before #818. */
void test_cmd_mycall_answers_when_arq_wait_times_out(void)
{
    wait_return = false;
    char cmd[] = "MYCALL TEST1";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL_INT(1, wait_calls);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, queued_line_count);
    TEST_ASSERT_EQUAL_STRING("REGISTERED TEST1\r", queued_lines[0]);
}

/* A refused MYCALL queued nothing to wait for. */
void test_cmd_refused_mycall_does_not_wait(void)
{
    arq_submit_return = -1;
    char cmd[] = "MYCALL TEST1";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, wait_calls);
}

/* "REGISTERED <Call>" is per call sign in VARA, and MYCALL can carry
 * secondaries that Mercury will answer for, so each accepted one is
 * acknowledged -- in the order given, primary first.  With [crypto] off no
 * station status follows: the host sees what it saw before encryption. */
void test_cmd_mycall_registers_every_callsign(void)
{
    char cmd[] = "MYCALL TEST1 SEC1 SEC2";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(3, queued_line_count);
    TEST_ASSERT_EQUAL_STRING("REGISTERED TEST1\r", queued_lines[0]);
    TEST_ASSERT_EQUAL_STRING("REGISTERED SEC1\r",  queued_lines[1]);
    TEST_ASSERT_EQUAL_STRING("REGISTERED SEC2\r",  queued_lines[2]);
}

/* Past CALLSIGN_MAX_SECONDARY the ARQ layer drops the extras, so the host
 * must not be told they are registered -- it would address a callsign this
 * station never answers. */
void test_cmd_mycall_does_not_register_dropped_secondaries(void)
{
    char cmd[] = "MYCALL TEST1 S1 S2 S3 S4 S5 S6";
    execute_control_command(cmd);

    assert_ok_response();
    /* the registered ones only (with [crypto] off no station status line) */
    TEST_ASSERT_EQUAL_INT(1 + CALLSIGN_MAX_SECONDARY, queued_line_count);
}

void test_cmd_listen_on(void)
{
    mock_busy_reseed = true;   /* LISTEN ON never re-seeds, even with it on */
    char cmd[] = "LISTEN ON";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_ON, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(0, mock_busy_channel_changed_calls);
}

/* LISTEN OFF starts a scanner's hop.  With BUSYRESEED off (the default) the
 * busy detector keeps its floor: nothing changes from before the option. */
void test_cmd_listen_off(void)
{
    char cmd[] = "LISTEN OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(0, mock_busy_channel_changed_calls);
}

/* With it on, the detector is told the channel may have changed. */
void test_cmd_listen_off_reseeds_busy_floor_when_enabled(void)
{
    mock_busy_reseed = true;
    char cmd[] = "LISTEN OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(1, mock_busy_channel_changed_calls);
}

/* A scanner's LISTEN OFF that lands mid-frame is only logged: the command
 * still goes through and is answered OK. */
void test_cmd_listen_off_mid_frame_still_releases(void)
{
    mock_inflight = true;
    char cmd[] = "LISTEN OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
}

void test_cmd_public_on(void)
{
    char cmd[] = "PUBLIC ON";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_PUBLIC, captured_cmd.type);
    TEST_ASSERT_TRUE(captured_cmd.flag);
}

/* VARA's COMPRESSION: OFF and TEXT / FILES (ON) set it, and any other argument
 * (BPQ32 sends "COMPRESSION 1") is answered OK and changes nothing. */
void test_cmd_compression(void)
{
    static const struct { const char *line; int set; } c[] = {
        { "COMPRESSION OFF", 0 }, { "COMPRESSION TEXT", 1 }, { "COMPRESSION FILES", 1 },
        { "COMPRESSION ON", 1 }, { "COMPRESSION 1", -1 }, { "COMPRESSION", -1 },
        { "COMPRESSION OFF NOW", -1 },
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++)
        for (int was = 0; was <= 1; was++)
        {
            char cmd[64];
            snprintf(cmd, sizeof(cmd), "%s", c[i].line);
            mock_compression_host = was;
            tcp_write_call_count = 0;
            execute_control_command(cmd);
            assert_ok_response();
            TEST_ASSERT_EQUAL_MESSAGE(c[i].set < 0 ? was : c[i].set, mock_compression_host, c[i].line);
        }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* ---- VARA commands real hosts send (BPQ32 VARA.c, Pat's vara transport) */

void test_cmd_cleantxbuffer(void)
{
    char cmd[] = "CLEANTXBUFFER";
    execute_control_command(cmd);

    /* no OK: the ARQ thread answers with VARA's line after the clear */
    TEST_ASSERT_EQUAL(0, tcp_write_call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CLEAN_TX_BUFFER, captured_cmd.type);
}

void test_cmd_cleantxbuffer_submit_fails(void)
{
    arq_submit_return = -1;
    char cmd[] = "CLEANTXBUFFER";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("CLEANTXBUFFER FAILED\r", (char *)last_tcp_write_buf, 21);
}

void test_tnc_send_cleantxbuffer(void)
{
    tnc_send_cleantxbuffer(true);
    TEST_ASSERT_EQUAL_STRING("CLEANTXBUFFER OK\r", last_queued_line);
    tnc_send_cleantxbuffer(false);
    TEST_ASSERT_EQUAL_STRING("CLEANTXBUFFER BUFFEREMPTY\r", last_queued_line);
}

void test_cmd_winlink_session(void)
{
    char cmd[] = "WINLINK SESSION";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_cwid_on_off(void)
{
    char on[] = "CWID ON";
    execute_control_command(on);
    assert_ok_response();

    tcp_write_call_count = 0;
    char off[] = "CWID OFF";
    execute_control_command(off);
    assert_ok_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* CWID ON and OFF reach the ARQ, which decides with [arq] station_id. */
void test_cmd_cwid_tells_the_arq(void)
{
    mock_cwid_host = -1;
    char on[] = "CWID ON";
    execute_control_command(on);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_cwid_host);

    tcp_write_call_count = 0;
    char off[] = "CWID OFF";
    execute_control_command(off);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(0, mock_cwid_host);
}

/* A bare CWID asks whether the ID will be sent: CWID ON or CWID OFF, never
 * OK (it was WRONG before #754). */
void test_cmd_bare_cwid_is_the_state(void)
{
    mock_station_id_on = true;
    char q[] = "CWID";
    execute_control_command(q);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING("CWID ON\r", (char *)last_tcp_write_buf);

    tcp_write_call_count = 0;
    mock_station_id_on = false;
    char q2[] = "CWID";
    execute_control_command(q2);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING("CWID OFF\r", (char *)last_tcp_write_buf);
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_cwid_bad_arg_is_wrong(void)
{
    char cmd[] = "CWID MAYBE";
    execute_control_command(cmd);

    assert_wrong_response();
}

/* Case-sensitive like every other command: "cwid on" was WRONG while
 * "CWID on" was OK. */
void test_cmd_cwid_lower_case_arg_is_ok(void)
{
    char cmd[] = "CWID on";
    execute_control_command(cmd);

    assert_ok_response();
}

/* ---- Callsigns that can go on the air (arith.c's alphabet) */

void test_callsign_encodable(void)
{
    /* Long names and any SSID pass. */
    static const char *good[] = {
        "A", "N0CALL", "kd0abc", "KD0ABCDE", "HERMES-GW-01", "N0CALL-20",
        "N0CALL-100", "PU2UIT-10", "ABCDEFGHIJKLMN",             /* 14 */
    };
    static const char *bad[] = {
        "", "N0CALL/P", "N0_CALL", "N0CALL!", "N0.CALL",
        "ABCDEFGHIJKLMNO",          /* 15: 11 coded bytes, a CALL has 10 */
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        TEST_ASSERT_TRUE_MESSAGE(callsign_encodable(good[i], CALL_FRAME_MAX_CALLSIGN), good[i]);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TEST_ASSERT_FALSE_MESSAGE(callsign_encodable(bad[i], CALL_FRAME_MAX_CALLSIGN), bad[i]);
    /* A CQ has 13 bytes for it: 15 characters fit, 16 do not. */
    TEST_ASSERT_TRUE(callsign_encodable("ABCDEFGHIJKLMNO", CQ_FRAME_MAX_CALLSIGN));
    TEST_ASSERT_FALSE(callsign_encodable("ABCDEFGHIJKLMNOP", CQ_FRAME_MAX_CALLSIGN));
}

/* A primary a CALL cannot carry is still taken: such a station can answer
 * calls (an ACCEPT carries only CRC16s), so refusing it would break a gateway
 * that works today.  Only the log warns. */
void test_cmd_mycall_uncodable_primary_still_ok(void)
{
    char cmd[] = "MYCALL N0CALL/P SEC1";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL(2, captured_cmd_count);
}

/* After a primary a CALL cannot carry, CONNECT is WRONG instead of OK with
 * nothing sent; a MYCALL with a good primary, sent right before the CONNECT,
 * makes it OK again. */
void test_cmd_connect_after_uncodable_mycall(void)
{
    char bad[] = "MYCALL ABCDEFGHIJKLMNO";        /* 15: a CALL holds 14 */
    execute_control_command(bad);
    assert_ok_response();

    tcp_write_call_count = 0;
    captured_cmd_count = 0;
    char c1[] = "CONNECT ABCDEFGHIJKLMNO K1ABC";
    execute_control_command(c1);
    assert_wrong_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);

    tcp_write_call_count = 0;
    char good[] = "MYCALL ABCDEFGHIJKLMN";        /* 14 */
    execute_control_command(good);
    assert_ok_response();

    tcp_write_call_count = 0;
    captured_cmd_count = 0;
    char c2[] = "CONNECT ABCDEFGHIJKLMN K1ABC";
    execute_control_command(c2);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
}

/* A MYCALL the ARQ layer refuses changes nothing, the flag included. */
void test_cmd_refused_mycall_keeps_connect_state(void)
{
    arq_submit_return = -1;
    char bad[] = "MYCALL N0CALL/P";
    execute_control_command(bad);
    assert_wrong_response();

    arq_submit_return = 0;
    tcp_write_call_count = 0;
    char c[] = "CONNECT A B";
    execute_control_command(c);
    assert_ok_response();
}

/* The line limits split_words enforces: 8 words, 15 characters a word. */
void test_split_words_limits(void)
{
    char w[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
    TEST_ASSERT_EQUAL_INT(0, split_words("", w));
    TEST_ASSERT_EQUAL_INT(2, split_words("  A\t B  ", w));
    TEST_ASSERT_EQUAL_STRING("B", w[1]);
    TEST_ASSERT_EQUAL_INT(8, split_words("1 2 3 4 5 6 7 8", w));
    TEST_ASSERT_EQUAL_INT(-1, split_words("1 2 3 4 5 6 7 8 9", w));
    TEST_ASSERT_EQUAL_INT(1, split_words("ABCDEFGHIJKLMNO", w));     /* 15 */
    TEST_ASSERT_EQUAL_INT(-1, split_words("ABCDEFGHIJKLMNOP", w));   /* 16 */
}

/* Secondaries go on the air only as a CRC16: no alphabet, unchanged. */
void test_cmd_mycall_secondary_any_characters(void)
{
    char cmd[] = "MYCALL TEST1 N0CALL/P";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(2, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_ADD_SECONDARY_CALLSIGN, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("N0CALL/P", captured_cmd.arg0);
}

void test_cmd_mycall_needs_a_word_boundary(void)
{
    char cmd[] = "MYCALLTEST1";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* A primary longer than 15 characters used to be cut to 15, which named a
 * different station; it is WRONG now. */
void test_cmd_mycall_over_15_is_wrong(void)
{
    char cmd[] = "MYCALL ABCDEFGHIJKLMNOP";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_connect_with_ssids(void)
{
    char cmd[] = "CONNECT KD0ABC-5 K7XYZ-R";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("KD0ABC-5", captured_cmd.arg0);
    TEST_ASSERT_EQUAL_STRING("K7XYZ-R", captured_cmd.arg1);
}

/* The digipeated form used to be answered OK and connected direct, the path
 * dropped.  Mercury has no relay: WRONG. */
void test_cmd_connect_via_is_wrong(void)
{
    char one[] = "CONNECT SRC1 DST1 VIA RLY1";
    execute_control_command(one);
    assert_wrong_response();

    tcp_write_call_count = 0;
    char two[] = "CONNECT SRC1 DST1 VIA RLY1 RLY2";
    execute_control_command(two);
    assert_wrong_response();

    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* Long names and any characters still connect: the CALL carries MYCALL's
 * primary, and the called station goes as a CRC16. */
void test_cmd_connect_long_and_unusual_calls(void)
{
    char cmd[] = "CONNECT HERMES-GW-01 N0CALL/P";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_STRING("HERMES-GW-01", captured_cmd.arg0);
    TEST_ASSERT_EQUAL_STRING("N0CALL/P", captured_cmd.arg1);
}

void test_cmd_connect_rejects_extra_words_and_long_calls(void)
{
    static const char *lines[] = {
        "CONNECT SRC1 DST1 JUNK",
        "CONNECT SRC1",
        "CONNECT",
        "CONNECT SRC1 ABCDEFGHIJKLMNOP",   /* 16: used to be cut to 15 */
        "CONNECTX SRC1 DST1",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* The bandwidth stays mandatory,
 * and what used to be ignored after it is now WRONG. */
void test_cmd_cqframe_rejects_malformed(void)
{
    static const char *lines[] = {
        "CQFRAME CALL1",
        "CQFRAME CALL1 2300 JUNK",
        "CQFRAME CALL1 2300x",
        "CQFRAME CALL1 1000",
        "CQFRAME N0CALL/P 2300",           /* cannot be coded into the CQ */
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* ---- GATEWAY and DRIVELEVEL */

/* GATEWAY is a no-op, with any argument or none. */
void test_cmd_gateway(void)
{
    static const char *lines[] = {
        "GATEWAY", "GATEWAY N0CALL", "GATEWAY ABCDEFGHIJKLMNOPQRSTUVWXYZ",
        "GATEWAY 1 2 3 4 5 6 7 8 9 10",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("OK\r", (char *)last_tcp_write_buf, 3, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* DRIVELEVEL sets the attenuation, rounded to a whole dB, without keying. */
void test_cmd_drivelevel(void)
{
    static const struct { const char *line; float db; } cases[] = {
        { "DRIVELEVEL -12", -12.0f }, { "DRIVELEVEL -9.5", -10.0f },
        { "DRIVELEVEL 0", 0.0f },     /* a full slider: the set levels, no more */
        { "DRIVELEVEL -30.4", -30.0f }, { "DRIVELEVEL 0.4", 0.0f },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", cases[i].line);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        assert_ok_response();
        TEST_ASSERT_EQUAL_FLOAT_MESSAGE(cases[i].db, mock_drive_db, cases[i].line);
    }
    /* attenuation on the tuning carrier, not its level: TUNE's stays */
    TEST_ASSERT_EQUAL_FLOAT(-15.0f, mock_tune_level_dbfs);
    TEST_ASSERT_EQUAL(0, mock_tune_start_calls);
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* Anything but one number from -30 to 0 is WRONG and changes nothing. */
void test_cmd_drivelevel_bad_is_wrong(void)
{
    static const char *lines[] = {
        "DRIVELEVEL", "DRIVELEVEL abc", "DRIVELEVEL 3", "DRIVELEVEL -31",
        "DRIVELEVEL nan", "DRIVELEVEL -inf", "DRIVELEVEL -5dB", "DRIVELEVEL - 7",
        "DRIVELEVEL -5 -6",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, mock_drive_calls);
    TEST_ASSERT_EQUAL(0, mock_tune_start_calls);
}

/* ---- Whole-word arguments: LISTEN, PUBLIC and CHAT used to decide on the
 * argument's second letter, and to take any line starting with their name */

void test_cmd_listen_decides_on_the_whole_word(void)
{
    static const char *lines[] = {
        "LISTEN NO",
        "LISTEN ONX",       /* was LISTEN ON ('N') */
        "LISTEN AN",        /* was LISTEN ON ('N') */
        "LISTEN OF",        /* was LISTEN OFF ('F') */
        "LISTEN ON OFF",
        "LISTEN",
        "LISTENING ON",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_public_off(void)
{
    char cmd[] = "PUBLIC OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_PUBLIC, captured_cmd.type);
    TEST_ASSERT_FALSE(captured_cmd.flag);
}

void test_cmd_public_bad_arg_is_wrong(void)
{
    static const char *lines[] = { "PUBLIC MAYBE", "PUBLIC", "PUBLIC ON ON", "PUBLICON" };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_chat_off_and_bad_arg(void)
{
    char off[] = "CHAT OFF";
    execute_control_command(off);
    assert_ok_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);

    tcp_write_call_count = 0;
    char bad[] = "CHAT MAYBE";
    execute_control_command(bad);
    assert_wrong_response();
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* ---- TUNE: the ATU tuning carrier (VARA syntax) ----
 * This command keys the transmitter with no protocol underneath it, so the
 * parser boundary is safety-relevant: a level must reach the modem verbatim,
 * a refusal must NOT be reported as success, and OFF must always stop. */

void test_cmd_tune_on(void)
{
    char cmd[] = "TUNE -15";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_tune_start_calls);
    TEST_ASSERT_EQUAL_FLOAT(-15.0f, mock_tune_start_dbfs);
}

void test_cmd_tune_on_fractional_level(void)
{
    char cmd[] = "TUNE -12.5";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(-12.5f, mock_tune_start_dbfs);
}

void test_cmd_tune_off(void)
{
    char cmd[] = "TUNE OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_tune_stop_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_tune_start_calls);
}

void test_cmd_tune_query_reports_level(void)
{
    mock_tune_level_dbfs = -15.0f;
    char cmd[] = "TUNE ?";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING("TUNE -15\r", (char *)last_tcp_write_buf);
    /* A query must not key anything. */
    TEST_ASSERT_EQUAL_INT(0, mock_tune_start_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_tune_stop_calls);
}

void test_cmd_tune_refusal_is_not_ok(void)
{
    /* modem_tune_start rejects out-of-range levels and refuses while a link
     * is up; the host must see WRONG, never OK. */
    mock_tune_start_rc = -2;
    char cmd[] = "TUNE -15";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(1, mock_tune_start_calls);
}

void test_cmd_tune_missing_argument(void)
{
    char cmd[] = "TUNE";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_tune_start_calls);
}

void test_cmd_tune_garbage_argument(void)
{
    char cmd[] = "TUNE loud";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_tune_start_calls);
}

/* MODE takes the same index space as -m.  Index 7 is DATAC15. */
void test_cmd_mode_sets_listen_mode(void)
{
    char cmd[] = "MODE 7";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_listen_mode_calls);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, mock_listen_mode_set);
}

void test_cmd_mode_index_out_of_range(void)
{
    /* Must be rejected by the parser without reaching the modem, or an
     * out-of-range index would read past freedv_modes[]. */
    char cmd[] = "MODE 99";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_listen_mode_calls);
}

void test_cmd_mode_negative_index(void)
{
    char cmd[] = "MODE -3";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_listen_mode_calls);
}

void test_cmd_mode_busy_is_not_ok(void)
{
    /* An ARQ session owns the payload mode: the host must see BUSY, never OK,
     * or it would believe a setting that was silently discarded. */
    mock_listen_mode_rc = MODEM_LISTEN_MODE_BUSY;
    char cmd[] = "MODE 7";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSY\r", (char *)last_tcp_write_buf, 5);
    TEST_ASSERT_EQUAL_INT(1, mock_listen_mode_calls);
}

void test_cmd_mode_unsupported_mode_is_wrong(void)
{
    /* Index 6 is FSK_LDPC: a valid -m startup mode but not runtime-switchable,
     * so the modem refuses it and the host must not see OK. */
    mock_listen_mode_rc = MODEM_LISTEN_MODE_BAD;
    char cmd[] = "MODE 6";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(1, mock_listen_mode_calls);
}

void test_cmd_mode_query_reports_index_and_name(void)
{
    /* The reply must round-trip: the reported index is a valid MODE argument. */
    mock_listen_mode_cur = FREEDV_MODE_QAM16C2;
    char cmd[] = "MODE";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("MODE 10 QAM16C2\r", (char *)last_tcp_write_buf, 16);
    TEST_ASSERT_EQUAL_INT(0, mock_listen_mode_calls);
}

/* BEACONMODE: the mode a client's station messages go on, DATAC16 (index 8)
 * by default.  Index 7 is DATAC15, 4 DATAC13 (no runtime decoder: refused). */
void test_cmd_beaconmode_sets_reports_and_refuses(void)
{
    char query[] = "BEACONMODE";
    execute_control_command(query);              /* DATAC16 until told otherwise */
    TEST_ASSERT_EQUAL_STRING_LEN("BEACONMODE 8 DATAC16\r", (char *)last_tcp_write_buf, 21);

    tcp_write_call_count = 0;
    char set[] = "BEACONMODE 7";
    execute_control_command(set);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, atomic_load(&bcast_beacon_mode));

    tcp_write_call_count = 0;
    char bad[] = "BEACONMODE 4";
    execute_control_command(bad);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, atomic_load(&bcast_beacon_mode));

    tcp_write_call_count = 0;
    char back[] = "BEACONMODE -1";
    execute_control_command(back);
    assert_ok_response();
    tcp_write_call_count = 0;
    execute_control_command(query);
    TEST_ASSERT_EQUAL_STRING_LEN("BEACONMODE -1 LISTEN\r", (char *)last_tcp_write_buf, 21);
    TEST_ASSERT_EQUAL_INT(0, mock_listen_mode_calls);    /* the listen mode is untouched */
}

/* ---- BUSYDETECT / BUSYRESEED: the busy detector's run-time switches ---- */

void test_cmd_busydetect_on_off_and_query(void)
{
    char on[] = "BUSYDETECT ON";
    execute_control_command(on);
    assert_ok_response();
    TEST_ASSERT_TRUE(mock_busy_detect);

    tcp_write_call_count = 0;
    char query[] = "BUSYDETECT";
    execute_control_command(query);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYDETECT ON\r", (char *)last_tcp_write_buf, 14);

    tcp_write_call_count = 0;
    char off[] = "BUSYDETECT off";
    execute_control_command(off);
    assert_ok_response();
    TEST_ASSERT_FALSE(mock_busy_detect);

    tcp_write_call_count = 0;
    execute_control_command(query);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYDETECT OFF\r", (char *)last_tcp_write_buf, 15);
    TEST_ASSERT_EQUAL_INT(2, mock_busy_detect_set_calls);   /* the queries set nothing */
    TEST_ASSERT_EQUAL_INT(0, mock_busy_reseed_set_calls);
}

void test_cmd_busyreseed_on_off_and_query(void)
{
    char on[] = "BUSYRESEED ON";
    execute_control_command(on);
    assert_ok_response();
    TEST_ASSERT_TRUE(mock_busy_reseed);

    tcp_write_call_count = 0;
    char query[] = "BUSYRESEED";
    execute_control_command(query);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYRESEED ON\r", (char *)last_tcp_write_buf, 14);

    tcp_write_call_count = 0;
    char off[] = "BUSYRESEED OFF";
    execute_control_command(off);
    assert_ok_response();
    TEST_ASSERT_FALSE(mock_busy_reseed);

    tcp_write_call_count = 0;
    execute_control_command(query);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYRESEED OFF\r", (char *)last_tcp_write_buf, 15);
    TEST_ASSERT_EQUAL_INT(2, mock_busy_reseed_set_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_busy_detect_set_calls);
}

/* A bad argument changes nothing, and the name must be a whole word:
 * "BUSYRESEEDON" is not "BUSYRESEED ON". */
void test_cmd_busy_switches_reject_bad_input(void)
{
    char bad[] = "BUSYDETECT MAYBE";
    execute_control_command(bad);
    assert_wrong_response();

    tcp_write_call_count = 0;
    char longer[] = "BUSYRESEEDON";
    execute_control_command(longer);
    assert_wrong_response();

    TEST_ASSERT_EQUAL_INT(0, mock_busy_detect_set_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_busy_reseed_set_calls);
}

/* ---- BUSYTHRESHOLD: the busy detector's threshold while running ---- */

void test_cmd_busythreshold_set_and_query(void)
{
    char query[] = "BUSYTHRESHOLD";
    execute_control_command(query);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYTHRESHOLD 10\r", (char *)last_tcp_write_buf, 17);

    tcp_write_call_count = 0;
    char set[] = "BUSYTHRESHOLD 14";
    execute_control_command(set);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(14.0f, mock_busy_threshold);

    tcp_write_call_count = 0;
    execute_control_command(query);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYTHRESHOLD 14\r", (char *)last_tcp_write_buf, 17);

    tcp_write_call_count = 0;
    char low[] = "BUSYTHRESHOLD 9";            /* the lowest over hysteresis 3 */
    execute_control_command(low);
    assert_ok_response();
    tcp_write_call_count = 0;
    char high[] = "BUSYTHRESHOLD 40";          /* the ini's top end */
    execute_control_command(high);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(40.0f, mock_busy_threshold);
    TEST_ASSERT_EQUAL_INT(3, mock_busy_threshold_set_calls);   /* the queries set nothing */
}

/* Out of the ini's range, not a whole number, extra words, or the name run
 * into its argument: WRONG, and the threshold stays. */
void test_cmd_busythreshold_rejects_bad_input(void)
{
    static const char *bad[] = {
        "BUSYTHRESHOLD 2", "BUSYTHRESHOLD 41", "BUSYTHRESHOLD -5",
        "BUSYTHRESHOLD 12.5", "BUSYTHRESHOLD 12dB", "BUSYTHRESHOLD HIGH",
        "BUSYTHRESHOLD 12 14", "BUSYTHRESHOLD12",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", bad[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        assert_wrong_response();
    }
    TEST_ASSERT_EQUAL_INT(0, mock_busy_threshold_set_calls);
    TEST_ASSERT_EQUAL_FLOAT(10.0f, mock_busy_threshold);
}

/* BUSYHYSTERESIS, BUSYHANG and BUSYDEBOUNCE: the same, each in its ini
 * range, and each leaves the other settings alone. */
void test_cmd_busy_timing_and_hysteresis_set_and_query(void)
{
    char hq[] = "BUSYHYSTERESIS";
    execute_control_command(hq);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYHYSTERESIS 3\r", (char *)last_tcp_write_buf, 17);

    tcp_write_call_count = 0;
    char hset[] = "BUSYHYSTERESIS 0";          /* 0 is in the ini's range */
    execute_control_command(hset);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, mock_busy_hysteresis);
    tcp_write_call_count = 0;
    char hmax[] = "BUSYHYSTERESIS 4";          /* the most over threshold 10 */
    execute_control_command(hmax);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(4.0f, mock_busy_hysteresis);

    tcp_write_call_count = 0;
    char gq[] = "BUSYHANG";
    execute_control_command(gq);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYHANG 1500\r", (char *)last_tcp_write_buf, 14);
    tcp_write_call_count = 0;
    char gset[] = "BUSYHANG 10000";
    execute_control_command(gset);
    assert_ok_response();
    TEST_ASSERT_EQUAL_UINT32(10000, mock_busy_hang);
    tcp_write_call_count = 0;
    execute_control_command(gq);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYHANG 10000\r", (char *)last_tcp_write_buf, 15);

    tcp_write_call_count = 0;
    char dq[] = "BUSYDEBOUNCE";
    execute_control_command(dq);
    TEST_ASSERT_EQUAL_STRING_LEN("BUSYDEBOUNCE 300\r", (char *)last_tcp_write_buf, 17);
    tcp_write_call_count = 0;
    char dset[] = "BUSYDEBOUNCE 5000";
    execute_control_command(dset);
    assert_ok_response();
    TEST_ASSERT_EQUAL_UINT32(5000, mock_busy_debounce);
    TEST_ASSERT_EQUAL_UINT32(10000, mock_busy_hang);           /* the hang stays */

    TEST_ASSERT_EQUAL_INT(4, mock_busy_hyst_hang_set_calls);   /* the queries set nothing */
    TEST_ASSERT_EQUAL_INT(0, mock_busy_threshold_set_calls);
}

void test_cmd_busy_timing_and_hysteresis_reject_bad_input(void)
{
    static const char *bad[] = {
        "BUSYHYSTERESIS 21", "BUSYHYSTERESIS -1", "BUSYHYSTERESIS 1.5",
        "BUSYHANG 10001", "BUSYHANG -1", "BUSYHANG 1500ms", "BUSYHANG 1 2",
        "BUSYHANG1500", "BUSYDEBOUNCE 5001", "BUSYDEBOUNCE -1", "BUSYDEBOUNCE 0.3",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", bad[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        assert_wrong_response();
    }
    TEST_ASSERT_EQUAL_INT(0, mock_busy_hyst_hang_set_calls);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, mock_busy_hysteresis);
    TEST_ASSERT_EQUAL_UINT32(1500, mock_busy_hang);
    TEST_ASSERT_EQUAL_UINT32(300, mock_busy_debounce);
}

/* BUSYTHRESHOLD and BUSYHYSTERESIS also keep the release level (threshold
 * less hysteresis) at CFG_BUSY_RELEASE_DB_MIN or more: under it, plain noise
 * can hold BUSY for good.  Each is checked against the other's current value,
 * so the order matters: lower the hysteresis before the threshold, raise the
 * threshold before the hysteresis. */
void test_cmd_busy_pair_keeps_the_release_level(void)
{
    static const char *refused[] = {
        "BUSYTHRESHOLD 8",      /* 8 - 3 = 5 dB */
        "BUSYTHRESHOLD 3",      /* in the ini's range, 0 dB */
        "BUSYHYSTERESIS 5",     /* 10 - 5 = 5 dB */
        "BUSYHYSTERESIS 20",    /* in the ini's range, -10 dB */
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", refused[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        assert_wrong_response();
    }
    TEST_ASSERT_EQUAL_INT(0, mock_busy_threshold_set_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_busy_hyst_hang_set_calls);
    TEST_ASSERT_EQUAL_FLOAT(10.0f, mock_busy_threshold);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, mock_busy_hysteresis);

    /* Down to 8 / 2: the hysteresis first. */
    char h2[] = "BUSYHYSTERESIS 2";
    char t8[] = "BUSYTHRESHOLD 8";
    tcp_write_call_count = 0;
    execute_control_command(h2);
    assert_ok_response();
    tcp_write_call_count = 0;
    execute_control_command(t8);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(8.0f, mock_busy_threshold);
    TEST_ASSERT_EQUAL_FLOAT(2.0f, mock_busy_hysteresis);

    /* Up to 30 / 20: the threshold first. */
    char t30[] = "BUSYTHRESHOLD 30";
    char h20[] = "BUSYHYSTERESIS 20";
    tcp_write_call_count = 0;
    execute_control_command(t30);
    assert_ok_response();
    tcp_write_call_count = 0;
    execute_control_command(h20);
    assert_ok_response();
    TEST_ASSERT_EQUAL_FLOAT(30.0f, mock_busy_threshold);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, mock_busy_hysteresis);
}

/* ---- MONITOR: the passive all-modes decoder (VARA-monitor style) ---- */

void test_cmd_monitor_on(void)
{
    char cmd[] = "MONITOR ON";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_monitor_set_calls);
    TEST_ASSERT_TRUE(mock_monitor_enabled);
}

void test_cmd_monitor_off(void)
{
    mock_monitor_enabled = true;
    char cmd[] = "MONITOR OFF";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_monitor_set_calls);
    TEST_ASSERT_FALSE(mock_monitor_enabled);
}

void test_cmd_monitor_query_reports_on(void)
{
    mock_monitor_enabled = true;
    char cmd[] = "MONITOR";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("MONITOR ON\r", (char *)last_tcp_write_buf, 11);
    TEST_ASSERT_EQUAL_INT(0, mock_monitor_set_calls);
}

void test_cmd_monitor_query_reports_off(void)
{
    mock_monitor_enabled = false;
    char cmd[] = "MONITOR";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("MONITOR OFF\r", (char *)last_tcp_write_buf, 12);
    TEST_ASSERT_EQUAL_INT(0, mock_monitor_set_calls);
}

void test_cmd_monitor_invalid_argument(void)
{
    char cmd[] = "MONITOR MAYBE";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_monitor_set_calls);
}

/* The argument must be the whole word, case-insensitive: its second letter
 * must not decide ("MONITOR XN" must not turn the monitor on). */
void test_cmd_monitor_second_letter_is_not_enough(void)
{
    char cmd[] = "MONITOR XN";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_monitor_set_calls);
}

void test_cmd_monitor_on_is_case_insensitive(void)
{
    char cmd[] = "MONITOR on";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_monitor_set_calls);
    TEST_ASSERT_TRUE(mock_monitor_enabled);
}

void test_cmd_monitor_off_is_case_insensitive(void)
{
    mock_monitor_enabled = true;
    char cmd[] = "MONITOR oFf";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(1, mock_monitor_set_calls);
    TEST_ASSERT_FALSE(mock_monitor_enabled);
}

/* A command whose name merely starts with "MONITOR" must not match. */
void test_cmd_monitor_prefix_is_not_matched(void)
{
    char cmd[] = "MONITORING";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, mock_monitor_set_calls);
}

void test_cmd_chat_on(void)
{
    char cmd[] = "CHAT ON";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_ON, captured_cmd.type);
}

void test_cmd_bw500(void)
{
    char cmd[] = "BW500";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_BANDWIDTH, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(500, captured_cmd.value);
}

void test_cmd_bw2300(void)
{
    char cmd[] = "BW2300";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_BANDWIDTH, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(2300, captured_cmd.value);
}

void test_cmd_bw_invalid(void)
{
    char cmd[] = "BW1234";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_cmd_retries(void)
{
    char cmd[] = "RETRIES 10";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_RETRY, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(10, captured_cmd.value);
}

/* BPQ32 passes a port's init lines verbatim: "RETRIES=20" must work too. */
void test_cmd_retries_with_equals(void)
{
    char cmd[] = "RETRIES=20";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_RETRY, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(20, captured_cmd.value);
}

void test_cmd_retries_with_spaced_equals(void)
{
    char cmd[] = "RETRIES = 7";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(7, captured_cmd.value);
}

void test_cmd_retries_not_a_number(void)
{
    char cmd[] = "RETRIES=abc";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
}

void test_cmd_retries_trailing_junk(void)
{
    char cmd[] = "RETRIES 10x";
    execute_control_command(cmd);

    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
}

void test_cmd_callint_with_equals(void)
{
    char cmd[] = "CALLINT=12";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_CALLINT, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(12, captured_cmd.value);
}

void test_cmd_connect(void)
{
    char cmd[] = "CONNECT SRC1 DST1";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("SRC1", captured_cmd.arg0);
    TEST_ASSERT_EQUAL_STRING("DST1", captured_cmd.arg1);
}

void test_connect_on_a_live_link_is_wrong_even_for_the_same_peer(void)
{
    strcpy(arq_conn.src_addr, "SRC1");
    strcpy(arq_conn.dst_addr, "DST1");
    mock_link_connected = true;
    tnc_send_connected();

    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);

    tcp_write_call_count = 0;
    char same[] = "CONNECT SRC1 DST1";
    execute_control_command(same);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
    TEST_ASSERT_EQUAL_STRING("DST1", arq_conn.dst_addr);
}

void test_connect_while_the_session_lock_is_busy_uses_the_host_notice(void)
{
    tnc_send_connected();
    mock_link_busy = true;
    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
}

void test_connect_after_a_failed_disconnect_still_sees_the_live_link(void)
{
    mock_link_connected = true;
    tnc_send_connected();
    tnc_set_absorb_idle_disconnect_s(240);
    arq_submit_return = -1;
    char end[] = "DISCONNECT";
    execute_control_command(end);
    tnc_set_absorb_idle_disconnect_s(0);
    assert_wrong_response();

    arq_submit_return = 0;
    tcp_write_call_count = 0;
    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(1, captured_cmd_count);
}

void test_connect_behind_an_accepted_end_can_redial_before_the_notice(void)
{
    for (int aborting = 0; aborting <= 1; aborting++) {
        mock_link_connected = true;
        tnc_send_connected();
        tcp_write_call_count = 0;
        char end[] = "DISCONNECT", abort_cmd[] = "ABORT";
        execute_control_command(aborting ? abort_cmd : end);
        assert_ok_response();

        tcp_write_call_count = 0;
        char other[] = "CONNECT SRC1 OTHER";
        execute_control_command(other);
        assert_ok_response();
        TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
        TEST_ASSERT_EQUAL_STRING("OTHER", captured_cmd.arg1);
    }
}

void test_connect_during_the_reply_to_a_peer_disconnect_can_redial(void)
{
    tnc_send_connected();
    mock_link_connected = false;  /* already closing, notice after our reply */
    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
}

/* The control client going away also starts a drain. A replacement
 * can call before the session worker or the end notice catches up. */
static void dial_after_client_left(bool local, bool accepted)
{
    mock_link_connected = true;
    tnc_send_connected();
    arq_submit_return = accepted ? 0 : -1;
    if (local) {
        atomic_store(&host_holds_tnc, true);
        tnc_host_release();
    } else {
        int pair[2], data = -1;
        TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        close_ctl_client(&pair[0], &data, true);
        close(pair[1]);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CLIENT_DISCONNECT, captured_cmd.type);

    arq_submit_return = 0;
    tcp_write_call_count = 0;
    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    if (accepted) {
        assert_ok_response();
        TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
    } else {
        assert_wrong_response();
        TEST_ASSERT_EQUAL_INT(1, captured_cmd_count);
    }
}

void test_redial_after_tcp_client_left(void) { dial_after_client_left(false, true); }
void test_redial_after_host_release(void) { dial_after_client_left(true, true); }
void test_no_redial_after_failed_client_disconnect(void) { dial_after_client_left(false, false); }

void test_no_redial_after_an_absorbed_disconnect(void)
{
    mock_link_connected = true;
    tnc_send_connected();
    tnc_set_absorb_idle_disconnect_s(240);
    atomic_store(&tnc_host_data_held, true);
    char end[] = "DISCONNECT";
    execute_control_command(end);
    atomic_store(&tnc_host_data_held, false);
    tnc_set_absorb_idle_disconnect_s(0);
    assert_ok_response();

    tcp_write_call_count = 0;
    char other[] = "CONNECT SRC1 OTHER";
    execute_control_command(other);
    assert_wrong_response();
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
}

void test_cmd_disconnect(void)
{
    char cmd[] = "DISCONNECT";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_DISCONNECT, captured_cmd.type);
}

void test_cmd_cqframe(void)
{
    char cmd[] = "CQFRAME CALL1 2300";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SEND_CQ, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("CALL1", captured_cmd.arg0);
    TEST_ASSERT_EQUAL_INT(2300, captured_cmd.value);
}

void test_cmd_p2p(void)
{
    char cmd[] = "P2P";
    execute_control_command(cmd);

    assert_ok_response();
}

/* Pat sends P2P SESSION before a peer-to-peer CONNECT, without reading the
 * answer: it is OK, as P2P alone is.  Any other word is WRONG. */
void test_cmd_p2p_session(void)
{
    char cmd[] = "P2P SESSION";
    execute_control_command(cmd);
    assert_ok_response();

    tcp_write_call_count = 0;
    char other[] = "P2P NOW";
    execute_control_command(other);
    assert_wrong_response();
}

/* A command name needs a word boundary after it, for the rest of the parser
 * too: these used to be read as their head command ("ABORTX" aborted a live
 * session). */
void test_cmd_word_boundary_for_the_rest(void)
{
    static const char *lines[] = {
        "ABORTX", "ABORT SESSION", "DISCONNECTX", "DISCONNECT NOW",
        "VERSIONX", "VERSION 1", "BUFFERX", "BUFFER NOW", "SNX", "BITRATEX",
        "P2PX", "COMPRESSIONX", "IGNOREKISSDCDX", "BUSYDETECTX", "TUNEX",
        "MODEX", "BEACONMODEX", "BWF", "CALLINTX", "RETRIESX",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

/* Words after a valid argument used to be ignored by positional sscanf. */
void test_cmd_extra_words_after_a_valid_command(void)
{
    static const char *lines[] = {
        "MONITOR ON junk", "TUNE OFF junk", "TUNE -5x", "BW500x",
        "MODE 7 junk", "BEACONMODE 8 junk", "BUSYDETECT ON junk",
        "BUSYRESEED OFF junk", "LISTEN OFF junk", "PUBLIC ON junk",
        "CHAT OFF junk", "CWID ON junk",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s", lines[i]);
        tcp_write_call_count = 0;
        execute_control_command(cmd);
        TEST_ASSERT_EQUAL_MESSAGE(1, tcp_write_call_count, lines[i]);
        TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("WRONG\r", (char *)last_tcp_write_buf, 6, lines[i]);
    }
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
    TEST_ASSERT_EQUAL(0, mock_tune_start_calls);
    TEST_ASSERT_EQUAL(0, mock_tune_stop_calls);
}

void test_cmd_unknown(void)
{
    char cmd[] = "FOOBAR";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_cmd_submit_failure(void)
{
    arq_submit_return = -1;
    char cmd[] = "DISCONNECT";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_process_control_bytes_multiline(void)
{
    char line_buf[TCP_BLOCK_SIZE + 1] = {0};
    int line_len = 0;

    const uint8_t data[] = "MYCALL A\rP2P\r";
    process_control_bytes(line_buf, &line_len, data, (ssize_t)(sizeof(data) - 1));

    TEST_ASSERT_EQUAL(1, captured_cmd_count);
    TEST_ASSERT_EQUAL(2, tcp_write_call_count);
}

/* A host that ends its lines with CR LF: every command runs, the LF is not
 * the start of the next one (KG9NI 2026-12-06: "\nLISTEN ON" was WRONG). */
void test_process_control_bytes_crlf(void)
{
    char line_buf[TCP_BLOCK_SIZE + 1] = {0};
    int line_len = 0;

    const uint8_t first[] = "LISTEN ON\r\n";
    process_control_bytes(line_buf, &line_len, first, (ssize_t)(sizeof(first) - 1));
    TEST_ASSERT_EQUAL(1, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_ON, captured_cmd.type);
    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("OK\r", (char *)last_tcp_write_buf, 3);

    const uint8_t second[] = "LISTEN OFF\r\n";
    process_control_bytes(line_buf, &line_len, second, (ssize_t)(sizeof(second) - 1));
    TEST_ASSERT_EQUAL(2, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
    TEST_ASSERT_EQUAL(2, tcp_write_call_count);
    TEST_ASSERT_EQUAL_STRING_LEN("OK\r", (char *)last_tcp_write_buf, 3);
}

/* CR and LF split across reads, and LF alone as the line end. */
void test_process_control_bytes_crlf_split_and_lf_only(void)
{
    char line_buf[TCP_BLOCK_SIZE + 1] = {0};
    int line_len = 0;

    const uint8_t a[] = "LISTEN ON\r";
    const uint8_t b[] = "\nLISTEN OFF\n";
    process_control_bytes(line_buf, &line_len, a, (ssize_t)(sizeof(a) - 1));
    process_control_bytes(line_buf, &line_len, b, (ssize_t)(sizeof(b) - 1));

    TEST_ASSERT_EQUAL(2, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
    TEST_ASSERT_EQUAL(2, tcp_write_call_count);
    TEST_ASSERT_EQUAL(0, line_len);
}

/* The TNC listeners honour bind_address: the loopback only, every interface by default, and
 * nothing at all for an address that does not parse (a typo must not open the port wider). */
static in_addr_t listener_address(int fd)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);
    TEST_ASSERT_EQUAL_INT(0, getsockname(fd, (struct sockaddr *)&sa, &len));
    return sa.sin_addr.s_addr;
}

void test_listener_binds_to_the_configured_address(void)
{
    int fd;

    tnc_set_bind_address("127.0.0.1");
    fd = open_listener_socket(0, CTL_TCP_PORT, "tcp-ctl");
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_UINT32(htonl(INADDR_LOOPBACK), listener_address(fd));
    SOCK_CLOSE(fd);

    tnc_set_bind_address("");
    fd = open_listener_socket(0, CTL_TCP_PORT, "tcp-ctl");
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_UINT32(htonl(INADDR_ANY), listener_address(fd));
    SOCK_CLOSE(fd);

    tnc_set_bind_address("not-an-address");
    TEST_ASSERT_TRUE(open_listener_socket(0, CTL_TCP_PORT, "tcp-ctl") < 0);
    tnc_set_bind_address("127.0.0.1 ");
    TEST_ASSERT_TRUE(open_listener_socket(0, CTL_TCP_PORT, "tcp-ctl") < 0);

    tnc_set_bind_address(NULL);
}

/* A line past TCP_BLOCK_SIZE is dropped whole: its tail is not a command of its own, so
 * "<128 filler>LISTEN ON" does not listen, and the next line runs as usual. */
void test_process_control_bytes_overlong_line_is_dropped_whole(void)
{
    char line_buf[TCP_BLOCK_SIZE + 1] = {0};
    int line_len = 0;
    uint8_t data[TCP_BLOCK_SIZE + 64];
    memset(data, 'X', TCP_BLOCK_SIZE + 8);
    memcpy(data + TCP_BLOCK_SIZE + 8, "LISTEN ON\r", 10);
    process_control_bytes(line_buf, &line_len, data, TCP_BLOCK_SIZE + 8 + 10);
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
    TEST_ASSERT_EQUAL(0, tcp_write_call_count);

    /* the next line runs as usual */
    const uint8_t next[] = "LISTEN OFF\r";
    process_control_bytes(line_buf, &line_len, next, (ssize_t)(sizeof(next) - 1));
    TEST_ASSERT_EQUAL(1, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_OFF, captured_cmd.type);
}

/* Empty lines are no commands: no reply, no WRONG. */
void test_process_control_bytes_empty_lines_ignored(void)
{
    char line_buf[TCP_BLOCK_SIZE + 1] = {0};
    int line_len = 0;

    const uint8_t data[] = "\r\n\r\r\n\n";
    process_control_bytes(line_buf, &line_len, data, (ssize_t)(sizeof(data) - 1));

    TEST_ASSERT_EQUAL(0, captured_cmd_count);
    TEST_ASSERT_EQUAL(0, tcp_write_call_count);
}

/* ---- Status emitter tests ---- */

void test_tnc_send_disconnected(void)
{
    tnc_send_disconnected();
    TEST_ASSERT_EQUAL_STRING("DISCONNECTED\r", last_queued_line);
}

void test_tnc_send_pending(void)
{
    tnc_send_pending();
    TEST_ASSERT_EQUAL_STRING("PENDING\r", last_queued_line);
}

void test_tnc_send_cancelpending(void)
{
    tnc_send_cancelpending();
    TEST_ASSERT_EQUAL_STRING("CANCELPENDING\r", last_queued_line);
}

void test_tnc_send_buffer(void)
{
    tnc_send_buffer(1234);
    TEST_ASSERT_EQUAL_STRING("BUFFER 1234\r", last_queued_line);
}

/* A BUFFER query is answered every time, also when the count is the one the
 * last BUFFER line said; the unsolicited report still does not repeat it
 * (#584). */
void test_cmd_buffer_query_always_answers(void)
{
    char q1[] = "BUFFER", q2[] = "BUFFER";
    execute_control_command(q1);
    execute_control_command(q2);
    TEST_ASSERT_EQUAL_INT(2, queued_line_count);
    TEST_ASSERT_EQUAL_STRING("BUFFER 0\r", queued_lines[0]);
    TEST_ASSERT_EQUAL_STRING("BUFFER 0\r", queued_lines[1]);
    tnc_send_buffer(0);                  /* a report of the same count */
    TEST_ASSERT_EQUAL_INT(2, queued_line_count);
}

/* A VARA client gives up when no BUFFER comes for a minute while its data
 * waits (Pat: "write: buffer timeout"), and a carousel block's bytes are
 * confirmed only when the whole block is through: in a session, with bytes
 * to confirm and no BUFFER line for 50 s, the count is said again; otherwise
 * BUFFER goes only when it changes (#397). */
void test_tnc_buffer_report_repeats_unchanged_backlog(void)
{
    TEST_ASSERT_TRUE(tnc_buffer_report_due(1322, -1, true, 1000, 0));          /* first */
    TEST_ASSERT_TRUE(tnc_buffer_report_due(800, 1322, true, 1000, 900));       /* changed */
    TEST_ASSERT_FALSE(tnc_buffer_report_due(1322, 1322, true, 50899, 900));    /* 49.999 s */
    TEST_ASSERT_TRUE(tnc_buffer_report_due(1322, 1322, true, 50900, 900));     /* 50 s */
    TEST_ASSERT_FALSE(tnc_buffer_report_due(1322, 1322, false, 90000, 900));   /* no session */
    TEST_ASSERT_FALSE(tnc_buffer_report_due(0, 0, true, 90000, 900));          /* empty */
}

/* BPQ32 ends a CMS session after about 130 s with no data and no BUFFER above
 * 0, also while an upload is only stalled (#392): the pulse goes while the
 * peer's data is on its way, and in no other case. */
void test_tnc_buffer_pulse_only_for_a_stalled_inbound(void)
{
    TEST_ASSERT_FALSE(tnc_buffer_pulse_due(0, true, true, 50899, 900));        /* 49.999 s */
    TEST_ASSERT_TRUE(tnc_buffer_pulse_due(0, true, true, 50900, 900));         /* 50 s */
    TEST_ASSERT_FALSE(tnc_buffer_pulse_due(0, true, false, 90000, 900));       /* nothing arriving */
    TEST_ASSERT_FALSE(tnc_buffer_pulse_due(0, false, true, 90000, 900));       /* no session */
    TEST_ASSERT_FALSE(tnc_buffer_pulse_due(5, true, true, 90000, 900));        /* BUFFER already above 0 */
    TEST_ASSERT_FALSE(tnc_buffer_pulse_due(0, true, true, 800, 900));          /* traffic just now */
}

/* Winlink Express's P2P inactivity DISCONNECT, 300 s after each write of
 * the host's, with the modem still sending it or the answer not yet back
 * (#392, PR #581): absorbed when switched on, in a session, with the host
 * idle that long or its data held back, as often as it comes, unless
 * another DISCONNECT came in the last 60 s or one has gone through. */
void test_tnc_absorb_disconnect_due(void)
{
    const uint64_t last = 1000;
    tnc_absorb_state_t base = { .idle_ms = 240000, .session_up = true, .last_data_rx_ms = last };
    tnc_absorb_state_t s;
#define AT(ms) (s = base, s.now_ms = (ms), &s)
    TEST_ASSERT_TRUE(tnc_absorb_disconnect_due(AT(last + 300000)));
    TEST_ASSERT_TRUE(tnc_absorb_disconnect_due(AT(last + 240000)));       /* 240 s */
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(AT(last + 239999)));      /* host just wrote */
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(AT(last + 4100)));        /* a real end */
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(AT(last - 1)));           /* clock behind */
    (void)AT(last + 300000); s.idle_ms = 0;
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(&s));                     /* off */
    (void)AT(last + 300000); s.session_up = false;
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(&s));                     /* no session */

    /* the timer's next, 300 s after the one absorbed: absorbed too */
    base.last_disconnect_ms = last + 300000;
    TEST_ASSERT_TRUE(tnc_absorb_disconnect_due(AT(last + 600000)));
    /* said again within 60 s: meant, goes through */
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(AT(last + 308000)));
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(AT(last + 359999)));
    TEST_ASSERT_TRUE(tnc_absorb_disconnect_due(AT(last + 360000)));
    base.last_disconnect_ms = 0;

    /* one has gone through (its drain under way): none absorbed after it */
    (void)AT(last + 600000); s.disconnect_passed = true;
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(&s));

    /* a piece of the host's data held back from a full ARQ queue (#590):
     * its timer runs from its write, ours from our read -- absorbed however
     * recent our last read */
    (void)AT(last + 4100); s.host_data_held = true;
    TEST_ASSERT_TRUE(tnc_absorb_disconnect_due(&s));
    /* ...but said again within 60 s still goes through */
    (void)AT(last + 4100); s.host_data_held = true; s.last_disconnect_ms = last + 1000;
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(&s));
    (void)AT(last + 4100); s.host_data_held = true; s.session_up = false;
    TEST_ASSERT_FALSE(tnc_absorb_disconnect_due(&s));
#undef AT
}

/* Switched on but no session up: the DISCONNECT goes to the ARQ. */
void test_cmd_disconnect_not_absorbed_without_session(void)
{
    tnc_set_absorb_idle_disconnect_s(240);
    memset(&mock_snapshot, 0, sizeof(mock_snapshot));
    memset(&captured_cmd, 0, sizeof(captured_cmd));
    char cmd[] = "DISCONNECT";
    execute_control_command(cmd);
    tnc_set_absorb_idle_disconnect_s(0);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_DISCONNECT, captured_cmd.type);
}

/* In a session, a DISCONNECT seconds after the host was last active (here
 * the CONNECTED itself) is the host's real end: it goes to the ARQ. */
void test_cmd_disconnect_not_absorbed_right_after_connected(void)
{
    tnc_set_absorb_idle_disconnect_s(240);
    tnc_send_connected();
    memset(&captured_cmd, 0, sizeof(captured_cmd));
    char cmd[] = "DISCONNECT";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_DISCONNECT, captured_cmd.type);
    tnc_send_disconnected();
    tnc_set_absorb_idle_disconnect_s(0);
}

void test_tnc_send_sn(void)
{
    tnc_send_sn(5.5f);
    TEST_ASSERT_EQUAL_STRING("SN 5.5\r", last_queued_line);
}

void test_tnc_send_bitrate(void)
{
    tnc_send_bitrate(2, 600);
    TEST_ASSERT_EQUAL_STRING("BITRATE (2) 600 BPS\r", last_queued_line);
}

void test_tnc_send_connected(void)
{
    strncpy(arq_conn.src_addr, "SRC1", CALLSIGN_MAX_SIZE);
    strncpy(arq_conn.dst_addr, "DST1", CALLSIGN_MAX_SIZE);
    mock_bandwidth_hz = 2300;

    tnc_send_connected();
    TEST_ASSERT_EQUAL_STRING("CONNECTED SRC1 DST1 2300\r", last_queued_line);
}

void test_tnc_send_cqframe(void)
{
    tnc_send_cqframe("CALL1", 500);
    TEST_ASSERT_EQUAL_STRING("CQFRAME CALL1 500\r", last_queued_line);
}

void test_tnc_send_registered(void)
{
    tnc_send_registered("TESTA");
    TEST_ASSERT_EQUAL_STRING("REGISTERED TESTA\r", last_queued_line);
}

void test_tnc_send_monitor(void)
{
    tnc_send_monitor("DATAC17", "DATA", "SID=1 SEQ=5 ACK=4 LEN=1180", 12.3f);
    TEST_ASSERT_EQUAL_STRING("MONITOR DATAC17 DATA SID=1 SEQ=5 ACK=4 LEN=1180 SNR=12.3\r",
                             last_queued_line);
}

/* A busy band brings MONITOR lines by the dozen: every one is queued, and so
 * is the host's state line after them -- the control queue drops nothing. */
void test_tnc_send_monitor_never_drops_a_line(void)
{
    for (int i = 0; i < 300; i++)                 /* the old channel held 256 */
        tnc_send_monitor("DATAC17", "DATA", "SID=1", 10.0f);
    tnc_send_busy(true);
    TEST_ASSERT_EQUAL_INT(301, queued_total);
    TEST_ASSERT_EQUAL_STRING("BUSY ON\r", last_queued_line);
}

/* ---- VARA compatibility command tests ---- */

void test_cmd_abort(void)
{
    char cmd[] = "ABORT";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_ABORT, captured_cmd.type);
}

void test_cmd_abort_submit_failure(void)
{
    arq_submit_return = -1;
    char cmd[] = "ABORT";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_cmd_version(void)
{
    char cmd[] = "VERSION";
    execute_control_command(cmd);

    TEST_ASSERT_EQUAL(1, tcp_write_call_count);
    /* VarAC's line first and unchanged; then the one Pat waits for: a line
     * starting with "VERSION" (or WRONG), without which its start-up hangs
     * (#627, #591).  That second line names Mercury, so a host such as
     * RFMail can tell it from VARA (#721), and keeps "v4.9.0" as its fourth
     * word: VarAC reads that as VARA's version and refuses below 4.8.8. */
    TEST_ASSERT_EQUAL_STRING("VARA version 4.9.0 registered\r"
                             "VERSION MERCURY HF v4.9.0 (Mercury v"
                             MERCURY_VERSION ")\r",
                             (char *)last_tcp_write_buf);
    TEST_ASSERT_EQUAL_INT(0, strncmp((char *)last_tcp_write_buf,
                                     "VARA version 4.9.0 registered\r", 30));
    /* VERSION must not submit any ARQ command */
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_ignorekissdcd(void)
{
    char cmd[] = "IGNOREKISSDCD ON";
    execute_control_command(cmd);

    assert_ok_response();
    /* Must not submit any ARQ command */
    TEST_ASSERT_EQUAL(0, captured_cmd_count);
}

void test_cmd_listen_cq(void)
{
    char cmd[] = "LISTEN CQ";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_LISTEN_ON, captured_cmd.type);
}

/* ---- CALLINT command tests ---- */

void test_cmd_callint_valid(void)
{
    char cmd[] = "CALLINT 5";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_CALLINT, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(5, captured_cmd.value);
}

void test_cmd_callint_zero(void)
{
    char cmd[] = "CALLINT 0";
    execute_control_command(cmd);

    assert_ok_response();
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_SET_CALLINT, captured_cmd.type);
    TEST_ASSERT_EQUAL_INT(0, captured_cmd.value);
}

void test_cmd_callint_no_arg(void)
{
    char cmd[] = "CALLINT";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_cmd_callint_nonnumeric(void)
{
    char cmd[] = "CALLINT abc";
    execute_control_command(cmd);

    assert_wrong_response();
}

void test_cmd_callint_negative(void)
{
    char cmd[] = "CALLINT -1";
    execute_control_command(cmd);

    assert_wrong_response();
}

/* ---- Broadcast framing helper tests ---- */

/* Expected Mercury header byte for PACKET_TYPE_BROADCAST_DATA (0x04), ext=0:
 *   (0x04 << 5) | 0 = 0x80 */
#define BCAST_HDR_BYTE 0x80

/* Length-prefixed broadcast framing (mirrors tcp_interfaces.c). VARA frames now
 * carry a 2-byte length after the header, flagged with ext bit 0x01, so the
 * header byte becomes 0x80 | 0x01 = 0x81. */
#define BCAST_LEN_SIZE       2
#define BCAST_EXT_LEN_PREFIX 0x01
#define BCAST_EXT_KISS_STD   0x02
#define BCAST_EXT_KISS_DATA  0x04
#define BCAST_HDR_BYTE_LEN   (BCAST_HDR_BYTE | BCAST_EXT_LEN_PREFIX)
#define BCAST_HDR_BYTE_STD   (BCAST_HDR_BYTE | BCAST_EXT_LEN_PREFIX | BCAST_EXT_KISS_STD)
#define BCAST_HDR_BYTE_DATA  (BCAST_HDR_BYTE | BCAST_EXT_LEN_PREFIX | BCAST_EXT_KISS_DATA)
/* A RAW hermes-broadcast header: broadcast packet type with a ZERO extension,
 * which is what hermes_write_frame_header(..., PACKET_RQ_CONFIG, 0) produces.
 * Distinct from BCAST_HDR_BYTE_DATA above, which is the header Mercury writes
 * when it WRAPS a client payload. */
#define BCAST_HDR_RAW_CONTROL \
    ((uint8_t)(PACKET_TYPE_BROADCAST_CONTROL << PACKET_TYPE_SHIFT))

/* CMD_DATA at exact frame_size is a MESSAGE and is framed like any other.
 *
 * This used to be passed through unchanged, inferred from the payload's first
 * byte.  A sender that means "this is a modem frame" now says so with
 * CMD_MODEM_FRAME; CMD_DATA no longer carries a second meaning. */
/* A host's broadcast chat line (mercury_host_chat_send): framed as a client's
 * CMD_DATA message -- header, length, padded to the frame -- without touching
 * the TCP client's reply framing, and refused, never truncated, past one
 * frame. */
void test_broadcast_send_message_frames_or_refuses(void)
{
    const size_t fsz = 30;
    broadcast_frame_size_cfg = 0;
    TEST_ASSERT_EQUAL_INT(-1, broadcast_send_message((const uint8_t *)"hi", 2));   /* no mode yet */

    broadcast_frame_size_cfg = fsz;
    atomic_store_explicit(&bcast_reply_cmd, CMD_AX25CALLSIGN, memory_order_relaxed);
    TEST_ASSERT_EQUAL_size_t(fsz - 3, broadcast_message_max());
    TEST_ASSERT_EQUAL_INT(0, broadcast_send_message((const uint8_t *)"hello", 5));
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8(PACKET_TYPE_BROADCAST_DATA, frame_header_packet_type(last_write_buffer_data[0]));
    TEST_ASSERT_TRUE(frame_header_extension(last_write_buffer_data[0]) & BCAST_EXT_LEN_PREFIX);
    TEST_ASSERT_EQUAL_HEX8(0, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8(5, last_write_buffer_data[2]);
    TEST_ASSERT_EQUAL_MEMORY("hello", last_write_buffer_data + 3, 5);
    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN, atomic_load(&bcast_reply_cmd));      /* untouched */

    int calls = write_buffer_call_count;
    uint8_t big[64];
    memset(big, 'x', sizeof(big));
    TEST_ASSERT_EQUAL_INT(-2, broadcast_send_message(big, fsz - 2));
    TEST_ASSERT_EQUAL_INT(calls, write_buffer_call_count);                         /* nothing queued */
    TEST_ASSERT_EQUAL_INT(0, broadcast_send_message(big, fsz - 3));                /* exactly fits */
    broadcast_frame_size_cfg = 0;
}

/* Every decoded broadcast frame: its chat stored once, client or not; the
 * host's tap sees it; the TCP client's ring gets it only while one is
 * attached (with none, a full ring stalled the modem's RX thread). */
static int tap_calls = 0;
static size_t tap_len = 0;
static void test_tap(const uint8_t *f, size_t len, int mode, float snr)
{
    (void)f; (void)mode; (void)snr; tap_calls++; tap_len = len;
}

void test_broadcast_rx_frame_stores_taps_and_feeds_the_client(void)
{
    const size_t fsz = 30;
    uint8_t frame[64] = {0};
    frame[0] = BCAST_HDR_BYTE_LEN;
    frame[1] = 0; frame[2] = 8;
    memcpy(frame + 3, "hi there", 8);

    feed_count = 0; tap_calls = 0;
    int writes = write_buffer_call_count;
    atomic_store(&bcast_client_present, false);
    broadcast_set_rx_tap(test_tap);
    broadcast_rx_frame(frame, fsz, 1, 3.0f);
    TEST_ASSERT_EQUAL_INT(1, feed_count);
    TEST_ASSERT_EQUAL_STRING("bcast", last_feed_plane);
    TEST_ASSERT_EQUAL_STRING("rx", last_feed_dir);
    TEST_ASSERT_EQUAL_STRING("hi there", last_feed_text);
    TEST_ASSERT_EQUAL_INT(1, tap_calls);
    TEST_ASSERT_EQUAL_size_t(fsz, tap_len);
    TEST_ASSERT_EQUAL_INT(writes, write_buffer_call_count);      /* no client: not queued */

    atomic_store(&bcast_client_present, true);
    broadcast_rx_frame(frame, fsz, 1, 3.0f);
    TEST_ASSERT_EQUAL_INT(writes + 1, write_buffer_call_count);  /* a client: queued */
    TEST_ASSERT_EQUAL_INT(2, feed_count);                        /* stored once a frame */
    atomic_store(&bcast_client_present, false);
    broadcast_set_rx_tap(NULL);
}

/* A beacon heard at any mode: tapped, queued for the client behind its own
 * length (not the listen mode's), never stored as chat, and handed up whole
 * as CMD_MODEM_FRAME. */
void test_broadcast_rx_station_message_goes_up_whole(void)
{
    uint8_t frame[98] = {0};
    frame[0] = (uint8_t)(PACKET_TYPE_STATION << PACKET_TYPE_SHIFT | 1);
    memcpy(frame + 1, "N0CALL: hi", 10);       /* would look like chat */

    feed_count = 0; tap_calls = 0;
    atomic_store(&bcast_client_present, true);
    broadcast_set_rx_tap(test_tap);
    broadcast_rx_frame(frame, sizeof(frame), 100 /* MFSK */, -9.0f);
    TEST_ASSERT_EQUAL_INT(0, feed_count);
    TEST_ASSERT_EQUAL_INT(1, tap_calls);
    TEST_ASSERT_EQUAL_size_t(sizeof(frame), tap_len);
    uint16_t l;
    memcpy(&l, last_write_buffer_data, BCAST_RX_REC_HDR);
    TEST_ASSERT_EQUAL_size_t(BCAST_RX_REC_HDR + sizeof(frame), last_write_buffer_len);
    TEST_ASSERT_EQUAL_UINT16(sizeof(frame), l);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame, last_write_buffer_data + BCAST_RX_REC_HDR, sizeof(frame));
    atomic_store(&bcast_client_present, false);
    broadcast_set_rx_tap(NULL);

    uint8_t *p; int n;
    TEST_ASSERT_EQUAL_HEX8(CMD_MODEM_FRAME, bcast_get_tx_payload(frame, sizeof(frame), &p, &n));
    TEST_ASSERT_EQUAL_PTR(frame, p);
    TEST_ASSERT_EQUAL_INT(sizeof(frame), n);
}

/* A client's beacon goes on BEACONMODE's mode, DATAC16 by default; with -1,
 * like any modem frame, into the listen mode's ring. */
void test_bcast_tx_station_message_takes_the_beacon_mode(void)
{
    const size_t fsz = 30;
    uint8_t frame[MAX_PAYLOAD] = {0};
    frame[0] = (uint8_t)(PACKET_TYPE_STATION << PACKET_TYPE_SHIFT);

    atomic_store(&bcast_beacon_mode, -1);
    TEST_ASSERT_TRUE(bcast_process_decoded_frame(frame, 14, CMD_MODEM_FRAME, fsz));
    TEST_ASSERT_EQUAL_INT(0, mock_beacon_calls);
    TEST_ASSERT_EQUAL_INT(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);

    atomic_store(&bcast_beacon_mode, FREEDV_MODE_DATAC16);
    TEST_ASSERT_TRUE(bcast_process_decoded_frame(frame, 14, CMD_MODEM_FRAME, fsz));
    TEST_ASSERT_EQUAL_INT(1, mock_beacon_calls);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, mock_beacon_mode);
    TEST_ASSERT_EQUAL_size_t(14, mock_beacon_len);
    TEST_ASSERT_EQUAL_INT(1, write_buffer_call_count);

    /* Too big for the BEACONMODE frame (a full layout on DATAC16): it goes at
     * the listen mode, as with -1, instead of being dropped. */
    mock_beacon_rc = MODEM_BEACON_BAD;
    TEST_ASSERT_TRUE(bcast_process_decoded_frame(frame, 26, CMD_MODEM_FRAME, fsz));
    TEST_ASSERT_EQUAL_INT(2, mock_beacon_calls);
    TEST_ASSERT_EQUAL_INT(2, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    mock_beacon_rc = 0;
}

void test_bcast_rx_cmd_data_exact_size(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0xAA, fsz);
    frame[0] = 0x60; /* arbitrary Mercury header already in place */

    bool ok = bcast_process_decoded_frame(frame, (int)fsz, CMD_DATA, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    /* Mercury's own header now leads the frame, not the payload's first byte. */
    TEST_ASSERT_EQUAL_HEX8(PACKET_TYPE_BROADCAST_DATA,
                           frame_header_packet_type(last_write_buffer_data[0]));
    TEST_ASSERT_TRUE(frame_header_extension(last_write_buffer_data[0]) & BCAST_EXT_LEN_PREFIX);
}

/* CMD_DATA, short frame with a broadcast-header-looking first byte (0x60): NOT
 * hermes-broadcast, which always fills frame_size, so it must be wrapped like
 * an unformatted VARA frame rather than passed through raw. */
/* 0x60 is the one genuinely ambiguous first byte: it is
 * PACKET_TYPE_BROADCAST_CONTROL with a zero extension, i.e. byte-for-byte what
 * hermes-broadcast puts on a config frame -- and also a printable backtick that
 * a beacon could in principle start with.  Nothing in the frame distinguishes
 * them.
 *
 * That ambiguity no longer exists.  A sender that means "this is a modem
 * frame" says CMD_MODEM_FRAME; CMD_DATA always means a message.  So 0x60 --
 * or any other first byte -- gets no special treatment, and a beacon that
 * happens to start with a backtick is framed like every other message. */
void test_bcast_rx_cmd_data_0x60_is_not_special(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x60;                 /* BROADCAST_CONTROL, extension 0 */
    memset(frame + 1, 0xBB, 4);      /* 5 bytes total, short */

    bool ok = bcast_process_decoded_frame(frame, 5, CMD_DATA, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);

    /* Framed: Mercury's header, then the true length, then the payload. */
    TEST_ASSERT_EQUAL_HEX8(PACKET_TYPE_BROADCAST_DATA,
                           frame_header_packet_type(last_write_buffer_data[0]));
    TEST_ASSERT_TRUE(frame_header_extension(last_write_buffer_data[0]) & BCAST_EXT_LEN_PREFIX);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(last_write_buffer_data, fsz, &payload, &plen);
    TEST_ASSERT_EQUAL_HEX8(CMD_DATA, cmd);
    TEST_ASSERT_EQUAL_INT(5, plen);              /* exact original length */
    TEST_ASSERT_EQUAL_HEX8(0x60, payload[0]);
    for (int i = 1; i < 5; i++)
        TEST_ASSERT_EQUAL_HEX8(0xBB, payload[i]);
}

/* A short beacon whose body begins with a lowercase letter ('a'=0x61, 'z'=0x7A)
 * decodes as PACKET_TYPE_BROADCAST_CONTROL (0x60-0x7F first-byte range).  It
 * must still be wrapped — the length check, not just the header bits, is what
 * keeps it from being mistaken for a full hermes-broadcast frame. */
void test_bcast_rx_cmd_data_short_lowercase_wrapped(void)
{
    const size_t fsz = 126;
    broadcast_frame_size_cfg = fsz;

    const uint8_t firsts[] = { 'a', 'z' };  /* 0x61, 0x7A → packet type 3 */
    for (size_t k = 0; k < sizeof(firsts) / sizeof(firsts[0]); k++)
    {
        uint8_t frame[MAX_PAYLOAD];
        memset(frame, 0, sizeof(frame));
        frame[0] = firsts[k];
        memset(frame + 1, 0xCC, 19);        /* 20 bytes total, like a beacon */

        write_buffer_call_count = 0;
        memset(last_write_buffer_data, 0, sizeof(last_write_buffer_data));

        bool ok = bcast_process_decoded_frame(frame, 20, CMD_DATA, fsz);

        TEST_ASSERT_TRUE(ok);
        TEST_ASSERT_EQUAL(1, write_buffer_call_count);
        TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
        TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_DATA, last_write_buffer_data[0]);
        TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[1]);
        TEST_ASSERT_EQUAL_HEX8(0x14, last_write_buffer_data[2]); /* len = 20 */
        TEST_ASSERT_EQUAL_HEX8(firsts[k], last_write_buffer_data[3]);
        TEST_ASSERT_EQUAL_HEX8(0xCC, last_write_buffer_data[4]);
    }
}

/* CMD_DATA, oversized, with a real Mercury broadcast header (hermes-broadcast):
 * discarded, write_buffer never called */
void test_bcast_rx_cmd_data_oversized_discarded(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0x11, sizeof(frame));
    frame[0] = BCAST_HDR_BYTE; /* PACKET_TYPE_BROADCAST_DATA header already in place */

    bool ok = bcast_process_decoded_frame(frame, (int)fsz + 5, CMD_DATA, fsz);

    TEST_ASSERT_FALSE(ok);
    TEST_ASSERT_EQUAL(0, write_buffer_call_count);
    /* bcast_reply_cmd is still set even for discarded frames */
    TEST_ASSERT_EQUAL_HEX8(CMD_DATA,
        atomic_load_explicit(&bcast_reply_cmd, memory_order_relaxed));
}

/* CMD_AX25CALLSIGN, payload fits: header + length prefix injected, payload
 * shifted, zero-padded */
void test_bcast_rx_vara_header_injected(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0, sizeof(frame));
    /* 5-byte payload: 0x01 0x02 0x03 0x04 0x05 */
    for (int i = 0; i < 5; i++) frame[i] = (uint8_t)(i + 1);

    bool ok = bcast_process_decoded_frame(frame, 5, CMD_AX25CALLSIGN, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    /* frame[0] is the broadcast header byte with the length-prefix flag set */
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_LEN, last_write_buffer_data[0]);
    /* 2-byte big-endian length prefix = 5 */
    TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8(0x05, last_write_buffer_data[2]);
    /* Original payload shifted to [3..7] */
    for (int i = 0; i < 5; i++)
        TEST_ASSERT_EQUAL_HEX8((uint8_t)(i + 1),
            last_write_buffer_data[HEADER_SIZE + BCAST_LEN_SIZE + i]);
    /* Tail bytes [8..9] must be zero */
    for (size_t i = 8; i < fsz; i++)
        TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[i]);
    /* Reply cmd normalised to CMD_AX25CALLSIGN regardless of CMD_AX25 vs _CALLSIGN */
    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN,
        atomic_load_explicit(&bcast_reply_cmd, memory_order_relaxed));
}

/* CMD_AX25 (bare): reply cmd normalised to CMD_AX25CALLSIGN */
void test_bcast_rx_cmd_ax25_reply_cmd(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0xCC, 3);

    bool ok = bcast_process_decoded_frame(frame, 3, CMD_AX25, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN,
        atomic_load_explicit(&bcast_reply_cmd, memory_order_relaxed));
}

/* CMD_AX25CALLSIGN, payload longer than frame_size-(header+len): truncated */
void test_bcast_rx_vara_long_payload_truncated(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;
    /* max_payload = fsz - HEADER_SIZE - BCAST_LEN_SIZE = 7; send 12 bytes */
    const int raw_len = 12;
    const int max_payload = (int)fsz - HEADER_SIZE - BCAST_LEN_SIZE; /* 7 */

    uint8_t frame[MAX_PAYLOAD];
    for (int i = 0; i < raw_len; i++) frame[i] = (uint8_t)(0x10 + i);

    bool ok = bcast_process_decoded_frame(frame, raw_len, CMD_AX25CALLSIGN, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_LEN, last_write_buffer_data[0]);
    /* Length prefix reflects the truncated length (7) */
    TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8((uint8_t)max_payload, last_write_buffer_data[2]);
    /* Only the first 7 bytes of the original payload must survive */
    for (int i = 0; i < max_payload; i++)
        TEST_ASSERT_EQUAL_HEX8((uint8_t)(0x10 + i),
            last_write_buffer_data[HEADER_SIZE + BCAST_LEN_SIZE + i]);
}

/* bcast_get_tx_payload: CMD_DATA → full frame, payload_len == frame_size */
void test_bcast_tx_cmd_data_full_frame(void)
{
    const size_t fsz = 10;
    uint8_t frame[10];
    memset(frame, 0xDD, fsz);
    frame[0] = 0x60; /* Mercury header present */

    atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(frame, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_DATA, cmd);
    TEST_ASSERT_EQUAL_PTR(frame, payload);       /* must point to start of frame */
    TEST_ASSERT_EQUAL_INT((int)fsz, plen);        /* full frame_size */
}

/* bcast_get_tx_payload: CMD_AX25CALLSIGN → header stripped, payload_len == frame_size-1 */
void test_bcast_tx_vara_strips_header(void)
{
    const size_t fsz = 10;
    uint8_t frame[10];
    frame[0] = BCAST_HDR_BYTE;
    memset(frame + 1, 0xEE, fsz - 1);

    atomic_store_explicit(&bcast_reply_cmd, CMD_AX25CALLSIGN, memory_order_relaxed);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(frame, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN, cmd);
    TEST_ASSERT_EQUAL_PTR(frame + HEADER_SIZE, payload); /* skips the Mercury header */
    TEST_ASSERT_EQUAL_INT((int)fsz - HEADER_SIZE, plen); /* one byte shorter */
}

/* Round-trip: a VARA frame run through TX framing then RX extraction must yield
 * exactly the original payload (length + bytes), with the modem zero padding
 * stripped. This is the core of the length-prefix fix. */
void test_bcast_vara_length_roundtrip(void)
{
    const size_t fsz = 32;
    broadcast_frame_size_cfg = fsz;

    const int orig_len = 11;
    uint8_t orig[32];
    for (int i = 0; i < orig_len; i++) orig[i] = (uint8_t)(0xA0 + i);

    /* TX: build the on-air frame (captured by the mock write_buffer). */
    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, orig_len);
    bool ok = bcast_process_decoded_frame(txframe, orig_len, CMD_AX25CALLSIGN, fsz);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);

    /* RX: extract from the framed buffer; reply_cmd was latched by the TX call. */
    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN, cmd);
    TEST_ASSERT_EQUAL_INT(orig_len, plen);              /* exact original length */
    TEST_ASSERT_EQUAL_PTR(rxframe + HEADER_SIZE + BCAST_LEN_SIZE, payload);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, payload, orig_len); /* exact original bytes */
}

/* A modem frame declared as such must reach the air byte for byte.
 *
 * This is the regression that mattered: the UI's file transfer sent its frames
 * through the chat path (CMD_AX25), which wraps unconditionally, so every
 * 1180-byte RaptorQ frame was truncated to 1177 to make room for a header it
 * did not need.  The far side then had 1177 bytes of a 1180-byte frame and
 * discarded all of them.  CMD_MODEM_FRAME says what the payload is instead of
 * leaving Mercury to infer it. */
void test_bcast_tx_modem_frame_command_passes_through_untouched(void)
{
    const size_t fsz = 32;
    uint8_t orig[32];
    /* Deliberately a first byte that does NOT look like a broadcast type, so
     * this can only pass by the command being honoured, not by the heuristic. */
    for (size_t i = 0; i < fsz; i++) orig[i] = (uint8_t)(0x11 + i);

    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, fsz);

    bool ok = bcast_process_decoded_frame(txframe, (int)fsz, CMD_MODEM_FRAME, fsz);
    TEST_ASSERT_TRUE(ok);

    /* Not truncated, nothing injected. */
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, last_write_buffer_data, fsz);
}

/* And the same payload sent the way chat is sent IS framed -- which is what
 * silently broke the file transfer, so pin the difference. */
void test_bcast_tx_same_frame_as_chat_is_truncated(void)
{
    const size_t fsz = 32;
    uint8_t orig[32];
    for (size_t i = 0; i < fsz; i++) orig[i] = (uint8_t)(0x11 + i);

    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, fsz);

    TEST_ASSERT_TRUE(bcast_process_decoded_frame(txframe, (int)fsz, CMD_AX25, fsz));

    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    uint8_t *payload = NULL;
    int plen = 0;
    bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    /* 3 bytes short: the header and length prefix took their room. */
    TEST_ASSERT_EQUAL_INT((int)(fsz - HEADER_SIZE - BCAST_LEN_SIZE), plen);
}

/* What happens to a broadcast message that is EXACTLY one frame long?
 *
 * The raw-vs-wrap heuristic keys on the first byte: bits 7:5 == 3 or 4 look
 * like a broadcast packet type, and 0x60..0x7F is backtick plus every lowercase
 * letter.  So "hello ..." padded to the frame size presents a broadcast-looking
 * header.  These pin what each kind of sender actually gets, because the answer
 * differs and the difference is the whole safety argument. */

/* Chat (CMD_AX25) is ALWAYS wrapped, whatever it contains: needs_wrap is true
 * for CMD_AX25 unconditionally, so the heuristic never applies to it.  A
 * full-length chat line survives intact with its exact length. */
void test_bcast_tx_full_size_chat_is_still_wrapped(void)
{
    const size_t fsz = 32;
    uint8_t orig[32];
    memset(orig, 'x', sizeof(orig));
    orig[0] = 'h';                     /* 0x68 -> looks like packet type 3 */

    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, fsz);

    /* Exactly one frame of chat.  It cannot fit a header+len prefix as well, so
     * the wrap path truncates to make room -- lossy, but it is delivered as a
     * message rather than misread as a modem frame. */
    bool ok = bcast_process_decoded_frame(txframe, (int)fsz, CMD_AX25, fsz);
    TEST_ASSERT_TRUE(ok);

    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    /* Framed and delivered as chat, not passed through as a raw modem frame. */
    TEST_ASSERT_EQUAL_HEX8(CMD_AX25, cmd);
    TEST_ASSERT_EQUAL_INT((int)(fsz - HEADER_SIZE - BCAST_LEN_SIZE), plen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, payload, plen);
}

/* A full-size CMD_DATA payload is a MESSAGE and is framed -- so it is truncated
 * by 3 bytes to make room, exactly as chat is.  A sender with a real modem
 * frame must say CMD_MODEM_FRAME; nothing about the payload's contents changes
 * the answer any more. */
void test_bcast_tx_full_size_cmd_data_is_framed(void)
{
    const size_t fsz = 32;
    uint8_t orig[32];
    for (size_t i = 0; i < fsz; i++) orig[i] = (uint8_t)(0x40 + i);
    orig[0] = 'h';                     /* 0x68 -> packet type 3, ext 8 */

    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, fsz);

    TEST_ASSERT_TRUE(bcast_process_decoded_frame(txframe, (int)fsz, CMD_DATA, fsz));

    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_DATA, cmd);
    TEST_ASSERT_EQUAL_INT((int)(fsz - HEADER_SIZE - BCAST_LEN_SIZE), plen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, payload, plen);
}

/* Receive-only station: a length-prefixed frame must be delivered as the exact
 * AX.25 payload with CMD_AX25CALLSIGN even when bcast_reply_cmd is still the
 * default CMD_DATA (local client has not transmitted). Regression for the bug
 * where receive-only stations forwarded the raw padded frame as CMD_DATA. */
void test_bcast_tx_lenprefix_ignores_reply_cmd_default(void)
{
    const size_t fsz = 32;
    const int len = 9;

    uint8_t frame[32];
    memset(frame, 0, sizeof(frame));
    frame[0] = BCAST_HDR_BYTE_LEN;                 /* BROADCAST_DATA + len flag */
    frame[1] = (uint8_t)((len >> 8) & 0xFF);
    frame[2] = (uint8_t)(len & 0xFF);
    for (int i = 0; i < len; i++)
        frame[HEADER_SIZE + BCAST_LEN_SIZE + i] = (uint8_t)(0x40 + i);

    /* Default / receive-only state */
    atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(frame, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_AX25CALLSIGN, cmd);     /* NOT CMD_DATA */
    TEST_ASSERT_EQUAL_INT(len, plen);                  /* exact length, not fsz */
    TEST_ASSERT_EQUAL_PTR(frame + HEADER_SIZE + BCAST_LEN_SIZE, payload);
    for (int i = 0; i < len; i++)
        TEST_ASSERT_EQUAL_HEX8((uint8_t)(0x40 + i), payload[i]);
}

/* Standard-KISS roundtrip: a frame the client transmitted with KISS cmd 0x00
 * (CMD_AX25, e.g. Reticulum) must carry the BCAST_EXT_KISS_STD header bit on
 * the air and be delivered on the far side with cmd 0x00 — even on a
 * receive-only station (reply_cmd still at its default). VARA-framed frames
 * (cmd 0x01) must NOT carry the bit and keep being delivered as 0x01, which
 * test_bcast_vara_length_roundtrip guards. */
void test_bcast_std_kiss_roundtrip(void)
{
    const size_t fsz = 32;
    broadcast_frame_size_cfg = fsz;

    const int orig_len = 13;
    uint8_t orig[32];
    for (int i = 0; i < orig_len; i++) orig[i] = (uint8_t)(0x90 + i);

    /* TX: client framed with standard KISS cmd 0x00 */
    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, orig_len);
    bool ok = bcast_process_decoded_frame(txframe, orig_len, CMD_AX25, fsz);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    /* On-air header carries len-prefix + std-KISS bits */
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_STD, last_write_buffer_data[0]);

    /* RX on a receive-only station: reply_cmd still at its connect default */
    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_AX25, cmd);              /* 0x00, not 0x01 */
    TEST_ASSERT_EQUAL_INT(orig_len, plen);
    TEST_ASSERT_EQUAL_PTR(rxframe + HEADER_SIZE + BCAST_LEN_SIZE, payload);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, payload, orig_len);
}

/* CMD_DATA with no Mercury header (VARA beacon/ping): the frame must be
 * wrapped with the broadcast header + length prefix, flagged with the
 * BCAST_EXT_KISS_DATA bit so the far side mirrors the 0x02 framing.  This is
 * the regression for the bug where a VARA beacon was queued raw (its first
 * byte collided with an ARQ packet type) and dropped on the receiver. */
void test_bcast_rx_cmd_data_vara_beacon_wrapped(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0, sizeof(frame));
    /* VARA beacon body: first byte 0x20 decodes as an ARQ type, i.e. NOT a
     * broadcast header, so it must be treated as an unformatted client frame. */
    for (int i = 0; i < 5; i++) frame[i] = (uint8_t)(0x20 + i);

    bool ok = bcast_process_decoded_frame(frame, 5, CMD_DATA, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(1, write_buffer_call_count);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_DATA, last_write_buffer_data[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8(0x05, last_write_buffer_data[2]);
    for (int i = 0; i < 5; i++)
        TEST_ASSERT_EQUAL_HEX8((uint8_t)(0x20 + i),
            last_write_buffer_data[HEADER_SIZE + BCAST_LEN_SIZE + i]);
    TEST_ASSERT_EQUAL_HEX8(CMD_DATA,
        atomic_load_explicit(&bcast_reply_cmd, memory_order_relaxed));
}

/* Round-trip: a CMD_DATA unformatted frame (VARA beacon) run through TX
 * framing then RX extraction must be delivered as CMD_DATA with the exact
 * original length, even on a receive-only station (reply_cmd at its default). */
/* hermes-broadcast sends CONFIG frames RQ_HEADER_SIZE short of a full modem
 * frame (transmitter.c: payload is packet_size + RQ_HEADER_SIZE, config is
 * packet_size alone) and relies on Mercury zero-padding them back up.  Its
 * receiver then discards anything that is not exactly frame_size, so if
 * Mercury wraps a short config frame instead of passing it raw, the far side
 * never receives the RaptorQ configuration and can never start decoding.
 *
 * With CMD_MODEM_FRAME the sender says which it is, so neither length nor
 * content has to be a discriminator. */
void test_bcast_short_cmd_data_is_framed(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0, sizeof(frame));
    frame[0] = BCAST_HDR_RAW_CONTROL;   /* PACKET_RQ_CONFIG, extension 0 */
    frame[1] = 0xAA;
    frame[2] = 0xBB;

    /* As CMD_DATA it is a message: framed, exact length recoverable. */
    TEST_ASSERT_TRUE(bcast_process_decoded_frame(frame, 3, CMD_DATA, fsz));
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);

    uint8_t *payload = NULL;
    int plen = 0;
    bcast_get_tx_payload(last_write_buffer_data, fsz, &payload, &plen);
    TEST_ASSERT_EQUAL_INT(3, plen);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_RAW_CONTROL, payload[0]);
    TEST_ASSERT_EQUAL_HEX8(0xAA, payload[1]);
    TEST_ASSERT_EQUAL_HEX8(0xBB, payload[2]);

    /* The SAME payload declared as a modem frame is passed through and padded,
     * which is how hermes-broadcast gets its short config frame on the air. */
    memset(frame, 0, sizeof(frame));
    frame[0] = BCAST_HDR_RAW_CONTROL;
    frame[1] = 0xAA;
    frame[2] = 0xBB;
    TEST_ASSERT_TRUE(bcast_process_decoded_frame(frame, 3, CMD_MODEM_FRAME, fsz));
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_RAW_CONTROL, last_write_buffer_data[0]);
    TEST_ASSERT_EQUAL_HEX8(0xAA, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8(0xBB, last_write_buffer_data[2]);
    for (size_t i = 3; i < fsz; i++)
        TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[i]);
}

/* A beacon whose first byte lands in the broadcast-type range but carries a
 * non-zero extension is still an unformatted payload and must be wrapped.
 * 'a' (0x61) is type 3 with extension 1 -- the case the type-bits-only test
 * got wrong, and the one a text beacon is most likely to hit. */
void test_bcast_beacon_broadcast_type_nonzero_ext_wrapped(void)
{
    const size_t fsz = 10;
    broadcast_frame_size_cfg = fsz;

    uint8_t frame[MAX_PAYLOAD];
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x61;   /* 'a' : type 3, extension 1 */
    frame[1] = 'b';
    frame[2] = 'c';

    bool ok = bcast_process_decoded_frame(frame, 3, CMD_DATA, fsz);

    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_DATA, last_write_buffer_data[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, last_write_buffer_data[1]);
    TEST_ASSERT_EQUAL_HEX8(0x03, last_write_buffer_data[2]);
    TEST_ASSERT_EQUAL_HEX8(0x61, last_write_buffer_data[HEADER_SIZE + BCAST_LEN_SIZE]);
}

void test_bcast_data_lenprefix_roundtrip(void)
{
    const size_t fsz = 32;
    broadcast_frame_size_cfg = fsz;

    const int orig_len = 11;
    uint8_t orig[32];
    for (int i = 0; i < orig_len; i++) orig[i] = (uint8_t)(0x20 + i);

    uint8_t txframe[MAX_PAYLOAD];
    memset(txframe, 0, sizeof(txframe));
    memcpy(txframe, orig, orig_len);
    bool ok = bcast_process_decoded_frame(txframe, orig_len, CMD_DATA, fsz);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_size_t(fsz, last_write_buffer_len);
    TEST_ASSERT_EQUAL_HEX8(BCAST_HDR_BYTE_DATA, last_write_buffer_data[0]);

    uint8_t rxframe[MAX_PAYLOAD];
    memcpy(rxframe, last_write_buffer_data, fsz);
    atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);

    uint8_t *payload = NULL;
    int plen = 0;
    uint8_t cmd = bcast_get_tx_payload(rxframe, fsz, &payload, &plen);

    TEST_ASSERT_EQUAL_HEX8(CMD_DATA, cmd);               /* 0x02, mirrored */
    TEST_ASSERT_EQUAL_INT(orig_len, plen);
    TEST_ASSERT_EQUAL_PTR(rxframe + HEADER_SIZE + BCAST_LEN_SIZE, payload);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(orig, payload, orig_len);
}

/* A host that ASKS for telemetry must be answered, every time.
 *
 * This guards a rate-limit that was briefly added to tnc_send_sn()/
 * tnc_send_bitrate() to stop them "flooding" the control queue.  The on-demand
 * SN and BITRATE commands are answered by calling those same functions, so the
 * limiter swallowed the reply -- and since the decoder holds the window open on
 * a live link, the host was answered essentially never.  VARA hosts poll these.
 *
 * The limiter was unnecessary anyway: SN/BITRATE are emitted from
 * process_received_frame(), i.e. only on a successfully DECODED frame, so at
 * most a couple per frame and well under 1/s.  Overflowing the 256-slot queue,
 * drained every 100 ms, needs ~2560/s.  The queue only fills when the drain
 * stops, which was the real bug. */
void test_sn_query_is_always_answered(void)
{
    memset(last_queued_line, 0, sizeof(last_queued_line));

    char cmd[] = "SN";
    execute_control_command(cmd);

    /* Assert that a line came back, not which value: the cached SN depends on
     * whatever ran before this test. */
    TEST_ASSERT_TRUE_MESSAGE(strncmp(last_queued_line, "SN ", 3) == 0,
        "host asked for SN and got nothing: is the reply rate-limited?");
}

void test_bitrate_query_is_always_answered(void)
{
    memset(last_queued_line, 0, sizeof(last_queued_line));

    char cmd[] = "BITRATE";
    execute_control_command(cmd);

    TEST_ASSERT_TRUE_MESSAGE(strncmp(last_queued_line, "BITRATE ", 8) == 0,
        "host asked for BITRATE and got nothing: is the reply rate-limited?");
}

/* The engine may have started successfully with only the ARQ ports.
 * Hold the wildcard port throughout so a retry cannot win a bind race. */
void test_bcast_busy_port_identifies_endpoint_and_error(void)
{
    int busy = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(busy >= 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY) };
    socklen_t len = sizeof(addr);
    TEST_ASSERT_EQUAL_INT(0, bind(busy, (struct sockaddr *)&addr, sizeof(addr)));
    TEST_ASSERT_EQUAL_INT(0, getsockname(busy, (struct sockaddr *)&addr, &len));
    int port = ntohs(addr.sin_port);
    bcast_error[0] = '\0';
    mercury_stop = true;  /* do not enter the accept loop even on a regression */
    tcp_server_thread(&port);
    mercury_stop = false;
    close(busy);

    char endpoint[32], code[24];
    snprintf(endpoint, sizeof(endpoint), "0.0.0.0:%d", port);
    snprintf(code, sizeof(code), "(%d)", EADDRINUSE);
    TEST_ASSERT_NOT_NULL(strstr(bcast_error, "bind"));
    TEST_ASSERT_NOT_NULL(strstr(bcast_error, endpoint));
    TEST_ASSERT_NOT_NULL(strstr(bcast_error, code));
}

/* Real loopback sockets, no modem/audio/radio. The process watchdog makes
 * a regression fail instead of leaving the test runner stuck in join. */
static void broadcast_shutdown_case(int client_mode)
{
    int port = 0;
    shutdown_port = 0;
    mercury_stop = false;
    uint8_t backing[128] = {0};
    if (client_mode == 3)
    {
        race_read_entered = race_release_read = false;
        race_reads = 0;
        race_joins = 0;
        data_rx_buffer_broadcast = circular_buf_init(backing, sizeof(backing));
        uint8_t rec[BCAST_RX_REC_HDR + 62] = {0};
        uint16_t l = 62;
        memcpy(rec, &l, BCAST_RX_REC_HDR);
        TEST_ASSERT_EQUAL_INT(0, real_write_buffer(data_rx_buffer_broadcast, rec, sizeof(rec)));
        race_enabled = true;
    }
    broadcast_frame_size_cfg = 64;
    pthread_t server;
    alarm(5);
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&server, NULL, tcp_server_thread, &port));
    for (int i = 0; i < 100 && shutdown_port == 0; ++i)
        usleep(10000);
    int bound = atomic_exchange(&shutdown_port, -1);
    int client = -1;
    if (client_mode && bound > 0)
    {
        struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(bound),
                                    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        client = socket(AF_INET, SOCK_STREAM, 0);
        if (client >= 0 && connect(client, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        {
            close(client);
            client = -1;
        }
    }
    bool connected = client >= 0;
    usleep(150000);
    if (connected && client_mode == 2)
    {
        close(client);
        client = -1;
        usleep(150000);
    }
    if (connected && client_mode == 3)
    {
        while (!race_read_entered) usleep(1000);
        /* EOF lets the server enter its disconnect teardown while read is paused. */
        close(client);
        client = -1;
    }
    uint64_t start = monotonic_ms();
    mercury_stop = true;
    pthread_join(server, NULL);
    alarm(0);
    if (client >= 0)
        close(client);
    uint64_t elapsed = monotonic_ms() - start;
    size_t remaining = 0;
    if (client_mode == 3)
    {
        remaining = real_size_buffer(data_rx_buffer_broadcast);
        circular_buf_free(data_rx_buffer_broadcast);
        data_rx_buffer_broadcast = NULL;
        race_enabled = false;
    }
    mercury_stop = false;
    TEST_ASSERT_TRUE_MESSAGE(bound > 0, "broadcast listener not ready");
    TEST_ASSERT_TRUE_MESSAGE(!client_mode || connected, "broadcast loopback connection failed");
    TEST_ASSERT_TRUE(elapsed < 1000);
    if (client_mode == 3)
    {
        TEST_ASSERT_EQUAL_INT(2, race_reads);   /* the record's length, then its frame */
        TEST_ASSERT_EQUAL_size_t(0, remaining);
    }
}

void test_bcast_disconnect_during_buffer_read(void) { broadcast_shutdown_case(3); }

void test_bcast_shutdown_no_client(void) { broadcast_shutdown_case(0); }
void test_bcast_shutdown_idle_client(void) { broadcast_shutdown_case(1); }
void test_bcast_shutdown_disconnected_client(void) { broadcast_shutdown_case(2); }

/* A data client that connects must not be handed bytes an ended session left
 * in the RX buffer: on air, a frame from a session's drain reached the next
 * NNCP session 86 ms after its CONNECTED and killed it.  The reactor asks ARQ
 * to discard them on every data-port accept (ARQ keeps them while a session
 * is up, for a client reconnecting mid-session). */
/* Two consecutive free ports for the reactor (control, data), or -1.  Probed
 * by binding and releasing them, so another process can still take one before
 * the reactor binds it: callers retry with a new pair when that happens. */
static int free_port_pair(void)
{
    for (int tries = 0; tries < 20; tries++)
    {
        struct sockaddr_in addr = { .sin_family = AF_INET,
                                    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        int a = socket(AF_INET, SOCK_STREAM, 0), b = socket(AF_INET, SOCK_STREAM, 0);
        socklen_t len = sizeof(addr);
        int base = -1;
        if (bind(a, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            getsockname(a, (struct sockaddr *)&addr, &len) == 0)
        {
            int p = ntohs(addr.sin_port);
            addr.sin_port = htons((uint16_t)(p + 1));
            if (p < 65535 && bind(b, (struct sockaddr *)&addr, sizeof(addr)) == 0)
                base = p;
        }
        close(a);
        close(b);
        if (base > 0)
            return base;
    }
    return -1;
}

void test_data_client_connect_discards_stale_rx(void)
{
    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    static int base;
    pthread_t reactor;
    int client = -1;
    bool reactor_gave_up = false;
    alarm(10);
    /* ~1 run in 150 lost the probed pair to another process before the
     * reactor bound it; the reactor then gave up (mercury_stop) and nothing ever
     * answered.  Start again on a fresh pair instead of failing. */
    for (int attempt = 0; attempt < 5 && client < 0; attempt++)
    {
        base = free_port_pair();
        TEST_ASSERT_TRUE_MESSAGE(base > 0, "no free port pair");
        mercury_stop = false;
        discard_stale_rx_calls = 0;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&reactor, NULL, arq_reactor_thread, &base));

        addr.sin_port = htons((uint16_t)(base + 1));
        for (int i = 0; i < 200 && client < 0 && !mercury_stop; ++i)
        {
            client = socket(AF_INET, SOCK_STREAM, 0);
            if (connect(client, (struct sockaddr *)&addr, sizeof(addr)) != 0)
            {
                close(client);
                client = -1;
                usleep(10000);
            }
        }
        if (client < 0)
        {
            reactor_gave_up = mercury_stop;
            mercury_stop = true;
            pthread_join(reactor, NULL);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(client >= 0, reactor_gave_up
        ? "the reactor could not bind a port pair in 5 attempts"
        : "the reactor never accepted a data client");
    for (int i = 0; i < 100 && discard_stale_rx_calls == 0; ++i)
        usleep(10000);

    mercury_stop = true;
    pthread_join(reactor, NULL);
    alarm(0);
    close(client);
    mercury_stop = false;
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, discard_stale_rx_calls,
        "a data client connected without stale RX being discarded");
}

static void *blocked_broadcast_send(void *arg)
{
    uint8_t data[65536] = {0};
    while (send_all(*(int *)arg, data, sizeof(data)) >= 0) {}
    return NULL;
}

void test_bcast_shutdown_backpressured_send(void)
{
    int pair[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    TEST_ASSERT_EQUAL_INT(0, set_nonblocking(pair[0]));
    mercury_stop = false;
    bcast_client_done = false;
    pthread_t sender;
    alarm(5);
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&sender, NULL, blocked_broadcast_send, &pair[0]));
    usleep(200000);
    uint64_t start = monotonic_ms();
    mercury_stop = true;
    pthread_join(sender, NULL);
    alarm(0);
    close(pair[0]);
    close(pair[1]);
    TEST_ASSERT_TRUE(monotonic_ms() - start < 1000);
    mercury_stop = false;
}

/* The host as the TNC's client: refused while a TCP control client holds the
 * slot, a control line otherwise, and its release is that client's leaving. */
void test_host_tnc_command_busy_while_a_tcp_client_is_attached(void)
{
    TEST_ASSERT_EQUAL_INT(-2, tnc_host_command("LISTEN ON"));
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
    TEST_ASSERT_FALSE(atomic_load(&host_holds_tnc));
}

void test_host_tnc_command_runs_a_control_line(void)
{
    mock_net_status[CTL_TCP_PORT] = NET_LISTENING;
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command("CONNECT KO0OOO W1ABC\r"));
    TEST_ASSERT_EQUAL_INT(1, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CONNECT, captured_cmd.type);
    TEST_ASSERT_EQUAL_STRING("KO0OOO", captured_cmd.arg0);
    TEST_ASSERT_EQUAL_STRING("W1ABC", captured_cmd.arg1);
    TEST_ASSERT_EQUAL_INT(-1, tnc_host_command("\r\n"));
    TEST_ASSERT_EQUAL_INT(-1, tnc_host_command("CONNECT KO0OOO")); /* WRONG */
    TEST_ASSERT_EQUAL_INT(1, captured_cmd_count);
}

void test_host_tnc_release_is_a_client_leaving_once(void)
{
    mock_net_status[CTL_TCP_PORT] = NET_LISTENING;
    tnc_host_release();                      /* not holding: nothing */
    TEST_ASSERT_EQUAL_INT(0, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command("LISTEN ON"));
    TEST_ASSERT_TRUE(tnc_host_holds());
    mock_monitor_enabled = true;
    tnc_host_release();
    TEST_ASSERT_FALSE(tnc_host_holds());
    TEST_ASSERT_EQUAL_INT(2, captured_cmd_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_CLIENT_DISCONNECT, captured_cmd.type);
    TEST_ASSERT_FALSE(mock_monitor_enabled);
    tnc_host_release();
    TEST_ASSERT_EQUAL_INT(2, captured_cmd_count);
}

/* CWID ON is the holder's: the host taking the slot starts with it off, and
 * leaving it takes it away, as a TCP client's arriving and leaving do
 * (#754 review). */
void test_host_tnc_cwid_on_is_the_holders(void)
{
    mock_net_status[CTL_TCP_PORT] = NET_LISTENING;
    mock_cwid_host = 1;                      /* left on by the last holder */
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command("LISTEN ON"));
    TEST_ASSERT_EQUAL_INT(0, mock_cwid_host);
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command("CWID ON"));
    TEST_ASSERT_EQUAL_INT(1, mock_cwid_host);
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command("LISTEN ON")); /* still holding: kept */
    TEST_ASSERT_EQUAL_INT(1, mock_cwid_host);
    tnc_host_release();
    TEST_ASSERT_EQUAL_INT(0, mock_cwid_host);
}

/* ---- CRYPTO: keys from the host program (#732) ---- */

static uint8_t crypto_station_pub[32];

/* A station key and an empty peers_dir, with [crypto] off. */
static void crypto_station(void)
{
    char path[256];
    uint8_t priv[32];
    FILE *f;

    snprintf(crypto_dir, sizeof(crypto_dir), "/tmp/mercury-tnc-crypto-%d", (int)getpid());
    mkdir(crypto_dir, 0700);
    snprintf(path, sizeof(path), "%s/peers", crypto_dir);
    mkdir(path, 0700);
    memset(priv, 0x41, sizeof(priv));
    snprintf(path, sizeof(path), "%s/station.key", crypto_dir);
    f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite(priv, 1, sizeof(priv), f);
    fclose(f);
#if defined(ARQ_HAVE_CRYPTO)   /* noise_kk.c is empty without libsodium */
    TEST_ASSERT_EQUAL_INT(0, noise_init());
    TEST_ASSERT_EQUAL_INT(0, noise_pubkey(priv, crypto_station_pub));
#endif

    char peers[256];
    snprintf(peers, sizeof(peers), "%s/peers", crypto_dir);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF, path, peers));
}

static void crypto_hex(const uint8_t key[32], char out[65])
{
    for (int i = 0; i < 32; i++)
        snprintf(out + 2 * i, 3, "%02x", key[i]);
}

static void crypto_line(const char *line)
{
    char buf[200];
    snprintf(buf, sizeof(buf), "%s", line);
    tcp_transcript[0] = '\0';
    tcp_write_call_count = 0;
    execute_control_command(buf);
}

/* Without libsodium there is nothing to set up: every CRYPTO line is WRONG,
 * as before the commands existed. */
void test_crypto_commands_are_wrong_without_a_backend(void)
{
    if (arq_crypto_available())
        TEST_IGNORE_MESSAGE("this build has libsodium");
    crypto_line("CRYPTO PUBKEY");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
    crypto_line("CRYPTO PEER LIST");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
}

void test_crypto_pubkey_reports_the_public_key_only(void)
{
    char hex[65], want[100];

    if (!arq_crypto_available())
        TEST_IGNORE_MESSAGE("no libsodium in this build");
    crypto_station();
    crypto_hex(crypto_station_pub, hex);
    snprintf(want, sizeof(want), "CRYPTO PUBKEY %s\r", hex);
    crypto_line("CRYPTO PUBKEY");                   /* from anywhere */
    TEST_ASSERT_EQUAL_STRING(want, tcp_transcript);

    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF, "/nonexistent/station.key",
                                                  crypto_dir));
    crypto_line("CRYPTO PUBKEY");
    TEST_ASSERT_EQUAL_STRING("CRYPTO NOKEY\r", tcp_transcript);

    crypto_line("CRYPTO PUBKEY X");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
    crypto_line("CRYPTO");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
}

void test_crypto_peer_add_list_del_from_this_machine(void)
{
    char hex[65], line[160], fp[17], want[100];
    uint8_t pub[32];

    if (!arq_crypto_available())
        TEST_IGNORE_MESSAGE("no libsodium in this build");
    crypto_station();
    atomic_store(&ctl_client_local, true);

    crypto_line("CRYPTO PEER LIST");
    TEST_ASSERT_EQUAL_STRING("OK\r", tcp_transcript);

    memset(pub, 0x52, sizeof(pub));
    crypto_hex(pub, hex);
    snprintf(line, sizeof(line), "CRYPTO PEER ADD py2new %s", hex);
    crypto_line(line);
    TEST_ASSERT_EQUAL_STRING("OK\r", tcp_transcript);
    TEST_ASSERT_TRUE(arq_crypto_peer_key("PY2NEW", pub) == 0);

    arq_crypto_fingerprint(pub, fp);
    snprintf(want, sizeof(want), "CRYPTO PEER PY2NEW %s\rOK\r", fp);
    crypto_line("CRYPTO PEER LIST");
    TEST_ASSERT_EQUAL_STRING(want, tcp_transcript);

    /* another key for the same station is refused, never written over */
    hex[0] = hex[0] == 'a' ? 'b' : 'a';
    snprintf(line, sizeof(line), "CRYPTO PEER ADD PY2NEW %s", hex);
    crypto_line(line);
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);

    crypto_line("CRYPTO PEER DEL PY2NEW");
    TEST_ASSERT_EQUAL_STRING("OK\r", tcp_transcript);
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2NEW", pub));
    crypto_line("CRYPTO PEER DEL PY2NEW");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
}

void test_crypto_peer_add_refuses_bad_lines(void)
{
    char line[200], hex[65];
    uint8_t pub[32];

    if (!arq_crypto_available())
        TEST_IGNORE_MESSAGE("no libsodium in this build");
    crypto_station();
    atomic_store(&ctl_client_local, true);
    memset(pub, 0x52, sizeof(pub));
    crypto_hex(pub, hex);

    const char *bad[] = {
        "CRYPTO PEER ADD PY2NEW",                                   /* no key */
        "CRYPTO PEER ADD PY2NEW 0011",                              /* short */
        "CRYPTO PEER ADD ../station %s",                            /* path */
        "CRYPTO PEER ADD PY2NEW %s EXTRA",                          /* extra word */
        "CRYPTO PEER ADD PY2NEW 0000000000000000000000000000000000000000000000000000000000000000",
        "CRYPTO PEER ADD PY2NEW zz52525252525252525252525252525252525252525252525252525252525252",
        "CRYPTO PEER DEL",
        "CRYPTO PEER",
        "CRYPTO PEERS LIST",
        "CRYPTO PEER ADD PY2NEWABCDEFGHIJKLMNOPQRST %s",             /* long call */
        "CRYPTO PEER ADD PY2NEW %s0",                               /* long key */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        snprintf(line, sizeof(line), bad[i], hex);
        crypto_line(line);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("WRONG\r", tcp_transcript, bad[i]);
    }
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2NEW", pub));
}

/* Trusting a key is a security decision on a port with no password: only a
 * client on this machine, or the host program in this process, may change
 * the trust list.  Reading it is open to any client. */
void test_crypto_peer_changes_only_from_this_machine(void)
{
    char line[160], hex[65];
    uint8_t pub[32];

    if (!arq_crypto_available())
        TEST_IGNORE_MESSAGE("no libsodium in this build");
    crypto_station();
    memset(pub, 0x52, sizeof(pub));
    crypto_hex(pub, hex);
    snprintf(line, sizeof(line), "CRYPTO PEER ADD PY2NEW %s", hex);

    atomic_store(&ctl_client_local, false);          /* a client on the LAN */
    crypto_line(line);
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
    TEST_ASSERT_EQUAL_INT(-1, arq_crypto_peer_key("PY2NEW", pub));
    crypto_line("CRYPTO PEER LIST");
    TEST_ASSERT_EQUAL_STRING("OK\r", tcp_transcript);

    /* the host program in this process */
    mock_net_status[CTL_TCP_PORT] = NET_LISTENING;
    TEST_ASSERT_EQUAL_INT(0, tnc_host_command(line));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_key("PY2NEW", pub));
    tnc_host_release();

    /* and back on the LAN: no removing it either */
    mock_net_status[CTL_TCP_PORT] = NET_CONNECTED;
    crypto_line("CRYPTO PEER DEL PY2NEW");
    TEST_ASSERT_EQUAL_STRING("WRONG\r", tcp_transcript);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_key("PY2NEW", pub));
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_peer_del("PY2NEW"));
}

/* The same-machine check reads the address the client came from. */
void test_crypto_loopback_is_this_machine(void)
{
    int lst = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    socklen_t al = sizeof(a);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT_EQUAL_INT(0, bind(lst, (struct sockaddr *)&a, sizeof(a)));
    TEST_ASSERT_EQUAL_INT(0, listen(lst, 1));
    TEST_ASSERT_EQUAL_INT(0, getsockname(lst, (struct sockaddr *)&a, &al));
    int c = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_EQUAL_INT(0, connect(c, (struct sockaddr *)&a, sizeof(a)));
    int s = accept(lst, NULL, NULL);
    TEST_ASSERT_TRUE(s >= 0);
    TEST_ASSERT_TRUE(fd_is_loopback(s));
    TEST_ASSERT_FALSE(fd_is_loopback(lst));         /* not connected: no peer */
    close(s); close(c); close(lst);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_bcast_disconnect_during_buffer_read);
    RUN_TEST(test_bcast_busy_port_identifies_endpoint_and_error);
    RUN_TEST(test_bcast_shutdown_no_client);
    RUN_TEST(test_bcast_shutdown_idle_client);
    RUN_TEST(test_bcast_shutdown_disconnected_client);
    RUN_TEST(test_bcast_shutdown_backpressured_send);
    RUN_TEST(test_data_client_connect_discards_stale_rx);
    /* Command parser tests */
    RUN_TEST(test_cmd_mycall);
    RUN_TEST(test_cmd_buffer_query_always_answers);
    RUN_TEST(test_cmd_mycall_registered_follows_ok);
    RUN_TEST(test_cmd_mycall_waits_for_arq_before_ok);
    RUN_TEST(test_cmd_mycall_answers_when_arq_wait_times_out);
    RUN_TEST(test_cmd_refused_mycall_does_not_wait);
    RUN_TEST(test_cmd_mycall_registers_every_callsign);
    RUN_TEST(test_cmd_mycall_does_not_register_dropped_secondaries);
    RUN_TEST(test_cmd_listen_on);
    RUN_TEST(test_cmd_listen_off);
    RUN_TEST(test_cmd_listen_off_reseeds_busy_floor_when_enabled);
    RUN_TEST(test_cmd_listen_off_mid_frame_still_releases);
    RUN_TEST(test_cmd_public_on);
    RUN_TEST(test_cmd_compression);
    RUN_TEST(test_cmd_cleantxbuffer);
    RUN_TEST(test_cmd_cleantxbuffer_submit_fails);
    RUN_TEST(test_tnc_send_cleantxbuffer);
    RUN_TEST(test_cmd_winlink_session);
    RUN_TEST(test_cmd_cwid_on_off);
    RUN_TEST(test_cmd_cwid_tells_the_arq);
    RUN_TEST(test_cmd_bare_cwid_is_the_state);
    RUN_TEST(test_cmd_cwid_bad_arg_is_wrong);
    RUN_TEST(test_cmd_cwid_lower_case_arg_is_ok);
    RUN_TEST(test_callsign_encodable);
    RUN_TEST(test_cmd_mycall_uncodable_primary_still_ok);
    RUN_TEST(test_cmd_connect_after_uncodable_mycall);
    RUN_TEST(test_cmd_refused_mycall_keeps_connect_state);
    RUN_TEST(test_split_words_limits);
    RUN_TEST(test_cmd_mycall_secondary_any_characters);
    RUN_TEST(test_cmd_mycall_needs_a_word_boundary);
    RUN_TEST(test_cmd_mycall_over_15_is_wrong);
    RUN_TEST(test_cmd_connect_with_ssids);
    RUN_TEST(test_cmd_connect_long_and_unusual_calls);
    RUN_TEST(test_cmd_connect_via_is_wrong);
    RUN_TEST(test_cmd_connect_rejects_extra_words_and_long_calls);
    RUN_TEST(test_cmd_cqframe_rejects_malformed);
    RUN_TEST(test_cmd_gateway);
    RUN_TEST(test_cmd_drivelevel);
    RUN_TEST(test_cmd_drivelevel_bad_is_wrong);
    RUN_TEST(test_cmd_listen_decides_on_the_whole_word);
    RUN_TEST(test_cmd_public_off);
    RUN_TEST(test_cmd_public_bad_arg_is_wrong);
    RUN_TEST(test_cmd_chat_off_and_bad_arg);
    RUN_TEST(test_cmd_tune_on);
    RUN_TEST(test_cmd_tune_on_fractional_level);
    RUN_TEST(test_cmd_tune_off);
    RUN_TEST(test_cmd_tune_query_reports_level);
    RUN_TEST(test_cmd_tune_refusal_is_not_ok);
    RUN_TEST(test_cmd_tune_missing_argument);
    RUN_TEST(test_cmd_tune_garbage_argument);
    RUN_TEST(test_cmd_mode_sets_listen_mode);
    RUN_TEST(test_cmd_mode_index_out_of_range);
    RUN_TEST(test_cmd_mode_negative_index);
    RUN_TEST(test_cmd_mode_busy_is_not_ok);
    RUN_TEST(test_cmd_mode_unsupported_mode_is_wrong);
    RUN_TEST(test_cmd_mode_query_reports_index_and_name);
    RUN_TEST(test_cmd_beaconmode_sets_reports_and_refuses);
    RUN_TEST(test_cmd_busydetect_on_off_and_query);
    RUN_TEST(test_cmd_busyreseed_on_off_and_query);
    RUN_TEST(test_cmd_busythreshold_set_and_query);
    RUN_TEST(test_cmd_busythreshold_rejects_bad_input);
    RUN_TEST(test_cmd_busy_timing_and_hysteresis_set_and_query);
    RUN_TEST(test_cmd_busy_timing_and_hysteresis_reject_bad_input);
    RUN_TEST(test_cmd_busy_switches_reject_bad_input);
    RUN_TEST(test_cmd_busy_pair_keeps_the_release_level);
    RUN_TEST(test_cmd_monitor_on);
    RUN_TEST(test_cmd_monitor_off);
    RUN_TEST(test_cmd_monitor_query_reports_on);
    RUN_TEST(test_cmd_monitor_query_reports_off);
    RUN_TEST(test_cmd_monitor_invalid_argument);
    RUN_TEST(test_cmd_monitor_second_letter_is_not_enough);
    RUN_TEST(test_cmd_monitor_on_is_case_insensitive);
    RUN_TEST(test_cmd_monitor_off_is_case_insensitive);
    RUN_TEST(test_cmd_monitor_prefix_is_not_matched);
    RUN_TEST(test_cmd_chat_on);
    RUN_TEST(test_cmd_bw500);
    RUN_TEST(test_cmd_bw2300);
    RUN_TEST(test_cmd_bw_invalid);
    RUN_TEST(test_cmd_retries);
    RUN_TEST(test_cmd_retries_with_equals);
    RUN_TEST(test_cmd_retries_with_spaced_equals);
    RUN_TEST(test_cmd_retries_not_a_number);
    RUN_TEST(test_cmd_retries_trailing_junk);
    RUN_TEST(test_cmd_callint_with_equals);
    RUN_TEST(test_cmd_connect);
    RUN_TEST(test_connect_on_a_live_link_is_wrong_even_for_the_same_peer);
    RUN_TEST(test_connect_while_the_session_lock_is_busy_uses_the_host_notice);
    RUN_TEST(test_connect_after_a_failed_disconnect_still_sees_the_live_link);
    RUN_TEST(test_connect_behind_an_accepted_end_can_redial_before_the_notice);
    RUN_TEST(test_connect_during_the_reply_to_a_peer_disconnect_can_redial);
    RUN_TEST(test_redial_after_tcp_client_left);
    RUN_TEST(test_redial_after_host_release);
    RUN_TEST(test_no_redial_after_failed_client_disconnect);
    RUN_TEST(test_no_redial_after_an_absorbed_disconnect);
    RUN_TEST(test_cmd_disconnect);
    RUN_TEST(test_cmd_cqframe);
    RUN_TEST(test_cmd_p2p);
    RUN_TEST(test_cmd_p2p_session);
    RUN_TEST(test_cmd_word_boundary_for_the_rest);
    RUN_TEST(test_cmd_extra_words_after_a_valid_command);
    RUN_TEST(test_cmd_unknown);
    RUN_TEST(test_cmd_submit_failure);
    RUN_TEST(test_cmd_abort);
    RUN_TEST(test_cmd_abort_submit_failure);
    RUN_TEST(test_cmd_version);
    RUN_TEST(test_cmd_ignorekissdcd);
    RUN_TEST(test_cmd_listen_cq);
    /* CALLINT command tests */
    RUN_TEST(test_cmd_callint_valid);
    RUN_TEST(test_cmd_callint_zero);
    RUN_TEST(test_cmd_callint_no_arg);
    RUN_TEST(test_cmd_callint_nonnumeric);
    RUN_TEST(test_cmd_callint_negative);
    RUN_TEST(test_process_control_bytes_multiline);
    RUN_TEST(test_process_control_bytes_crlf);
    RUN_TEST(test_process_control_bytes_crlf_split_and_lf_only);
    RUN_TEST(test_listener_binds_to_the_configured_address);
    RUN_TEST(test_process_control_bytes_overlong_line_is_dropped_whole);
    RUN_TEST(test_process_control_bytes_empty_lines_ignored);
    /* Status emitter tests */
    RUN_TEST(test_tnc_send_disconnected);
    RUN_TEST(test_tnc_send_pending);
    RUN_TEST(test_tnc_send_cancelpending);
    RUN_TEST(test_tnc_send_buffer);
    RUN_TEST(test_tnc_buffer_report_repeats_unchanged_backlog);
    RUN_TEST(test_tnc_buffer_pulse_only_for_a_stalled_inbound);
    RUN_TEST(test_tnc_send_sn);
    RUN_TEST(test_tnc_send_bitrate);
    RUN_TEST(test_tnc_send_connected);
    RUN_TEST(test_tnc_send_cqframe);
    RUN_TEST(test_tnc_send_registered);
    RUN_TEST(test_tnc_send_monitor);
    RUN_TEST(test_tnc_send_monitor_never_drops_a_line);
    /* Broadcast framing helper tests */
    RUN_TEST(test_broadcast_send_message_frames_or_refuses);
    RUN_TEST(test_broadcast_rx_frame_stores_taps_and_feeds_the_client);
    RUN_TEST(test_broadcast_rx_station_message_goes_up_whole);
    RUN_TEST(test_bcast_tx_station_message_takes_the_beacon_mode);
    RUN_TEST(test_bcast_rx_cmd_data_exact_size);
    RUN_TEST(test_bcast_rx_cmd_data_0x60_is_not_special);
    RUN_TEST(test_bcast_rx_cmd_data_short_lowercase_wrapped);
    RUN_TEST(test_bcast_rx_cmd_data_oversized_discarded);
    RUN_TEST(test_bcast_rx_vara_header_injected);
    RUN_TEST(test_bcast_rx_cmd_ax25_reply_cmd);
    RUN_TEST(test_bcast_rx_vara_long_payload_truncated);
    RUN_TEST(test_bcast_tx_cmd_data_full_frame);
    RUN_TEST(test_bcast_tx_vara_strips_header);
    RUN_TEST(test_bcast_vara_length_roundtrip);
    RUN_TEST(test_bcast_tx_modem_frame_command_passes_through_untouched);
    RUN_TEST(test_bcast_tx_same_frame_as_chat_is_truncated);
    RUN_TEST(test_bcast_tx_full_size_chat_is_still_wrapped);
    RUN_TEST(test_bcast_tx_full_size_cmd_data_is_framed);
    RUN_TEST(test_bcast_tx_lenprefix_ignores_reply_cmd_default);
    RUN_TEST(test_bcast_std_kiss_roundtrip);
    RUN_TEST(test_bcast_rx_cmd_data_vara_beacon_wrapped);
    RUN_TEST(test_bcast_short_cmd_data_is_framed);
    RUN_TEST(test_bcast_beacon_broadcast_type_nonzero_ext_wrapped);
    RUN_TEST(test_bcast_data_lenprefix_roundtrip);
    RUN_TEST(test_sn_query_is_always_answered);
    RUN_TEST(test_bitrate_query_is_always_answered);
    RUN_TEST(test_host_tnc_command_busy_while_a_tcp_client_is_attached);
    RUN_TEST(test_host_tnc_command_runs_a_control_line);
    RUN_TEST(test_host_tnc_release_is_a_client_leaving_once);
    RUN_TEST(test_host_tnc_cwid_on_is_the_holders);
    RUN_TEST(test_tnc_absorb_disconnect_due);
    RUN_TEST(test_cmd_disconnect_not_absorbed_right_after_connected);
    RUN_TEST(test_cmd_disconnect_not_absorbed_without_session);
    RUN_TEST(test_crypto_commands_are_wrong_without_a_backend);
    RUN_TEST(test_crypto_pubkey_reports_the_public_key_only);
    RUN_TEST(test_crypto_peer_add_list_del_from_this_machine);
    RUN_TEST(test_crypto_peer_add_refuses_bad_lines);
    RUN_TEST(test_crypto_peer_changes_only_from_this_machine);
    RUN_TEST(test_crypto_loopback_is_this_machine);
    return UNITY_END();
}
