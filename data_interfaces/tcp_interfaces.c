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
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif

#include "os_interop.h"
#if defined(_WIN32)
#include <mstcpip.h>   /* SIO_KEEPALIVE_VALS: after winsock2.h (os_interop.h) */
#endif

#include "tcp_interfaces.h"
#include "arq_tnc.h"
#include "arq_crypto.h"
#include <errno.h>
#include <string.h>
#include "ring_buffer_posix.h"
#include "net.h"
#include "arq.h"
#include "defines_modem.h"
#include "kiss.h"
#include "modem.h"
#include "mercury_cli.h"
#include "framer.h"
#include "hermes_log.h"
#include "radio_io.h"
#include "modem.h"
#include "message_store.h"
#include "mercury_version.h"
#include "cfg_utils.h"          /* the busy settings' ranges */

static pthread_t tid[7];
static bool tid_started[7];
static int arq_tcp_base_port_cfg = 0;
static int broadcast_tcp_port_cfg = 0;
/* Broadcast wire frame size.  Written by the control-port thread on a
 * listen-mode change and read by the broadcast client threads, so _Atomic. */
static _Atomic size_t broadcast_frame_size_cfg = 0;
/* SNR and bitrate are written by the ARQ FSM thread and read by the UI
 * publisher thread; use atomics to avoid a data race.  The float SNR is
 * stored as its raw IEEE-754 bit pattern in a uint32 atomic and
 * reinterpreted via memcpy on every load (no strict-aliasing violation). */
static _Atomic uint32_t last_sn_bits = 0;        /* float bits, relaxed */
static _Atomic uint32_t last_bitrate_sl = 0;
static _Atomic uint32_t last_bitrate_bps = 0;
/* The control port's outgoing lines, a byte ring (ring_buffer_posix) the
 * reactor thread empties on every pass.  A line is never dropped: a full ring
 * makes the writer wait (write_buffer), and each line goes in whole, under the
 * ring's lock, so lines never interleave.  It used to be a 256-line channel
 * that dropped what did not fit -- BUFFER, SN, MONITOR at once, host state
 * lines after 50 ms -- and a host that missed a BUFFER, a PTT edge or a
 * DISCONNECTED went out of step.  64 KB is some 3000 lines: full only when
 * the client stops reading.  Open from init to dispose:
 * before init a line is refused (the race of issue #200: a notifying thread
 * that saw the queue not yet there; tnc_queue_line_critical retries it). */
#define TNC_TXQ_SIZE (64 * 1024)
static uint8_t tnc_txq_storage[TNC_TXQ_SIZE];
static cbuf_handle_t tnc_txq = NULL;
static _Atomic bool tnc_txq_open = false;
/* A line into the ring; the unit test, which stubs the ring for the
 * broadcast plane, captures lines here instead. */
#ifndef TNC_TXQ_PUT
#define TNC_TXQ_PUT(q, data, len) write_buffer((q), (data), (len))
#endif
static atomic_int tnc_last_buffer_sent = -1;
static atomic_bool bcast_client_done = false;
/* A broadcast client is attached and its worker drains the RX ring, whose
 * records are a frame behind its uint16 length. */
static atomic_bool bcast_client_present = false;
#define BCAST_RX_REC_HDR 2
/* The mode a client's station messages (the beacon) go on: BEACONMODE, -1
 * for the listen mode.  DATAC16 by default: the most robust mode a compact
 * beacon fits that every running Mercury decodes (its control decoder). */
static _Atomic int bcast_beacon_mode = FREEDV_MODE_DATAC16;
/* The host program's tap on every broadcast frame decoded (broadcast_set_rx_tap). */
static void (*_Atomic bcast_rx_tap)(const uint8_t *frame, size_t len, int mode, float snr);   /* static: starts NULL (clang takes no NULL initializer here) */
static _Atomic uint8_t bcast_reply_cmd = CMD_DATA;

#if defined(MSG_NOSIGNAL)
#define HERMES_SEND_FLAGS MSG_NOSIGNAL
#else
#define HERMES_SEND_FLAGS 0
#endif

extern cbuf_handle_t data_tx_buffer_arq;
extern cbuf_handle_t data_rx_buffer_arq;

extern cbuf_handle_t data_tx_buffer_broadcast;
extern cbuf_handle_t data_rx_buffer_broadcast;

/* Must match the definition in common/mercury_engine.c: _Atomic, not
 * volatile.  This global is written from the termination signal handler and
 * polled by every worker loop; volatile orders nothing between threads, and
 * declaring the same object differently in different translation units is
 * undefined behaviour on top of that.  Plain assignment and test still work. */
extern _Atomic bool mercury_stop;

extern arq_info arq_conn;

/* TNC control-port pacing — runtime-configurable via [tnc] INI keys. */
static _Atomic uint64_t tnc_keepalive_interval_ms = 60000;
static _Atomic uint64_t tnc_buffer_report_interval_ms = 1000;
/* When the last BUFFER line was queued (monotonic_ms), for the repeat below. */
static _Atomic uint64_t tnc_last_buffer_ms = 0;

/* In a session, with bytes still to confirm and no BUFFER line for this long,
 * the count is said again.  A VARA client waits for BUFFER to fall before it
 * writes more, and gives up when none comes for a minute (Pat: "write:
 * buffer timeout").  Mercury said
 * BUFFER only when the count changed, and the carousel confirms a block's
 * bytes only once the whole block is through -- about 60 s of airtime, longer
 * on a lossy link: a 53 KB Winlink upload died at 1463 bytes after 93 s with
 * no BUFFER (#397, K7EK-10 at about 0 dB).  Counted from the last BUFFER of
 * any kind (tnc_send_buffer), so where they come more often nothing changes. */
#define TNC_BUFFER_REPEAT_MS 50000

bool tnc_buffer_report_due(int buffered, int last_reported, bool connected,
                           uint64_t now_ms, uint64_t last_sent_ms)
{
    if (buffered != last_reported)
        return true;
    return connected && buffered > 0 && now_ms - last_sent_ms >= TNC_BUFFER_REPEAT_MS;
}

/* BPQ32 closes a Winlink (CMS) session after about 120 of its timer ticks, 130
 * s on air, with no data either way and no BUFFER above 0 from the modem
 * (VARA.c resets its L4KILLTIMER on those; BUFFER 0 does not).  A station
 * receiving an upload has nothing of its own to confirm, so a stall in the
 * upload ended the session with the sender still on the link and 110 s left
 * on Mercury's own watchdog: K7EK-10, 19 Nov 2026, three uploads from KE9BPC
 * cut 129.6 s after their last delivered byte (#392).
 *
 * So while the peer's data is still on its way and nothing has passed for
 * TNC_BUFFER_REPEAT_MS, BUFFER goes to 1 and straight back to the true count.
 * The link's own watchdog still ends a dead session, and a session with
 * nothing arriving (an idle BBS user) keeps the host's idle timeout. */
static _Atomic uint64_t tnc_last_host_traffic_ms = 0;

bool tnc_buffer_pulse_due(int buffered, bool connected, bool rx_open,
                          uint64_t now_ms, uint64_t last_traffic_ms)
{
    return connected && rx_open && buffered == 0 &&
           now_ms >= last_traffic_ms && now_ms - last_traffic_ms >= TNC_BUFFER_REPEAT_MS;
}

void tnc_set_intervals(int keepalive_s, int buffer_report_ms)
{
    if (keepalive_s >= 5 && keepalive_s <= 600)
        atomic_store_explicit(&tnc_keepalive_interval_ms,
                              (uint64_t)keepalive_s * 1000ULL,
                              memory_order_relaxed);
    if (buffer_report_ms >= 100 && buffer_report_ms <= 10000)
        atomic_store_explicit(&tnc_buffer_report_interval_ms,
                              (uint64_t)buffer_report_ms,
                              memory_order_relaxed);
}

/* Winlink Express, in a P2P session, sends DISCONNECT 5 minutes after it
 * last wrote to the data port ("P2P session inactivity timeout"), however
 * much of that write the modem is still sending; BUFFER, PTT and SN lines do
 * not reset its timer.  A message that takes longer than that to send ends
 * the session and stays in the sender's Outbox, with VARA HF as with Mercury
 * (#392; bench, Winlink Express 1.8.6.0: the DISCONNECT at 5:00 sharp, 12.6
 * KB still queued).  Answered with OK and nothing else, Winlink carries on
 * ("Completed send", the next message).
 *
 * Winlink restarts the timer with every write, so each long message brings
 * its own DISCONNECT, and one taking over 10 minutes brings one every 300 s
 * (bench, PR #581: absorbing only the first ended sessions at message 2 of
 * 10, and a 100 KB message at its second).  Nor is "bytes still queued" the
 * test: three came with BUFFER 0, everything sent and the receiver's answer
 * not yet back.  Idle time alone tells them apart: in 112 DISCONNECTs every
 * timer one came 300 s or more after the host's last write, every real end
 * within 4.1 s of it (B2F ends right after a host's FF or FQ).
 *
 * Opt-in ([tnc] absorb_idle_disconnect_s, 0 = off): in a session, a
 * DISCONNECT that comes when the host has written nothing to the data port
 * for at least that long is answered OK and not acted on, as often as it
 * comes.  So is one that comes while a piece of the host's data is held
 * back from a full ARQ queue (held_payload, #590): the data socket is not
 * read meanwhile, so Winlink's write returned long before we read it, and
 * its timer runs from then while our idle time runs from our read.  A real
 * B2F end never comes with host data held, it follows the peer's answer.
 * Not bytes merely unread on the socket (FIONREAD): the reactor reads 128
 * bytes a pass, so a host's last write (B2F's FQ) with its DISCONNECT right
 * after is still partly unread when that DISCONNECT, a real end, is run
 * (rafael2k, #581 review).
 *
 * One within TNC_DISCONNECT_REPEAT_MS of the previous DISCONNECT goes
 * through, so a host (or operator) that means it is heard on the second
 * one; Winlink's own end sends a second within seconds, its timer ones are
 * 300 s apart.  Once one has gone through, none is absorbed for the rest of
 * the session: a DISCONNECT during that one's drain must still end it at
 * once.  ABORT always goes through.
 *
 * "In a session" is the host's view, from CONNECTED to DISCONNECTED, kept
 * here: the ARQ's own (arq_is_link_connected) takes the session lock, which
 * the event loop holds while it waits for this thread (#590). */
#define TNC_DISCONNECT_REPEAT_MS 60000
static _Atomic uint64_t tnc_absorb_idle_disconnect_ms = 0;
/* When the host last wrote to the data port, or the session came up
 * (monotonic_ms). */
static _Atomic uint64_t tnc_last_data_rx_ms = 0;
/* When the host last sent DISCONNECT in this session, 0 for none. */
static _Atomic uint64_t tnc_last_disconnect_ms = 0;
/* CONNECTED told the host, DISCONNECTED not yet. */
static _Atomic bool tnc_session_up = false;
/* A hangup or client release has gone to the ARQ for this session. */
static _Atomic bool tnc_disconnect_passed = false;
/* A piece of the host's data held back from the ARQ queue, as the reactor
 * last saw before running a control line; false for a line from
 * tnc_host_command. */
static _Atomic bool tnc_host_data_held = false;

/* A piece of the data client's stream the ARQ's payload bus had no room for
 * (arq_submit_tcp_payload: EAGAIN) during a call.  It is held, and the data
 * socket is not read again until it is queued: the kernel's receive window
 * then fills and the host's writes wait (TCP flow control).  Dropped instead, as before, a
 * 30 kB write lost 33 to 104 of its 128-byte pieces whenever the bus was
 * full, the host was never told, and the session waited for them for ever
 * (Go harness, CCIR Poor at 20-24 dB, 4 of 18 sessions).  Only the reactor
 * thread touches it. */
static uint8_t held_payload[TCP_BLOCK_SIZE];
static size_t  held_payload_len = 0;
static uint64_t held_payload_ticket = UINT64_MAX;

/* Is a piece of the host's data held back from a full ARQ queue (the data
 * socket unread meanwhile)?  Reactor thread only. */
static bool host_data_held(void)
{
    return held_payload_len > 0;
}

void tnc_set_absorb_idle_disconnect_s(int seconds)
{
    if (seconds == 0 ||
        (seconds >= TNC_ABSORB_IDLE_DISCONNECT_S_MIN && seconds <= TNC_ABSORB_IDLE_DISCONNECT_S_MAX))
        atomic_store(&tnc_absorb_idle_disconnect_ms, (uint64_t)seconds * 1000ULL);
}

bool tnc_absorb_disconnect_due(const tnc_absorb_state_t *s)
{
    if (s->idle_ms == 0 || !s->session_up || s->disconnect_passed)
        return false;
    if (s->last_disconnect_ms && s->now_ms - s->last_disconnect_ms < TNC_DISCONNECT_REPEAT_MS)
        return false;                     /* said again: meant */
    if (s->host_data_held)
        return true;                      /* the host's timer runs from its write */
    return s->now_ms >= s->last_data_rx_ms && s->now_ms - s->last_data_rx_ms >= s->idle_ms;
}

static ssize_t send_all(int socket_fd, const uint8_t *buffer, size_t len)
{
    size_t total_sent = 0;

    while (total_sent < len && !mercury_stop && !bcast_client_done)
    {
        ssize_t sent = send(socket_fd, (const char *)buffer + total_sent, len - total_sent, HERMES_SEND_FLAGS);
        if (sent < 0)
        {
            int err = sock_errno();
            if (err == SOCK_EINTR)
                continue;
            if (err == SOCK_EAGAIN || err == SOCK_EWOULDBLOCK)
            {
                hermes_usleep(20000);
                continue;
            }
            return -1;
        }
        if (sent == 0)
            return -1;
        total_sent += (size_t)sent;
    }

    return total_sent == len ? (ssize_t)total_sent : -1;
}

static int tnc_queue_line(const char *line)
{
    if (!line || !atomic_load_explicit(&tnc_txq_open, memory_order_acquire))
        return -1;
    size_t len = strlen(line);
    if (len == 0 || len > TNC_TXQ_SIZE)
        return -1;
    return TNC_TXQ_PUT(tnc_txq, (uint8_t *)line, len) == 0 ? 0 : -1;   /* waits while the ring is full */
}

/* Queue a line that the HOST NEEDS FOR CORRECTNESS, not just for display.
 *
 * tnc_queue_line() refuses a line only before the queue opens.  A host driving a transmitter interlock or a frequency scanner
 * (BPQ32 INTERLOCK, VARA-style scanning) decides whether the radio is busy
 * from PENDING / PTT ON / PTT OFF; a lost PTT ON leaves it believing we are
 * receiving while we are keyed, and it will hand the antenna to another port
 * on top of us.  So a state line retries briefly across that start-up race
 * (issue #200), and if it still fails says so loudly. */
#define TNC_CRITICAL_RETRIES   10
#define TNC_CRITICAL_SLEEP_US  5000   /* 10 x 5 ms = 50 ms worst case */

static int tnc_queue_line_critical(const char *line)
{
    /* At shutdown the queue is closed on purpose, and the host has been told
     * what it needs (tell_host_before_closing): not an error. */
    if (mercury_stop && !atomic_load_explicit(&tnc_txq_open, memory_order_acquire))
        return -1;
    for (int i = 0; i < TNC_CRITICAL_RETRIES; i++)
    {
        if (tnc_queue_line(line) == 0)
            return 0;
        hermes_usleep(TNC_CRITICAL_SLEEP_US);
    }
    /* The queued line ends in "\r"; echoing it verbatim into the log makes the
     * terminal overwrite the start of the message (that stray "\r" is what
     * turns the report into "' — the TNC channel stayed full...").  Strip CR/LF
     * so the diagnostic is actually readable. */
    char clean[64] = {0};
    if (line)
    {
        size_t len = strlen(line);
        if (len >= sizeof(clean))
            len = sizeof(clean) - 1;
        memcpy(clean, line, len);
        while (len > 0 && (clean[len - 1] == '\r' || clean[len - 1] == '\n'))
            clean[--len] = '\0';
    }
    HLOGE("tcp-ctl", "DROPPED host state notification '%s' — the TNC queue "
          "was not open for %d ms; a host relying on this for interlock or "
          "scanning is now out of sync",
          clean, (TNC_CRITICAL_RETRIES * TNC_CRITICAL_SLEEP_US) / 1000);
    return -1;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static int set_nonblocking(int fd)
{
    if (fd < 0)
        return -1;
    return sock_set_nonblocking(fd);
}

static char tnc_bind_address[64] = "";

void tnc_set_bind_address(const char *addr)
{
    snprintf(tnc_bind_address, sizeof(tnc_bind_address), "%s", addr ? addr : "");
}

/* local_addr's address: the configured one, or every interface.  -1 when it does not parse. */
static int tnc_bind_sockaddr(struct sockaddr_in *local_addr, const char *tag)
{
    if (tnc_bind_address[0] == '\0')
    {
        local_addr->sin_addr.s_addr = htonl(INADDR_ANY);
        return 0;
    }
    if (inet_pton(AF_INET, tnc_bind_address, &local_addr->sin_addr) != 1)
    {
        HLOGE(tag, "bind_address \"%s\" is not an IPv4 address; not listening", tnc_bind_address);
        return -1;
    }
    return 0;
}

static int open_listener_socket(int port, int port_type, const char *tag)
{
    int fd;
    struct sockaddr_in local_addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    if (sock_reuse_listen_addr(fd) < 0)
    {
        SOCK_CLOSE(fd);
        return -1;
    }

    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sin_family = AF_INET;
    if (tnc_bind_sockaddr(&local_addr, tag) < 0)
    {
        SOCK_CLOSE(fd);
        return -1;
    }
    local_addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
    {
        char ip[INET_ADDRSTRLEN] = "?";
        int e = sock_errno();   /* WSAGetLastError() on Windows */
        inet_ntop(AF_INET, &local_addr.sin_addr, ip, sizeof(ip));
        HLOGE(tag, "bind %s:%d failed: %s (%d)", ip, port, strerror(e), e);
        SOCK_CLOSE(fd);
        return -1;
    }
    if (listen(fd, 1) < 0)
    {
        SOCK_CLOSE(fd);
        return -1;
    }
    if (set_nonblocking(fd) < 0)
    {
        SOCK_CLOSE(fd);
        return -1;
    }

    net_set_status(port_type, NET_LISTENING);
    HLOGI(tag, "Listening on TCP port %d", port);
    return fd;
}

/* BUFFER's figure: the queue plus the carousel's unconfirmed bytes, as the
 * FSM's own reports count it.  Not arq_get_runtime_snapshot(): it takes the
 * session lock, which the event loop holds while it waits for this thread
 * to drain received bytes (arq_call_in_progress). */
static int arq_buffered_bytes_snapshot(void)
{
    int buffered = arq_buffer_bytes_nowait();
    return buffered < 0 ? 0 : buffered;
}

/* Whether the link is connected, as last known when the session lock is
 * busy (arq_link_connected_now). */
static bool link_connected_cached(void)
{
    static bool connected = false;
    (void)arq_link_connected_now(&connected);
    return connected;
}

/* "NAME 20", and also "NAME=20" / "NAME = 20": BPQ32 passes a port's init
 * lines to the TNC verbatim, and a station's RETRIES=20 was answered WRONG
 * with nothing in the log to show it.  Only a whole integer counts. */
static bool parse_int_command(const char *buffer, const char *name, int *out)
{
    size_t n = strlen(name);
    if (strncmp(buffer, name, n) != 0)
        return false;
    const char *p = buffer + n;
    if (*p != ' ' && *p != '\t' && *p != '=')
        return false;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '=')
        p++;
    while (*p == ' ' || *p == '\t')
        p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p)
        return false;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
        end++;
    if (*end != '\0' || v < INT_MIN || v > INT_MAX)
        return false;
    *out = (int)v;
    return true;
}

/* Commands answered WRONG so far: how tnc_host_command, which gets no
 * reply, tells a rejected line. */
static atomic_uint wrong_replies = 0;

/* Answer WRONG, and say so in the log: the host may never show it. */
static void reply_wrong(const char *command)
{
    atomic_fetch_add(&wrong_replies, 1);
    HLOGW("tcp-ctl", "Command rejected (WRONG): %s", command);
    tcp_write(CTL_TCP_PORT, (uint8_t *)"WRONG\r", 6);
}

/* The arguments of command NAME, or NULL when BUFFER is not that command.
 * A whole-word match: "LISTEN ON" is LISTEN, "LISTENING" is not.  Prefix
 * matching with strncmp alone sent any line that merely started with a
 * command's name to that command's handler. */
static const char *command_args(const char *buffer, const char *name)
{
    size_t n = strlen(name);
    if (strncmp(buffer, name, n) != 0)
        return NULL;
    if (buffer[n] != '\0' && buffer[n] != ' ' && buffer[n] != '\t')
        return NULL;
    return buffer + n;
}

/* The busy detector's settings as BUSYTHRESHOLD, BUSYHYSTERESIS,
 * BUSYDEBOUNCE and BUSYHANG take them: whole numbers, already checked against
 * the ini's ranges. */
static void busy_set_threshold(long db)  { modem_set_busy_threshold_db((float)db); }
static long busy_get_threshold(void)     { return lrintf(modem_get_busy_threshold_db()); }
static void busy_set_hysteresis(long db) { modem_set_busy_hysteresis_db((float)db); }
static long busy_get_hysteresis(void)    { return lrintf(modem_get_busy_hysteresis_db()); }
static void busy_set_debounce(long ms)   { modem_set_busy_on_debounce_ms((uint32_t)ms); }
static long busy_get_debounce(void)      { return (long)modem_get_busy_on_debounce_ms(); }
static void busy_set_hang(long ms)       { modem_set_busy_hang_ms((uint32_t)ms); }
static long busy_get_hang(void)          { return (long)modem_get_busy_hang_ms(); }

#define CMD_MAX_WORDS 8

/* Split LINE into at most CMD_MAX_WORDS words of fewer than
 * ARQ_EVENT_TEXT_MAX characters.  Returns the number of words, or -1 when
 * there are more words than that or one is too long: positional sscanf
 * read the words it wanted and ignored the rest, so "CONNECT A B VIA C"
 * connected A to B direct and answered OK. */
static int split_words(const char *line, char words[][ARQ_EVENT_TEXT_MAX])
{
    int count = 0;
    const char *p = line;
    for (;;)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (*p == '\0')
            return count;
        size_t len = strcspn(p, " \t\r\n");
        if (count == CMD_MAX_WORDS || len >= ARQ_EVENT_TEXT_MAX)
            return -1;
        memcpy(words[count], p, len);
        words[count][len] = '\0';
        count++;
        p += len;
    }
}

/* A single base-10 whole word parsed into OUT; false on an empty or
 * non-numeric word (a trailing "x" or a second word is a mismatch, not a
 * number: positional sscanf stopped at the digits and ignored the rest). */
static bool single_int_word(const char *word, long *out)
{
    char *end = NULL;
    long v = strtol(word, &end, 10);
    if (end == word || *end != '\0')
        return false;
    *out = v;
    return true;
}

/* Can CALL go on the air as the SENDING station's callsign?  A CALL and a
 * CQ carry it arithmetic-coded over an alphabet of A-Z, 0-9 and '-' (arith.c;
 * lower case is folded first); any other character fails to encode.  The
 * code takes 10 bytes for 13 or 14 characters and 11 for 15, so a CALL
 * (10 bytes for it, ARQ_CONNECT_SRC_MAX_ENCODED) carries at most 14 and a CQ
 * (13, ARQ_CQ_SRC_MAX_ENCODED) all 15.  Measured with arith.c itself.
 *
 * Long station names and any SSID pass.  A called station or a secondary
 * callsign goes as a CRC16 and has no alphabet. */
#define CALL_FRAME_MAX_CALLSIGN 14
#define CQ_FRAME_MAX_CALLSIGN   15

/* Set by MYCALL when the primary it took cannot be coded into a CALL, so a
 * CONNECT after it answers WRONG instead of OK and then sending nothing
 * (arq_fsm.c skips a CALL that fails to build).  Kept here, set before
 * MYCALL's OK, rather than read back from the ARQ layer: MYCALL reaches that
 * through a queue, and a CONNECT sent right behind it would be checked
 * against the previous callsign.  False until a MYCALL says otherwise, so a
 * callsign set only in the ini is not checked, as before. */
static atomic_bool mycall_cannot_call = false;

/* How long MYCALL's OK waits for the ARQ layer to take the callsigns. */
#define MYCALL_APPLY_WAIT_MS 1000
static bool callsign_encodable(const char *call, size_t max_len)
{
    size_t n = strlen(call);
    if (n < 1 || n > max_len)
        return false;
    for (size_t i = 0; i < n; i++)
    {
        char c = call[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

/* ---- CRYPTO: encryption keys from the host program (#732) ----------------
 *
 * Read-only lines (CRYPTO PUBKEY, CRYPTO PEER LIST) show public keys only and
 * are answered to any client.  The lines that change which stations are
 * trusted (CRYPTO PEER ADD|DEL) are a security decision on a port with no
 * password: they are taken only from this machine -- a client on loopback, or
 * the host program in this process (tnc_host_command). */

/* The control client connected over loopback.  Set at its accept, cleared
 * when it leaves. */
static atomic_bool ctl_client_local = false;
/* Defined with the host program's slot, below. */
static atomic_bool host_holds_tnc;

static bool fd_is_loopback(int fd)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);

    if (getpeername(fd, (struct sockaddr *)&ss, &sl) != 0)
        return false;
    if (ss.ss_family == AF_INET)
    {
        const uint8_t *a = (const uint8_t *)&((struct sockaddr_in *)&ss)->sin_addr;
        return a[0] == 127;
    }
    if (ss.ss_family == AF_INET6)
    {
        /* ::1, or ::ffff:127.x.y.z */
        static const uint8_t lo[16] = { [15] = 1 };
        static const uint8_t v4map[12] = { [10] = 0xff, [11] = 0xff };
        const uint8_t *a = (const uint8_t *)&((struct sockaddr_in6 *)&ss)->sin6_addr;
        return memcmp(a, lo, 16) == 0 ||
               (memcmp(a, v4map, 12) == 0 && a[12] == 127);
    }
    return false;
}

static bool control_client_is_local(void)
{
    return atomic_load(&host_holds_tnc) || atomic_load(&ctl_client_local);
}

static int send_peer_line(const char *callsign, const char *fingerprint, void *ctx)
{
    char line[64];
    int n;

    (void)ctx;
    n = snprintf(line, sizeof(line), "CRYPTO PEER %s %s\r", callsign, fingerprint);
    if (n > 0 && (size_t)n < sizeof(line))
        tcp_write(CTL_TCP_PORT, (uint8_t *)line, (size_t)n);
    return 0;
}

/* The width of a %s that reads WORD[] whole: one byte short of its size. */
#define CRYPTO_STR(x) #x
#define CRYPTO_WIDTH(n) CRYPTO_STR(n)
/* A literal, as a scanf width must be; it has to follow the key's length. */
#define CRYPTO_HEX_WORD 65
_Static_assert(CRYPTO_HEX_WORD == ARQ_CRYPTO_KEY_HEXLEN + 1,
               "CRYPTO_HEX_WORD reads one hex digit more than a key has");

/* CRYPTO PUBKEY | CRYPTO PEER LIST | CRYPTO PEER ADD <CALL> <hex> |
 * CRYPTO PEER DEL <CALL>.  True when answered OK (or with its reply line).
 * What a key looks like is arq_crypto's business: this only routes. */
static bool crypto_command(const char *args, const char *received)
{
    /* One byte more than arq_crypto takes for each word, so a longer one is
     * read long enough to be refused there, never cut down to fit. */
    char sub[8] = "", op[8] = "", extra[2] = "";
    char call[ARQ_CRYPTO_CALL_BUF + 1] = "";
    char hex[CRYPTO_HEX_WORD + 1] = "";
    int n = sscanf(args, " %7s %7s %" CRYPTO_WIDTH(ARQ_CRYPTO_CALL_BUF) "s %"
                   CRYPTO_WIDTH(CRYPTO_HEX_WORD) "s %1s", sub, op, call, hex, extra);

    /* Without libsodium there is no encryption to set up: every line is
     * WRONG, as before these commands existed. */
    if (!arq_crypto_available())
        return false;

    if (n == 1 && !strcmp(sub, "PUBKEY"))
    {
        char key[ARQ_CRYPTO_KEY_HEXLEN + 1];
        char line[sizeof("CRYPTO PUBKEY \r") + ARQ_CRYPTO_KEY_HEXLEN];

        if (arq_crypto_station_pubkey_hex(key) != 0)
        {
            tcp_write(CTL_TCP_PORT, (uint8_t *)"CRYPTO NOKEY\r", 13);
            return true;
        }
        int len = snprintf(line, sizeof(line), "CRYPTO PUBKEY %s\r", key);
        tcp_write(CTL_TCP_PORT, (uint8_t *)line, (size_t)len);
        return true;
    }

    if (strcmp(sub, "PEER") != 0)
        return false;

    if (n == 2 && !strcmp(op, "LIST"))
    {
        if (arq_crypto_peer_list(send_peer_line, NULL) < 0)
            return false;
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return true;
    }

    bool add = (n == 4 && !strcmp(op, "ADD"));
    bool del = (n == 3 && !strcmp(op, "DEL"));
    if (!add && !del)
        return false;

    if (!control_client_is_local())
    {
        HLOGW("tcp-ctl", "%s: refused, trusted keys change only from this machine", received);
        return false;
    }

    int rc = add ? arq_crypto_peer_add_hex(call, hex) : arq_crypto_peer_del(call);
    if (rc == -2)
        HLOGW("tcp-ctl", "%s: refused, %s already has a key file (CRYPTO PEER DEL it first)",
              received, call);
    if (rc != 0)
        return false;
    tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
    return true;
}

/* Explicit hangups and a departing client take the same queue.
 * Only a command accepted by the ARQ lets a redial pass CONNECTED. */
static bool submit_disconnect(arq_cmd_type_t type)
{
    arq_cmd_msg_t cmd = { .type = type };
    if (arq_submit_tcp_cmd(&cmd) != 0)
        return false;
    atomic_store(&tnc_disconnect_passed, true);
    return true;
}

static void execute_control_command(char *buffer)
{
    arq_cmd_msg_t cmd;

    if (!buffer)
        return;

    HLOGI("tcp-ctl", "Command received: %s", buffer);
    /* Some handlers tokenize buffer in place (MYCALL); keep the line as sent
     * for reply_wrong(). */
    char received[128];
    snprintf(received, sizeof(received), "%s", buffer);

    if (command_args(buffer, "MYCALL"))
    {
        /* VARA-style: MYCALL PRIMARY [SECONDARY1 SECONDARY2 ...]
         * First token sets the primary callsign (clears any previous secondaries).
         * Remaining space-separated tokens are added as secondary callsigns. */
        char tmp[256];
        strncpy(tmp, buffer + strlen("MYCALL"), sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';

        char *saveptr = NULL;
        char *tok = strtok_r(tmp, " \t\r\n", &saveptr);
        if (!tok)
        {
            reply_wrong(received);
            return;
        }
        /* A primary longer than 15 characters used to be cut short, which
         * named a different station; it is WRONG now, as it is for CONNECT
         * and CQFRAME.  Up to 15 it is taken whole. */
        if (strlen(tok) > CALLSIGN_MAX_SIZE - 1)
        {
            HLOGW("tcp-ctl", "MYCALL %s: a callsign may be at most %d characters",
                  tok, CALLSIGN_MAX_SIZE - 1);
            reply_wrong(received);
            return;
        }
        /* The primary is what this station's CALLs carry.  One that cannot be
         * coded still answers calls (an ACCEPT carries only CRC16s), so it is
         * taken as before, but the log says why its own calls will fail. */
        bool cannot_call = !callsign_encodable(tok, CALL_FRAME_MAX_CALLSIGN);
        if (cannot_call)
            HLOGW("tcp-ctl", "MYCALL %s: this station can answer calls but not "
                  "make them: a CALL carries only A-Z, 0-9 and '-', at most %d "
                  "characters", tok, CALL_FRAME_MAX_CALLSIGN);

        /* Primary callsign */
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SET_CALLSIGN;
        snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", tok);
        /* Kept for the REGISTERED notification below: the secondary loop
         * reuses cmd, and strtok_r advances past this token. */
        char primary_call[sizeof(cmd.arg0)];
        snprintf(primary_call, sizeof(primary_call), "%s", tok);
        if (arq_submit_tcp_cmd(&cmd) != 0)
        {
            reply_wrong(received);
            return;
        }
        /* Only once the primary is taken: a refused MYCALL changes nothing. */
        atomic_store(&mycall_cannot_call, cannot_call);

        /* Secondary callsigns (remaining tokens).  Accepted ones are kept so
         * each can be acknowledged below: "REGISTERED <Call>" is per call
         * sign in VARA, and Mercury answers for every one of these. */
        char accepted_secondaries[CALLSIGN_MAX_SECONDARY][CALLSIGN_MAX_SIZE];
        int  accepted_count = 0;
        while ((tok = strtok_r(NULL, " \t\r\n", &saveptr)) != NULL)
        {
            memset(&cmd, 0, sizeof(cmd));
            cmd.type = ARQ_CMD_ADD_SECONDARY_CALLSIGN;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", tok);
            if (arq_submit_tcp_cmd(&cmd) != 0)  /* best-effort; overflow is logged in arq.c */
                continue;
            if (accepted_count < CALLSIGN_MAX_SECONDARY)
                snprintf(accepted_secondaries[accepted_count++],
                         CALLSIGN_MAX_SIZE, "%s", tok);
        }

        /* The callsigns reach the ARQ layer through its command queue, but a
         * host takes OK and REGISTERED to mean they are set: Pat and the
         * tests ask CWID right after, and its answer needs the callsign.
         * Answered first, that CWID read the previous one, empty at startup,
         * and said OFF (#818).  Bounded: a command thread held up by
         * something else delays the reply by at most this much, and then it
         * goes out as before. */
        if (!arq_wait_tcp_cmds_handled(MYCALL_APPLY_WAIT_MS))
            HLOGW("tcp-ctl", "MYCALL %s: answered before the ARQ layer applied it "
                  "(no reply from its command thread in %d ms)",
                  primary_call, MYCALL_APPLY_WAIT_MS);
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);

        /* REGISTERED is emitted here, on this thread, rather than from the ARQ
         * event loop: OK goes straight out through tcp_write() while queued
         * lines are flushed by the TNC writer thread, so a REGISTERED produced
         * over there could reach the host BEFORE this OK -- the more secondary
         * callsigns MYCALL carries, the wider that window gets.  Sending it
         * after the write makes the order documented in docs/TNC.md hold by
         * construction instead of by timing. */
        tnc_send_registered(primary_call);
        /* One line per callsign the station now answers for.  Only the ones
         * the ARQ layer actually took: past CALLSIGN_MAX_SECONDARY it drops
         * them, and claiming a registration we did not accept would leave the
         * host addressing a callsign we will never answer. */
        for (int i = 0; i < accepted_count; i++)
            tnc_send_registered(accepted_secondaries[i]);
        /* then VARA's station status, as VARA does; with [crypto] off none,
         * so a host sees exactly what it saw before encryption existed */
        if (arq_crypto_mode() != ARQ_CRYPTO_OFF)
            tnc_send_crypto_status();
        return;
    }

    if (command_args(buffer, "LISTEN"))
    {
        /* LISTEN ON | LISTEN OFF | LISTEN CQ (taken as ON).  The whole
         * word: deciding on its second letter took "LISTEN NO" for ON. */
        memset(&cmd, 0, sizeof(cmd));
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) == 2)
        {
            if (!strcmp(words[1], "ON") || !strcmp(words[1], "CQ"))
                cmd.type = ARQ_CMD_LISTEN_ON;
            else if (!strcmp(words[1], "OFF"))
                cmd.type = ARQ_CMD_LISTEN_OFF;
        }
        /* A scanning host (BPQ32) sends LISTEN OFF at every hop.  If a CALL
         * is half received at that moment, nothing else would show it is
         * lost: say so, with no session up (a LISTEN OFF in a session is
         * logged by the ARQ layer).  The LISTEN OFF itself drops it: the
         * decoders are flushed when listening ends with no session after. */
        const char *inflight_mode = NULL;
        uint64_t inflight_ms = 0;
        if (cmd.type == ARQ_CMD_LISTEN_OFF && !link_connected_cached() &&
            modem_rx_frame_in_flight(&inflight_mode, &inflight_ms))
            HLOGI("tcp-ctl", "LISTEN OFF %.1f s into a %s frame not yet decoded: "
                  "LISTEN OFF drops it (or it was noise)",
                  (double)inflight_ms / 1000.0, inflight_mode ? inflight_mode : "?");
        /* Each hop starts with LISTEN OFF, and Mercury is told nothing else
         * of it: the busy detector's floor belongs to the channel it left.
         * Re-seeding is the operator's choice (BUSYRESEED). */
        if (cmd.type == ARQ_CMD_LISTEN_OFF && modem_get_busy_reseed_on_hop())
            modem_busy_channel_changed();
        if (cmd.type != ARQ_CMD_NONE && arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    /* Match "MONITOR" exactly, or "MONITOR <arg>" -- not any command whose
     * name merely starts with it ("MONITORING" must not be caught here).
     * The argument is one whole word, case-insensitive, and nothing may
     * follow it: "MONITOR ON junk" used to be taken as ON. */
    if (command_args(buffer, "MONITOR"))
    {
        /* VARA-style passive monitor: decode every mode and report each frame.
         * MONITOR ON / MONITOR OFF toggle it; MONITOR alone reports the state.
         * The mode is read-only with respect to the link -- the monitor
         * decoders never feed the ARQ FSM, so nothing is ACKed or keyed. */
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        int n = split_words(buffer, words);
        if (n == 1)
        {
            bool on = modem_get_monitor_enabled();
            tcp_write(CTL_TCP_PORT, (uint8_t *)(on ? "MONITOR ON\r" : "MONITOR OFF\r"),
                      on ? 11 : 12);
        }
        else if (n == 2 &&
                 (!strcasecmp(words[1], "ON") || !strcasecmp(words[1], "OFF")))
        {
            /* Case-insensitive whole-word match, not the second letter. */
            modem_set_monitor_enabled(!strcasecmp(words[1], "ON"));
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        }
        else
        {
            reply_wrong(received);
        }
        return;
    }

    /* BUSYDETECT ON|OFF  -- the channel-busy detector (ini busy_detect);
     * BUSYRESEED ON|OFF  -- its new noise floor at each scan hop (ini
     * busy_reseed_on_hop).  Bare, each reports its state.  Neither is saved:
     * the ini sets them again at the next start. */
    {
        static const struct {
            const char *name;
            void      (*set)(bool);
            bool      (*get)(void);
        } busy_switches[] = {
            { "BUSYDETECT", modem_set_busy_detect_enabled, modem_get_busy_detect_enabled },
            { "BUSYRESEED", modem_set_busy_reseed_on_hop,  modem_get_busy_reseed_on_hop  },
        };
        for (size_t k = 0; k < sizeof(busy_switches) / sizeof(busy_switches[0]); k++)
        {
            const char *busy_args = command_args(buffer, busy_switches[k].name);
            if (!busy_args)
                continue;
            char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
            int n = split_words(buffer, words);
            if (n == 2 &&
                (!strcasecmp(words[1], "ON") || !strcasecmp(words[1], "OFF")))
            {
                busy_switches[k].set(!strcasecmp(words[1], "ON"));
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            }
            else if (n == 1)
            {
                char reply[32];
                int rn = snprintf(reply, sizeof(reply), "%s %s\r", busy_switches[k].name,
                                  busy_switches[k].get() ? "ON" : "OFF");
                tcp_write(CTL_TCP_PORT, (uint8_t *)reply, (size_t)rn);
            }
            else
                reply_wrong(received);
            return;
        }
    }

    /* BUSYTHRESHOLD <dB>   -- the busy detector's threshold (ini
     *                         busy_threshold_db);
     * BUSYHYSTERESIS <dB>  -- how far under it the channel must fall to clear
     *                         (ini busy_hysteresis_db);
     * BUSYDEBOUNCE <ms>    -- how long the peak must stay over the threshold
     *                         to read busy (ini busy_on_debounce_ms);
     * BUSYHANG <ms>        -- how long under the release level to clear (ini
     *                         busy_hang_ms).
     * Whole numbers in the ini's ranges; bare, each reports its value.  Not
     * saved, as BUSYDETECT: the ini sets them again at the next start.
     * BUSYTHRESHOLD and BUSYHYSTERESIS also keep the release level, the
     * threshold less the hysteresis, at CFG_BUSY_RELEASE_DB_MIN or more,
     * against the other's current value: under it plain noise can hold BUSY
     * for good.  So a host lowers the hysteresis before the threshold, and
     * raises the threshold before the hysteresis. */
    {
        static const struct {
            const char *name;
            long        min, max;
            void      (*set)(long);
            long      (*get)(void);
        } busy_values[] = {
            { "BUSYTHRESHOLD",  CFG_BUSY_THRESHOLD_DB_MIN,  CFG_BUSY_THRESHOLD_DB_MAX,
              busy_set_threshold,  busy_get_threshold  },
            { "BUSYHYSTERESIS", CFG_BUSY_HYSTERESIS_DB_MIN, CFG_BUSY_HYSTERESIS_DB_MAX,
              busy_set_hysteresis, busy_get_hysteresis },
            { "BUSYDEBOUNCE",   CFG_BUSY_ON_DEBOUNCE_MS_MIN, CFG_BUSY_ON_DEBOUNCE_MS_MAX,
              busy_set_debounce,   busy_get_debounce   },
            { "BUSYHANG",       CFG_BUSY_HANG_MS_MIN,       CFG_BUSY_HANG_MS_MAX,
              busy_set_hang,       busy_get_hang       },
        };
        for (size_t k = 0; k < sizeof(busy_values) / sizeof(busy_values[0]); k++)
        {
            if (!command_args(buffer, busy_values[k].name))
                continue;
            char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
            int n = split_words(buffer, words);
            if (n == 1)
            {
                char reply[40];
                int rn = snprintf(reply, sizeof(reply), "%s %ld\r", busy_values[k].name,
                                  busy_values[k].get());
                tcp_write(CTL_TCP_PORT, (uint8_t *)reply, (size_t)rn);
                return;
            }
            long v;
            bool ok = n == 2 && single_int_word(words[1], &v) &&
                      v >= busy_values[k].min && v <= busy_values[k].max;
            if (ok && busy_values[k].set == busy_set_threshold)
                ok = cfg_busy_release_ok(v, busy_get_hysteresis());
            else if (ok && busy_values[k].set == busy_set_hysteresis)
                ok = cfg_busy_release_ok(busy_get_threshold(), v);
            if (ok)
            {
                busy_values[k].set(v);
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            }
            else
                reply_wrong(received);
            return;
        }
    }

    if (command_args(buffer, "PUBLIC"))
    {
        /* PUBLIC ON | PUBLIC OFF.  Anything else used to be taken as OFF
         * and answered OK. */
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SET_PUBLIC;
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 2 ||
            (strcmp(words[1], "ON") && strcmp(words[1], "OFF")))
        {
            reply_wrong(received);
            return;
        }
        cmd.flag = !strcmp(words[1], "ON");
        if (arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    /* ENCRYPT OFF: for clients that already encrypt end to end (NNCP), skip
     * the session handshake and the per-record overhead.  Applies to calls
     * made and answered while this client stays connected.  Refused in
     * required mode, where a clear session is never allowed.  After OK comes
     * VARA's station status for what is now in effect: ENCRYPTION READY, or
     * ENCRYPTION DISABLED -- also on a station with [crypto] off, where ON
     * changes nothing.  With [crypto] on the same line follows REGISTERED
     * unasked, as VARA sends it (tnc_send_crypto_status); ENCRYPT itself is
     * Mercury's own. */
    const char *enc = command_args(buffer, "ENCRYPT");
    if (enc && *enc)
    {
        int rc = -1;
        char arg[16] = "", extra[2] = "";

        if (sscanf(enc, " %15s %1s", arg, extra) == 1)
        {
            if (!strcmp(arg, "OFF"))
                rc = arq_crypto_set_client_off(true);
            else if (!strcmp(arg, "ON"))
                rc = arq_crypto_set_client_off(false);
        }
        if (rc == 0)
        {
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            /* Through the line queue, as the status after REGISTERED goes: the
             * two stay in order, so the last one a host reads is what is in
             * effect.  Written straight out, it could pass a REGISTERED's
             * status still queued, and READY came after DISABLED. */
            tnc_send_crypto_status();
        }
        else
            tcp_write(CTL_TCP_PORT, (uint8_t *)"WRONG\r", 6);
        return;
    }

    const char *crypto = command_args(buffer, "CRYPTO");
    if (crypto)
    {
        if (!crypto_command(crypto, received))
            reply_wrong(received);
        return;
    }

    const char *comp = command_args(buffer, "COMPRESSION");
    if (comp)
    {
        /* VARA's: OFF, or TEXT (ON is the same) or FILES, one coder here for
         * both.  From the next CONNECT, for both directions of the session;
         * a call we answer follows its caller's.  Any other argument is OK
         * and changes nothing: hosts send it at start ("COMPRESSION 1" from
         * BPQ32).  "COMPRESSIONX" is not the command. */
        char arg[8] = "", extra[2] = "";
        if (sscanf(comp, " %7s %1s", arg, extra) == 1)
        {
            if (!strcmp(arg, "OFF"))
                arq_compression_set_host(false);
            else if (!strcmp(arg, "ON") || !strcmp(arg, "TEXT") || !strcmp(arg, "FILES"))
                arq_compression_set_host(true);
        }
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    if (command_args(buffer, "CHAT"))
    {
        /* CHAT ON implies LISTEN ON (VARA compatibility).
         * CHAT OFF is a no-op — Mercury does not limit idle loops.
         * Anything else is WRONG; it used to be answered OK as CHAT OFF. */
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 2 ||
            (strcmp(words[1], "ON") && strcmp(words[1], "OFF")))
        {
            reply_wrong(received);
            return;
        }
        if (!strcmp(words[1], "ON"))
        {
            memset(&cmd, 0, sizeof(cmd));
            cmd.type = ARQ_CMD_LISTEN_ON;
            if (arq_submit_tcp_cmd(&cmd) == 0)
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            else
                reply_wrong(received);
        }
        else
        {
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        }
        return;
    }

    /* BW<Hz> with nothing after the number ("BW500").  "BWF" was already
     * WRONG, but "BW500x" was silently taken as 500. */
    if (!strncmp(buffer, "BW", 2))
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SET_BANDWIDTH;
        char *end = NULL;
        long bw = strtol(buffer + 2, &end, 10);
        if (end != buffer + 2 && *end == '\0' &&
            (bw == ARQ_BANDWIDTH_NARROW_HZ || bw == ARQ_BANDWIDTH_FULL_HZ ||
             bw == ARQ_BANDWIDTH_TACTICAL_HZ))
        {
            cmd.value = (int)bw;
            if (arq_submit_tcp_cmd(&cmd) == 0)
            {
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
                return;
            }
        }
        reply_wrong(received);
        return;
    }

    if (!strncmp(buffer, "RETRIES", strlen("RETRIES")))
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SET_RETRY;
        if (parse_int_command(buffer, "RETRIES", &cmd.value) &&
            cmd.value >= 0 &&
            arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    /* MODE <index>  -- set the idle ("listen") payload mode, same index space
     * as -m (use -l to list).  MODE alone reports the current one.
     *
     * Only accepted while the ARQ link is idle: during a session the carousel
     * owns the payload mode and would overwrite this within one RX-loop
     * iteration.  Note this does NOT give a later ARQ connection a head start
     * -- every session's start rung comes from the connect. */
    /* BEACONMODE <index>  -- the mode a broadcast client's station messages
     * (the beacon: PACKET_TYPE_STATION, sent with CMD_MODEM_FRAME) go on,
     * instead of the listen mode: 8 (DATAC16, the default) or any index MODE
     * accepts; -1 sends them at the listen mode.  BEACONMODE alone reports it. */
    if (command_args(buffer, "BEACONMODE"))
    {
        int count = mercury_cli_mode_count();
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        int n = split_words(buffer, words);
        long idx = -2;
        if (n == 2 && single_int_word(words[1], &idx))
        {
            int mode = idx >= 0 && idx < count ? freedv_modes[idx] : -1;
            if (idx == -1 ||
                (mode >= 0 && modem_beacon_mode_ok(mode)))
            {
                atomic_store(&bcast_beacon_mode, mode);
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            }
            else
                reply_wrong(received);
        }
        else if (n == 1)
        {
            int mode = atomic_load(&bcast_beacon_mode);
            char reply[64];
            int rn = snprintf(reply, sizeof(reply), "BEACONMODE -1 LISTEN\r");
            for (int i = 0; mode >= 0 && i < count; i++)
                if (freedv_modes[i] == mode)
                {
                    rn = snprintf(reply, sizeof(reply), "BEACONMODE %d %s\r",
                                  i, freedv_mode_names[i]);
                    break;
                }
            tcp_write(CTL_TCP_PORT, (uint8_t *)reply, (size_t)rn);
        }
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "MODE"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        int n = split_words(buffer, words);
        long idx = -1;
        if (n == 2 && single_int_word(words[1], &idx))
        {
            int count = mercury_cli_mode_count();
            int rc = (idx >= 0 && idx < count)
                         ? modem_set_listen_mode(freedv_modes[idx])
                         : MODEM_LISTEN_MODE_BAD;
            if (rc == 0)
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            else if (rc == MODEM_LISTEN_MODE_BUSY)
                tcp_write(CTL_TCP_PORT, (uint8_t *)"BUSY\r", 5);
            else
                reply_wrong(received);
        }
        else if (n == 1)
        {
            /* Report the live mode by index so the answer round-trips as the
             * argument to a later MODE command. */
            int mode = modem_get_listen_mode();
            int count = mercury_cli_mode_count();
            char reply[64];
            int rn = snprintf(reply, sizeof(reply), "MODE -1 UNKNOWN\r");
            for (int i = 0; i < count; i++)
                if (freedv_modes[i] == mode)
                {
                    rn = snprintf(reply, sizeof(reply), "MODE %d %s\r",
                                  i, freedv_mode_names[i]);
                    break;
                }
            tcp_write(CTL_TCP_PORT, (uint8_t *)reply, (size_t)rn);
        }
        else
            reply_wrong(received);
        return;
    }

    if (!strncmp(buffer, "CALLINT", strlen("CALLINT")))
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SET_CALLINT;
        if (parse_int_command(buffer, "CALLINT", &cmd.value) &&
            cmd.value >= 0 &&
            arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "BUFFER"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        /* A query is always answered, even with the count of the last BUFFER
         * line: past tnc_send_buffer's "unchanged" filter, which is for the
         * unsolicited reports (#584).  The value is still recorded, so the
         * next report does not repeat it. */
        int buffered = arq_buffered_bytes_snapshot();
        atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);
        tnc_send_buffer((uint32_t)buffered);
        return;
    }

    if (command_args(buffer, "SN"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        uint32_t bits = atomic_load_explicit(&last_sn_bits, memory_order_relaxed);
        float snr;
        memcpy(&snr, &bits, sizeof snr);
        tnc_send_sn(snr);
        return;
    }

    if (command_args(buffer, "BITRATE"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        uint32_t sl  = atomic_load_explicit(&last_bitrate_sl, memory_order_relaxed);
        uint32_t bps = atomic_load_explicit(&last_bitrate_bps, memory_order_relaxed);
        tnc_send_bitrate(sl, bps);
        return;
    }

    /* P2P, or P2P SESSION: Pat sends the latter before a peer-to-peer
     * CONNECT, as it sends WINLINK SESSION before a gateway one.  No-op. */
    if (command_args(buffer, "P2P"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        int n = split_words(buffer, words);
        if (n != 1 && !(n == 2 && !strcmp(words[1], "SESSION")))
        {
            reply_wrong(received);
            return;
        }
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    if (command_args(buffer, "TUNE"))
    {
        /* VARA-compatible tuning carrier, so an ATU can find a match:
         *   TUNE -<dB>   key TX and hold a ~1 kHz tone at that drive level
         *   TUNE ?       report the current drive level
         *   TUNE OFF     unkey
         * The carrier also stops on its own after modem.c's hard safety
         * deadline — a keyed tone has no protocol underneath it, so a host
         * that dies or forgets TUNE OFF must not leave the radio keyed.
         * The argument is one whole word: "TUNE OFF junk" and "TUNE -5x"
         * used to be read as their word's head and are WRONG now. */
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 2)
        {
            reply_wrong(received);
            return;
        }
        const char *arg = words[1];

        if (!strcasecmp(arg, "OFF"))
        {
            modem_tune_stop();
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
            return;
        }

        if (arg[0] == '?')
        {
            char reply[32];
            int rn = snprintf(reply, sizeof(reply), "TUNE %g\r",
                              (double)modem_tune_level_dbfs());
            tcp_write(CTL_TCP_PORT, (uint8_t *)reply, (size_t)rn);
            return;
        }

        float dbfs = 0.0f;
        char *end = NULL;
        dbfs = strtof(arg, &end);
        if (end == arg || *end != '\0' || modem_tune_start(dbfs) != 0)
        {
            reply_wrong(received);
            return;
        }
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    if (command_args(buffer, "CONNECT"))
    {
        /* CONNECT <mycall> <remote>, and nothing after.  The digipeated form,
         * CONNECT <mycall> <remote> VIA <v1> [v2], is WRONG: Mercury has no
         * relay.  It used to be answered OK and connected direct, the path
         * dropped without a word. */
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_CONNECT;
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        int n = split_words(buffer, words);
        if (n >= 4 && !strcmp(words[3], "VIA"))
        {
            HLOGW("tcp-ctl", "CONNECT VIA: Mercury cannot connect through a digipeater");
            reply_wrong(received);
            return;
        }
        /* No check on these callsigns beyond split_words' length limit (an
         * over-long one used to be cut to 15 characters, a different
         * station): the called station goes as a CRC16, and words[1] is only
         * echoed back in CONNECTED.  The CALL carries MYCALL's primary. */
        if (n != 3)
        {
            reply_wrong(received);
            return;
        }
        if (atomic_load(&mycall_cannot_call))
        {
            HLOGW("tcp-ctl", "CONNECT refused: MYCALL's primary callsign cannot be "
                  "coded into a CALL (A-Z, 0-9 and '-', at most %d characters)",
                  CALL_FRAME_MAX_CALLSIGN);
            reply_wrong(received);
            return;
        }
        /* Refuse the dial before it can claim the next data write, even
         * for the same peer. The peer may already be closing while its
         * DISCONNECTED waits for our reply. Never block the reactor to
         * find out: if the lock is busy, use the host's CONNECTED. */
        if (atomic_load(&tnc_session_up) && !atomic_load(&tnc_disconnect_passed))
        {
            bool connected = true;
            (void)arq_link_connected_now(&connected);
            if (connected)
            {
                reply_wrong(received);
                return;
            }
        }
        snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", words[1]);
        snprintf(cmd.arg1, sizeof(cmd.arg1), "%s", words[2]);
        if (arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "CQFRAME"))
    {
        /* CQFRAME <call> <bw>, the bandwidth mandatory and nothing after it
         * (extra words used to be ignored). */
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_SEND_CQ;
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 3 ||
            !callsign_encodable(words[1], CQ_FRAME_MAX_CALLSIGN))
        {
            reply_wrong(received);
            return;
        }
        char *end = NULL;
        long bw = strtol(words[2], &end, 10);
        if (*end != '\0' ||
            (bw != ARQ_BANDWIDTH_NARROW_HZ && bw != ARQ_BANDWIDTH_FULL_HZ &&
             bw != ARQ_BANDWIDTH_TACTICAL_HZ))
        {
            reply_wrong(received);
            return;
        }
        snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", words[1]);
        cmd.value = (int)bw;
        if (arq_submit_tcp_cmd(&cmd) == 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "DISCONNECT"))
    {
        /* DISCONNECT and nothing after it: "DISCONNECTX" or a word behind
         * it used to end the session too. */
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        uint64_t idle_ms = atomic_load(&tnc_absorb_idle_disconnect_ms);
        if (idle_ms)
        {
            tnc_absorb_state_t s = {
                .idle_ms            = idle_ms,
                .session_up         = atomic_load(&tnc_session_up),
                .disconnect_passed  = atomic_load(&tnc_disconnect_passed),
                .host_data_held     = atomic_load(&tnc_host_data_held),
                .now_ms             = monotonic_ms(),
                .last_data_rx_ms    = atomic_load(&tnc_last_data_rx_ms),
            };
            s.last_disconnect_ms = atomic_exchange(&tnc_last_disconnect_ms, s.now_ms);
            if (tnc_absorb_disconnect_due(&s))
            {
                HLOGW("tcp-ctl",
                      "DISCONNECT absorbed: no host data for %llu s%s, %d bytes still to deliver "
                      "(absorb_idle_disconnect_s); another DISCONNECT within %d s ends the session",
                      (unsigned long long)((s.now_ms - s.last_data_rx_ms) / 1000),
                      s.host_data_held ? " (more held)" : "",
                      arq_buffered_bytes_snapshot(), TNC_DISCONNECT_REPEAT_MS / 1000);
                tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
                return;
            }
        }
        if (submit_disconnect(ARQ_CMD_DISCONNECT))
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "ABORT"))
    {
        /* VARA compatibility: ABORT is a dirty disconnect — clear all
         * buffers and disconnect immediately without air-side teardown.
         * ABORT and nothing after it: "ABORTX" used to abort the session. */
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        if (submit_disconnect(ARQ_CMD_ABORT))
            tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        else
            reply_wrong(received);
        return;
    }

    if (command_args(buffer, "VERSION"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 1)
        {
            reply_wrong(received);
            return;
        }
        /* Modem identification, in two lines, for hosts that want different
         * ones.
         *
         * VarAC needs "VARA version 4.9.0 registered", exactly: it goes
         * first and unchanged.
         *
         * Pat (Pat-Vara, its VARA HF/FM driver) asks right after its
         * start-up commands and waits, with no timeout, for a line starting
         * with "VERSION" or equal to "WRONG"; any other line it ignores.  The
         * VarAC line alone matched neither: Pat's start-up hung with the
         * connection open, and its next attempt was refused as a second host
         * (#627, #591).  The second line ends that wait.
         *
         * The second line names Mercury, not VARA (#721): RFMail tells modems
         * apart only by this line, since they all speak VARA's protocol, and
         * read "VERSION VARA HF" as VARA, not Mercury.
         *
         * VarAC parses this line too: it takes the fourth word as VARA's
         * version and refuses anything below 4.8.8 ("VarAC requires VARA
         * 4.8.8 or higher"), so that word stays "v4.9.0"; a shorter
         * "VERSION 4.9.0" made it log "Failed to read VARA version: Index was
         * outside the bounds of the array".  It ignores what follows, which
         * carries Mercury's own version (VarAC 13.2.7 under Wine). */
        static const char reply[] = "VARA version 4.9.0 registered\r"
                                    "VERSION MERCURY HF v4.9.0 (Mercury v"
                                    MERCURY_VERSION ")\r";
        tcp_write(CTL_TCP_PORT, (uint8_t *)reply, sizeof(reply) - 1);
        return;
    }

    /* VARA's CLEANTXBUFFER: BPQ32 sends it before DISCONNECT at a session
     * time limit.  Answered WRONG, the DISCONNECT after it drained the whole
     * backlog first. */
    if (!strcmp(buffer, "CLEANTXBUFFER"))
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ARQ_CMD_CLEAN_TX_BUFFER;
        /* VARA's reply, not OK: the ARQ thread answers once the clear is
         * done (tnc_send_cleantxbuffer). */
        if (arq_submit_tcp_cmd(&cmd) != 0)
            tcp_write(CTL_TCP_PORT, (uint8_t *)"CLEANTXBUFFER FAILED\r", 21);
        return;
    }

    /* "WINLINK SESSION": Pat sends it (or P2P SESSION) before each CONNECT.
     * No-op like P2P: Mercury runs both the same way. */
    if (!strcmp(buffer, "WINLINK SESSION"))
    {
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    /* CWID ON|OFF: the station ID (#754, STATION-ID-PLAN.md).  Pat sends
     * CWID ON after PUBLIC ON at every VARA HF start, without waiting for the
     * answer.  Not a CW ID: a station message with the callsign in ASCII,
     * before a call and after a session.  It acts only with [arq] station_id
     * = allow (the default); disabled never sends one and always_on always
     * does.  OK in every case, so the host's init does not change.
     *
     * A bare CWID asks whether Mercury will send it: CWID ON or CWID OFF,
     * from the setting, the host's last CWID and a MYCALL that fits the ID
     * (1-13 characters).  A host drops its own ID only on CWID ON. */
    if (!strcmp(buffer, "CWID"))
    {
        const char *line = arq_station_id_query() ? "CWID ON\r" : "CWID OFF\r";
        tcp_write(CTL_TCP_PORT, (uint8_t *)line, strlen(line));
        return;
    }
    if (command_args(buffer, "CWID"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        if (split_words(buffer, words) != 2 ||
            (strcasecmp(words[1], "ON") && strcasecmp(words[1], "OFF")))
        {
            reply_wrong(received);
            return;
        }
        bool on = !strcasecmp(words[1], "ON");
        arq_station_id_host(on);
        HLOGI("tcp-ctl", "CWID %s: the station ID is %s", on ? "ON" : "OFF",
              arq_station_id_query() ? "on" : "off");
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    /* GATEWAY [<arg>]: a no-op, with any argument.  Mercury runs a gateway
     * and a client the same way. */
    if (command_args(buffer, "GATEWAY"))
    {
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    /* DRIVELEVEL <dB>: a whole number of dB from -30 to 0 (a fraction is
     * rounded), set without keying.  Attenuation, never gain: data frames go
     * that many dB below the operator's TX gain and the tuning carrier below
     * the level TUNE set (modem_set_drive_db), so a host can lower the drive,
     * to protect an amplifier, but never raise it past what the operator
     * set.  Anything else is WRONG and changes nothing. */
    if (command_args(buffer, "DRIVELEVEL"))
    {
        char words[CMD_MAX_WORDS][ARQ_EVENT_TEXT_MAX];
        char *end = NULL;
        double db = 0.0;
        if (split_words(buffer, words) == 2)
            db = rint(strtod(words[1], &end));
        if (!end || end == words[1] || *end != '\0' || !(db >= -30.0 && db <= 0.0) ||
            modem_set_drive_db((float)db) != 0)
        {
            reply_wrong(received);
            return;
        }
        HLOGI("tcp-ctl", "DRIVELEVEL %.0f: data and the tuning carrier %.0f dB below "
              "their set levels", db, -db);
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    if (command_args(buffer, "IGNOREKISSDCD"))
    {
        /* No-op, with any argument (hosts send "IGNOREKISSDCD ON").
         * "IGNOREKISSDCDX" is not the command. */
        tcp_write(CTL_TCP_PORT, (uint8_t *)"OK\r", 3);
        return;
    }

    HLOGW("tcp-ctl", "Unknown command: %s", buffer);
    reply_wrong(received);
}

/* A command ends at CR, as the protocol says, or at LF: a host that ends its
 * lines with CR LF (or LF alone) is read too.  The empty line between a CR
 * and its LF is no command and gets no reply.
 *
 * On air (KG9NI, 2026-12-06 21:21-21:33Z) a host sending CR LF had only its
 * first command run: the LF was kept as the next command's first byte, and
 * "\nLISTEN ON" was WRONG -- 23 commands refused, a CONNECT among them. */
static void process_control_bytes(char *line_buf, int *line_len, const uint8_t *data, ssize_t len)
{
    ssize_t i;

    if (!line_buf || !line_len || !data || len <= 0)
        return;

    for (i = 0; i < len; i++)
    {
        if (data[i] == '\r' || data[i] == '\n')
        {
            /* -1: the line overflowed, and what is left of it is not a command. */
            if (*line_len > 0)
            {
                line_buf[*line_len] = 0;
                execute_control_command(line_buf);
            }
            *line_len = 0;
            continue;
        }

        if (*line_len < 0)
            continue;           /* dropping the rest of an overlong line up to its end */

        if (*line_len >= TCP_BLOCK_SIZE)
        {
            *line_len = -1;     /* the tail of this line must not run as a command of its own */
            HLOGW("tcp-ctl", "ERROR in command parsing: line too long");
            continue;
        }

        line_buf[*line_len] = (char)data[i];
        (*line_len)++;
    }
}

/* One host at a time on each TCP port.
 *
 * A control (or data) connection that arrives while a client is connected
 * and still there is refused: closed at once, and the client keeps the TNC.
 * It used to take over, closing the client, and two host programs set up for
 * the same Mercury then took it from each other for good: on air (KG9NI,
 * 2026-11-12, 16:26-18:11) two BPQ32 ports reconnected every 3 to 7 s, 536
 * control connects in under two hours, and each one was an
 * ARQ_CMD_CLIENT_DISCONNECT that would have ended a session.  Each reconnect
 * logged only "Control client connected", so nothing said why.
 *
 * "Still there" is a peek at the client's socket (client_gone): a host that
 * restarts on this machine has had its old socket closed by the OS (FIN or
 * RST, already in), so its new connection replaces it as before.  A client
 * whose peer vanished without a word (a remote host's link down: half-open)
 * reads as there until TCP keepalive (keep_alive) gives up on it, 40-60 s;
 * the next connection then gets in.  A host that hangs on this machine
 * without closing its socket holds the port for good: its kernel answers
 * the keepalive probes.  Its replacement is refused until the old process
 * is killed (docs/TNC.md says so; before, the replacement took over). */
#define REFUSED_SAY_MS 60000

/* The client's socket closed (EOF) or broken: it can be replaced.
 * Non-blocking: data waiting, or none, is a client still there. */
static bool client_gone(int fd)
{
    char probe;
    ssize_t got = recv(fd, &probe, 1, MSG_PEEK);
    if (got > 0)
        return false;
    if (got == 0)
        return true;
    int e = sock_errno();
    return e != SOCK_EAGAIN && e != SOCK_EWOULDBLOCK && e != SOCK_EINTR;
}

/* TCP keepalive on a client's socket, so a half-open one is found dead and
 * stops refusing its replacement: 30 s idle, then 3 probes 10 s apart
 * (Linux, about a minute) or 10 probes 1 s apart (Windows, about 40 s).
 * Plain SO_KEEPALIVE alone waits 2 hours.  Best effort: the system's
 * defaults where an option is missing. */
static void keep_alive(int fd)
{
    int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (const char *)&on, sizeof(on));
#if defined(_WIN32)
    /* Windows sends its probes 1 s apart, 10 of them (Vista and later). */
    struct tcp_keepalive ka = { .onoff = 1, .keepalivetime = 30000, .keepaliveinterval = 1000 };
    DWORD ret = 0;
    (void)WSAIoctl((SOCKET)fd, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), NULL, 0, &ret, NULL, NULL);
#elif defined(TCP_KEEPIDLE)
    int idle = 30;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, (const char *)&idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
    int idle = 30;   /* macOS */
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, (const char *)&idle, sizeof(idle));
#endif
#if defined(TCP_KEEPINTVL)
    int intvl = 10;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, (const char *)&intvl, sizeof(intvl));
#endif
#if defined(TCP_KEEPCNT)
    int cnt = 3;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, (const char *)&cnt, sizeof(cnt));
#endif
}

/* Who knocked: "127.0.0.1:52344". */
static void peer_name(int fd, char *out, size_t len)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    snprintf(out, len, "?");
    if (getpeername(fd, (struct sockaddr *)&ss, &sl) != 0)
        return;
    char host[64] = "?";
    int port = 0;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;
        inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host));
        port = ntohs(a->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
        inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof(host));
        port = ntohs(a->sin6_port);
    }
    snprintf(out, len, "%s:%d", host, port);
}

/* A refused connection, said once and then counted: the second host knocks
 * every few seconds for as long as it runs. */
typedef struct {
    const char *comp, *port;
    unsigned    since_said;     /* refused since the last line */
    uint64_t    said_ms;        /* 0: never said */
} refusals_t;

static void refuse_client(refusals_t *r, int fd, int holder, uint64_t now_ms)
{
    char who[80], holds[80];
    peer_name(fd, who, sizeof(who));
    peer_name(holder, holds, sizeof(holds));
    SOCK_CLOSE(fd);
    r->since_said++;
    if (!r->said_ms) {
        HLOGW(r->comp, "%s connection from %s refused: %s is connected and keeps the TNC. "
              "Two host programs (or two ports of one) set up for this Mercury? "
              "Only one can use it at a time", r->port, who, holds);
        r->said_ms = now_ms;
        r->since_said = 0;
    } else if (now_ms - r->said_ms >= REFUSED_SAY_MS) {
        HLOGW(r->comp, "%u more %s connections refused in %llu s (the last from %s); %s keeps the TNC",
              r->since_said, r->port, (unsigned long long)((now_ms - r->said_ms) / 1000), who, holds);
        r->said_ms = now_ms;
        r->since_said = 0;
    }
}

/* held_payload, held_payload_len: declared above host_data_held(). */

/* Queue the held piece if the bus takes it now; true when none is held.
 * Retry with the ticket from recv even if the control port has since
 * taken a CONNECT to another station. */
static bool flush_held_payload(void)
{
    if (held_payload_len == 0)
        return true;
    if (arq_submit_tcp_piece(held_payload, held_payload_len, &held_payload_ticket) != 0)
        return false;
    held_payload_len = 0;
    tnc_send_buffer((uint32_t)arq_buffered_bytes_snapshot());
    return true;
}

static void close_data_client(int *data_client_fd)
{
    if (!data_client_fd || *data_client_fd < 0)
        return;

    SOCK_CLOSE(*data_client_fd);
    *data_client_fd = -1;
    cli_data_sockfd = -1;
    net_set_status(DATA_TCP_PORT, NET_LISTENING);
    HLOGI("tcp-data", "Data client disconnected");

    /* A piece held for the bus (only ever in a call) stays held and goes
     * when the session makes room: the client has left, its bytes have not. */

    /* Bytes it wrote with no call up would be the first payload of the next
     * session, with whatever station that is, after their writer has gone
     * (#572: a readiness probe's one newline broke a B2F session that came
     * later).  The TX side of the rule arq_discard_stale_rx keeps for RX.
     * Its BUFFER line, if anything went: the control client still there is
     * owed the drop to 0, as at a recv. */
    if (arq_discard_stale_tx() > 0)
        tnc_send_buffer((uint32_t)arq_buffered_bytes_snapshot());
}

static void close_ctl_socket(int *ctl_client_fd)
{
    SOCK_CLOSE(*ctl_client_fd);
    *ctl_client_fd = -1;
    cli_ctl_sockfd = -1;
    net_set_status(CTL_TCP_PORT, NET_LISTENING);
    atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);
}

/* A web browser on the control port.
 *
 * On air (K7EK, 2026-11-14 03:59) Firefox opened the control port twice
 * ("GET / HTTP/1.1" and its headers, each line answered WRONG) while no host
 * was connected to it.  It held the port for 30 s and more each time, and its
 * leaving took BPQ32's data connection with it.  A request line never looks
 * like a TNC command: a method, a path, then " HTTP/".  So a client whose
 * first line says " HTTP/" is told, in HTTP so the browser shows it, that this
 * port is for host programs, and only its own connection is closed: it ran no
 * command, so the ARQ is not told, and the data client stays. */
static bool is_http_request(const uint8_t *data, ssize_t len)
{
    static const char tag[] = " HTTP/";
    const size_t tl = sizeof(tag) - 1;
    for (ssize_t i = 0; i + (ssize_t)tl <= len; i++) {
        if (data[i] == '\r' || data[i] == '\n')
            return false;
        if (memcmp(data + i, tag, tl) == 0)
            return true;
    }
    return false;
}

/* What a web page's connection starts with, however long its request line:
 * the methods a browser sends without asking first (GET, HEAD, POST), the
 * OPTIONS of its preflight, or a TLS handshake record (an https:// URL).
 *
 * is_http_request() needs " HTTP/" in the first read, and a page picks its
 * URL: past one read of TCP_BLOCK_SIZE the request line no longer shows it,
 * and the request's body, which the page also picks, ran as TNC commands.
 * On the broadcast port a request's body was read as KISS frames and
 * transmitted, as were the 0xC0 bytes of a TLS client hello.
 *
 * No TNC command and no KISS stream starts with any of these. */
static bool is_web_client_opening(const uint8_t *data, ssize_t len)
{
    static const char *const opening[] = { "GET ", "HEAD ", "POST ", "OPTIONS ", "\x16\x03" };
    for (size_t i = 0; i < sizeof(opening) / sizeof(opening[0]); i++) {
        size_t n = strlen(opening[i]);
        if (len >= (ssize_t)n && memcmp(data, opening[i], n) == 0)
            return true;
    }
    return false;
}

static void refuse_web_client(int *ctl_client_fd)
{
    static const char reply[] =
        "HTTP/1.0 400 Bad Request\r\n"
        "Content-Type: text/plain\r\n"
        "Connection: close\r\n"
        "\r\n"
        "This is Mercury's TNC control port, for host programs such as BPQ32 or Pat.\r\n"
        "It is not a web page. Mercury's web interface, when it is enabled, is on its\r\n"
        "UI port (10000 by default).\r\n";
    char who[80];
    peer_name(*ctl_client_fd, who, sizeof(who));
    (void)send(*ctl_client_fd, reply, sizeof(reply) - 1, 0);   /* best effort */
    /* Closed with request bytes still unread (headers in a later segment),
     * the socket would answer with a RST, and the browser could show
     * "connection reset" instead of the reply (#583 review).  So: our side
     * done (FIN after the reply), and what has arrived read and dropped
     * before the close.  Non-blocking: only what is already here. */
    (void)SOCK_SHUTDOWN_WR(*ctl_client_fd);
    char sink[512];
    for (int i = 0; i < 64 && recv(*ctl_client_fd, sink, sizeof(sink), 0) > 0; i++)
        ;
    HLOGW("tcp-ctl", "control connection from %s is a web browser: closed. This port is for "
          "host programs (BPQ32, Pat...); the web interface is on the UI port", who);
    close_ctl_socket(ctl_client_fd);
}

/* Why poll() ended a host's connection, in the words recv() uses: on Linux a
 * reset ends here (POLLERR, SO_ERROR = ECONNRESET), where Windows reports it
 * through recv() (WSAECONNRESET), so both systems' logs read the same (#608
 * review).  Read before the close: SO_ERROR is the socket's. */
static void log_client_poll_end(const char *tag, const char *who, int fd, short events)
{
    int err = 0;
    socklen_t len = sizeof(err);
    if (events & POLLNVAL)
        HLOGW(tag, "%s client socket invalid (POLLNVAL), closing", who);
    else if (!(events & POLLERR))
        HLOGI(tag, "%s client closed the connection", who);
    else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == 0 && err == SOCK_ECONNRESET)
        HLOGI(tag, "%s client reset the connection", who);
    else
        HLOGW(tag, "%s client socket error (err=%d), closing", who, err);
}

static void close_ctl_client(int *ctl_client_fd, int *data_client_fd, bool notify_arq)
{
    if (!ctl_client_fd || *ctl_client_fd < 0)
        return;

    close_ctl_socket(ctl_client_fd);
    /* ENCRYPT OFF is the leaving client's: the next one, or the host program,
     * starts with encryption as the station's [crypto] says (#410 review). */
    (void)arq_crypto_set_client_off(false);
    arq_compression_set_host(true);
    /* CWID ON is the leaving client's too: the next one gets no ID, and no
     * IDSENT or IDHEARD, until it asks ([arq] station_id = always_on is
     * the station's, kept apart in the ARQ, #754 review). */
    arq_station_id_host(false);
    atomic_store(&ctl_client_local, false);
    /* The monitor runs nine extra decoders; a host that crashed or exited
     * must not leave them spinning until the modem restarts.  Clear it on the
     * same disconnect that tears down the rest of the host's state. */
    modem_set_monitor_enabled(false);
    HLOGI("tcp-ctl", "Control client disconnected");

    if (notify_arq)
        (void)submit_disconnect(ARQ_CMD_CLIENT_DISCONNECT);

    close_data_client(data_client_fd);
}

/* The host program as the TNC's client (tnc_host_command).  A host in this
 * process (the UI's chat window) drives the TNC with the control port's own
 * lines, in the one client slot, while no TCP control client is attached.
 * Its replies and state lines go where an absent client's go (nowhere:
 * drain_tnc_queue_to_ctl); it follows the session from the status instead.
 * A TCP client that connects takes the slot from it as from another TCP
 * client, ending its session (host_release_tnc from the accept).
 * host_tnc_lock makes the host's check-and-run and the accept's taking of
 * the slot one step each, so the two never hold it together. */
static atomic_bool host_holds_tnc = false;
static pthread_mutex_t host_tnc_lock = PTHREAD_MUTEX_INITIALIZER;

/* What a TCP control client's leaving does (close_ctl_client), for the host. */
static bool host_release_tnc(void)
{
    if (!atomic_exchange(&host_holds_tnc, false))
        return false;
    (void)arq_crypto_set_client_off(false);   /* as close_ctl_client */
    arq_compression_set_host(true);
    arq_station_id_host(false);
    modem_set_monitor_enabled(false);
    (void)submit_disconnect(ARQ_CMD_CLIENT_DISCONNECT);
    return true;
}

int tnc_host_command(const char *line)
{
    if (!line)
        return -1;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", line);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n'))
        buf[--n] = '\0';
    if (n == 0)
        return -1;
    pthread_mutex_lock(&host_tnc_lock);
    if (net_get_status(CTL_TCP_PORT) == NET_CONNECTED)
    {
        pthread_mutex_unlock(&host_tnc_lock);
        return -2;
    }
    /* The host taking a free slot starts without CWID ON, as a TCP client
     * does: whoever held it last may have left it on. */
    if (!atomic_exchange(&host_holds_tnc, true))
        arq_station_id_host(false);
    unsigned wrong = atomic_load(&wrong_replies);
    execute_control_command(buf);
    bool refused = atomic_load(&wrong_replies) != wrong;
    pthread_mutex_unlock(&host_tnc_lock);
    return refused ? -1 : 0;
}

bool tnc_host_holds(void)
{
    return atomic_load(&host_holds_tnc);
}

void tnc_host_release(void)
{
    pthread_mutex_lock(&host_tnc_lock);
    (void)host_release_tnc();
    pthread_mutex_unlock(&host_tnc_lock);
}

/* Something takes the session's received bytes off data_rx_buffer_arq: a TCP
 * data client (arq_reactor_thread), or else the host holding the TNC
 * (tnc_host_arq_read).  With neither, cb_deliver_rx_data drops what does not
 * fit rather than wait on a ring nobody drains. */
bool tnc_rx_reader_attached(void)
{
    return net_get_status(DATA_TCP_PORT) == NET_CONNECTED || atomic_load(&host_holds_tnc);
}

/* The session's received bytes go to the data client when one is attached
 * (arq_reactor_thread); otherwise to the host, so the ring never fills and
 * holds up the ARQ thread (cb_deliver_rx_data waits on a full one). */
size_t tnc_host_arq_read(uint8_t *buf, size_t len)
{
    /* Not under host_tnc_lock: a read under way may end just after the
     * reactor gives the slot to a TCP client, which is harmless, since that
     * eviction ends the session anyway. */
    if (!buf || len == 0 || !atomic_load(&host_holds_tnc) ||
        net_get_status(DATA_TCP_PORT) == NET_CONNECTED)
        return 0;
    size_t n = size_buffer(data_rx_buffer_arq);
    if (n > len)
        n = len;
    if (n == 0 || read_buffer(data_rx_buffer_arq, buf, n) != 0)
        return 0;
    return n;
}

/* The queued lines to the control client, never dropping a byte: what the
 * socket does not take now (it is full) is kept, and goes first on the next
 * pass; the reactor never waits on it.  With no client connected there is no
 * one to tell, and the lines go, as they always did. */
static uint8_t tnc_out[TNC_TXQ_SIZE];
static size_t tnc_out_off = 0, tnc_out_len = 0;

static void drain_tnc_queue_to_ctl(void)
{
    if (!tnc_txq)
        return;
    for (;;)
    {
        if (tnc_out_off == tnc_out_len)
        {
            size_t n = size_buffer(tnc_txq);
            tnc_out_off = tnc_out_len = 0;
            if (n == 0 || read_buffer(tnc_txq, tnc_out, n) != 0)
                return;
            tnc_out_len = n;
        }
        ssize_t sent = tcp_send_some(CTL_TCP_PORT, tnc_out + tnc_out_off, tnc_out_len - tnc_out_off);
        if (sent == 0)
            return;                                   /* full: the rest next pass */
        if (sent < 0)
            tnc_out_off = tnc_out_len;                /* no client, or it is gone */
        else
            tnc_out_off += (size_t)sent;
    }
}

/* Shutting down: send what is still queued while the host is connected, and
 * if we are keyed, PTT OFF.  The TX loop stops on the same mercury_stop and
 * unkeys only after this thread has closed the socket, so its own PTT OFF
 * never reached the host.  A host that keys the radio from PTT ON / PTT OFF
 * (BPQ32 with Mercury's PTT method "none") was left believing we were still
 * transmitting (K7EK, 2026-11-10 18:46:41Z, shutdown 18 s into a 26 s
 * keydown).  tcp_send_some, not tcp_write: the latter gives up once
 * mercury_stop is set. */
static void tell_host_before_closing(void)
{
    drain_tnc_queue_to_ctl();
    if (arq_get_trx() != TX)
        return;
    static const uint8_t off[] = "PTT OFF\r";
    if (tcp_send_some(CTL_TCP_PORT, off, sizeof off - 1) == (ssize_t)(sizeof off - 1))
        HLOGI("tcp-ctl", "Shutting down while keyed: PTT OFF sent to the host");
}

static void dispose_tnc_tx_queue(void)
{
    atomic_store_explicit(&tnc_txq_open, false, memory_order_release);
    if (tnc_txq)
        clear_buffer(tnc_txq);
    tnc_out_off = tnc_out_len = 0;
    atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);
}

void *arq_reactor_thread(void *port)
{
    int tcp_base_port = *((int *)port);
    int ctl_listener = -1;
    int data_listener = -1;
    int ctl_client = -1;
    int data_client = -1;
    refusals_t ctl_refused  = { .comp = "tcp-ctl",  .port = "control" };
    refusals_t data_refused = { .comp = "tcp-data", .port = "data" };
    char ctl_line[TCP_BLOCK_SIZE + 1] = {0};
    int ctl_len = 0;
    bool ctl_first_read = false;   /* the client's first bytes: a web browser? */
    int last_buffer_report = -1;
    uint64_t next_keepalive_ms = 0;
    uint64_t next_buffer_report_ms = 0;
    uint8_t rx_buf[TCP_BLOCK_SIZE];
    uint8_t tx_buf[DATA_TX_BUFFER_SIZE];

    ctl_listener = open_listener_socket(tcp_base_port, CTL_TCP_PORT, "tcp-ctl");
    if (ctl_listener < 0)
    {
        HLOGE("tcp-ctl", "Could not open TCP port %d", tcp_base_port);
        mercury_stop = true;
        return NULL;
    }

    data_listener = open_listener_socket(tcp_base_port + 1, DATA_TCP_PORT, "tcp-data");
    if (data_listener < 0)
    {
        HLOGE("tcp-data", "Could not open TCP port %d", tcp_base_port + 1);
        SOCK_CLOSE(ctl_listener);
        net_set_status(CTL_TCP_PORT, NET_NONE);
        mercury_stop = true;
        return NULL;
    }

    while (!mercury_stop)
    {
        struct pollfd pfds[4];
        int nfds = 0;
        uint64_t now_ms;

        drain_tnc_queue_to_ctl();
        memset(pfds, 0, sizeof(pfds));
        pfds[nfds].fd = ctl_listener;
        pfds[nfds].events = POLLIN;
        nfds++;

        pfds[nfds].fd = data_listener;
        pfds[nfds].events = POLLIN;
        nfds++;

        if (ctl_client >= 0)
        {
            pfds[nfds].fd = ctl_client;
            pfds[nfds].events = POLLIN | POLLERR | POLLHUP;
            nfds++;
        }

        /* A piece held for the bus first; while one is, the data socket is
         * not read (the host waits on TCP) and the loop comes back sooner.
         * Held only in a call: if the call has ended, it goes as before. */
        if (held_payload_len && !arq_call_in_progress() && !flush_held_payload())
        {
            HLOGW("tcp-data", "Failed to queue ARQ data frame(s) (%zu bytes held, no call up)", held_payload_len);
            arq_abandon_tcp_piece(&held_payload_ticket);
            held_payload_len = 0;
        }
        (void)flush_held_payload();
        if (data_client >= 0)
        {
            pfds[nfds].fd = data_client;
            pfds[nfds].events = held_payload_len ? (POLLERR | POLLHUP) : (POLLIN | POLLERR | POLLHUP);
            nfds++;
        }

        {
            int poll_rc = poll(pfds, (nfds_t)nfds, held_payload_len ? 10 : 100);
            if (poll_rc < 0)
                HLOGW("tcp-poll", "poll() error: %d", sock_errno());
        }
        now_ms = monotonic_ms();

        if (pfds[0].revents & POLLIN)
        {
            int fd = accept(ctl_listener, NULL, NULL);
            if (fd >= 0)
            {
                if (set_nonblocking(fd) < 0)
                {
                    SOCK_CLOSE(fd);
                }
                else if (ctl_client >= 0 && !client_gone(ctl_client))
                {
                    refuse_client(&ctl_refused, fd, ctl_client, now_ms);
                }
                else
                {
                    arq_cmd_msg_t cmd;
                    if (ctl_client >= 0)
                        close_ctl_client(&ctl_client, &data_client, true);
                    keep_alive(fd);
                    ctl_refused.said_ms = 0;   /* a new holder: a refusal is news again */
                    pthread_mutex_lock(&host_tnc_lock);
                    if (host_release_tnc())
                        HLOGI("tcp-ctl", "Control client connected: it takes the TNC from the host program");
                    /* Here, before any line of this client's is read: a reset
                     * queued to the command thread could run after its
                     * ENCRYPT OFF, and undo it (#410 review). */
                    (void)arq_crypto_set_client_off(false);
                    arq_compression_set_host(true);
                    arq_station_id_host(false);
                    atomic_store(&ctl_client_local, fd_is_loopback(fd));
                    ctl_client = fd;
                    cli_ctl_sockfd = fd;
                    net_set_status(CTL_TCP_PORT, NET_CONNECTED);
                    pthread_mutex_unlock(&host_tnc_lock);
                    memset(&cmd, 0, sizeof(cmd));
                    cmd.type = ARQ_CMD_CLIENT_CONNECT;
                    (void)arq_submit_tcp_cmd(&cmd);
                    next_keepalive_ms = now_ms + atomic_load_explicit(&tnc_keepalive_interval_ms, memory_order_relaxed);
                    next_buffer_report_ms = now_ms + atomic_load_explicit(&tnc_buffer_report_interval_ms, memory_order_relaxed);
                    last_buffer_report = -1;
                    atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);
                    ctl_len = 0;
                    ctl_first_read = true;
                    HLOGI("tcp-ctl", "Control client connected");
                }
            }
        }

        if (pfds[1].revents & POLLIN)
        {
            int fd = accept(data_listener, NULL, NULL);
            if (fd >= 0)
            {
                if (set_nonblocking(fd) < 0)
                {
                    SOCK_CLOSE(fd);
                }
                else if (data_client >= 0 && !client_gone(data_client))
                {
                    refuse_client(&data_refused, fd, data_client, now_ms);
                }
                else
                {
                    if (data_client >= 0)
                        close_data_client(&data_client);
                    keep_alive(fd);
                    data_refused.said_ms = 0;
                    /* A client that connects with no session up must not be
                     * handed bytes some earlier session left behind: they were
                     * for a reader that is gone.  (With a session up, a client
                     * reconnecting mid-session still gets its session's data.) */
                    arq_discard_stale_rx();
                    data_client = fd;
                    cli_data_sockfd = fd;
                    net_set_status(DATA_TCP_PORT, NET_CONNECTED);
                    HLOGI("tcp-data", "Data client connected");
                }
            }
        }

        /* The data socket before the control socket: an application writes
         * its last bytes and then DISCONNECT, and a pass that finds both must
         * queue the bytes first, or the FSM ends a session it thinks drained
         * and drops them.  (And its pfds index is as poll() saw it: the
         * control block may close ctl_client.) */
        if (data_client >= 0)
        {
            short events = pfds[(ctl_client >= 0) ? 3 : 2].revents;
            if (events & (POLLERR | POLLHUP | POLLNVAL))
            {
                log_client_poll_end("tcp-data", "Data", data_client, events);
                close_data_client(&data_client);
            }

            else if (events & POLLIN)
            {
                ssize_t n = recv(data_client, (char *)rx_buf, sizeof(rx_buf), 0);
                if (n > 0)
                {
                    HLOGD("tcp-data", "recv %zd bytes from data client", n);
                    atomic_store(&tnc_last_data_rx_ms, monotonic_ms());
                    atomic_store(&tnc_last_host_traffic_ms, monotonic_ms());
                    held_payload_ticket = UINT64_MAX;
                    int queued = arq_submit_tcp_piece(rx_buf, (size_t)n, &held_payload_ticket);
                    if (queued == 0)
                        tnc_send_buffer((uint32_t)arq_buffered_bytes_snapshot());
                    else if (errno == EAGAIN && (size_t)n <= sizeof(held_payload) && arq_call_in_progress())
                    {
                        /* the bus is full in a call: held, and no more read
                         * until it is queued (held_payload).  With no call
                         * up nothing would send it, and the client must be
                         * read to its end to see it go: dropped, as the
                         * bytes it leaves behind are (#572). */
                        memcpy(held_payload, rx_buf, (size_t)n);
                        held_payload_len = (size_t)n;
                    }
                    else
                    {
                        HLOGW("tcp-data", "Failed to queue ARQ data frame(s) (%zd bytes, errno %d)", n, errno);
                        arq_abandon_tcp_piece(&held_payload_ticket);
                    }
                }
                else if (n == 0 || (n < 0 && sock_errno() != SOCK_EAGAIN && sock_errno() != SOCK_EWOULDBLOCK && sock_errno() != SOCK_EINTR))
                {
                    /* A reset is how a Windows host often leaves (Winlink
                     * Express: err=10054), as ordinary as a close. */
                    if (n == 0)
                        HLOGI("tcp-data", "Data client closed the connection");
                    else if (sock_errno() == SOCK_ECONNRESET)
                        HLOGI("tcp-data", "Data client reset the connection");
                    else
                        HLOGW("tcp-data", "Data recv returned %zd (err=%d), closing", n, sock_errno());
                    close_data_client(&data_client);
                }
            }
        }

        if (ctl_client >= 0)
        {
            short events = pfds[2].revents;
            if (events & (POLLERR | POLLHUP | POLLNVAL))
            {
                log_client_poll_end("tcp-ctl", "Control", ctl_client, events);
                close_ctl_client(&ctl_client, &data_client, true);
            }
            else if (events & POLLIN)
            {
                ssize_t n = recv(ctl_client, (char *)rx_buf, sizeof(rx_buf), 0);
                if (n > 0)
                {
                    HLOGD("tcp-ctl", "recv %zd bytes from control client", n);
                    bool first = ctl_first_read;
                    ctl_first_read = false;
                    if (first && (is_web_client_opening(rx_buf, n) || is_http_request(rx_buf, n)))
                        refuse_web_client(&ctl_client);
                    else
                    {
                        /* for an absorbed DISCONNECT: the host's data this
                         * thread holds back */
                        atomic_store(&tnc_host_data_held, host_data_held());
                        process_control_bytes(ctl_line, &ctl_len, rx_buf, n);
                        atomic_store(&tnc_host_data_held, false);
                    }
                }
                else if (n == 0 || (n < 0 && sock_errno() != SOCK_EAGAIN && sock_errno() != SOCK_EWOULDBLOCK && sock_errno() != SOCK_EINTR))
                {
                    /* A reset is how a Windows host often leaves (Winlink
                     * Express: err=10054), as ordinary as a close. */
                    if (n == 0)
                        HLOGI("tcp-ctl", "Control client closed the connection");
                    else if (sock_errno() == SOCK_ECONNRESET)
                        HLOGI("tcp-ctl", "Control client reset the connection");
                    else
                        HLOGW("tcp-ctl", "Control recv returned %zd (err=%d), closing", n, sock_errno());
                    close_ctl_client(&ctl_client, &data_client, true);
                }
            }
        }

        if (ctl_client >= 0)
        {
            if (net_get_status(CTL_TCP_PORT) != NET_CONNECTED)
                close_ctl_client(&ctl_client, &data_client, true);
            else
            {
                if (now_ms >= next_keepalive_ms)
                {
                    char imalive[] = "IAMALIVE\r";
                    (void)tcp_write(CTL_TCP_PORT, (uint8_t *)imalive, strlen(imalive));
                    next_keepalive_ms = now_ms + atomic_load_explicit(&tnc_keepalive_interval_ms, memory_order_relaxed);
                }
                if (now_ms >= next_buffer_report_ms)
                {
                    int buffered = arq_buffered_bytes_snapshot();
                    uint64_t said = atomic_load_explicit(&tnc_last_buffer_ms, memory_order_relaxed);
                    if (tnc_buffer_report_due(buffered, last_buffer_report, link_connected_cached(),
                                              now_ms, said))
                    {
                        /* the same count again: past tnc_send_buffer's
                         * "unchanged" filter */
                        if (buffered == last_buffer_report)
                            atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);
                        tnc_send_buffer((uint32_t)buffered);
                        last_buffer_report = buffered;
                    }
                    else if (tnc_buffer_pulse_due(buffered, link_connected_cached(), arq_rx_open_nowait(),
                                                  now_ms, atomic_load(&tnc_last_host_traffic_ms)))
                    {
                        tnc_send_buffer(1);
                        tnc_send_buffer((uint32_t)arq_buffered_bytes_snapshot());
                        /* the next pass compares afresh, should the second
                         * line not have been queued */
                        last_buffer_report = -1;
                    }
                    next_buffer_report_ms = now_ms + atomic_load_explicit(&tnc_buffer_report_interval_ms, memory_order_relaxed);
                }
            }
        }

        if (data_client >= 0)
        {
            if (net_get_status(DATA_TCP_PORT) != NET_CONNECTED)
                close_data_client(&data_client);
            else
            {
                size_t available = size_buffer(data_rx_buffer_arq);
                if (available > DATA_TX_BUFFER_SIZE)
                    available = DATA_TX_BUFFER_SIZE;
                if (available > 0)
                {
                    if (read_buffer(data_rx_buffer_arq, tx_buf, available) == 0)
                    {
                        /* Bytes were already consumed from the ring, so a
                         * partial write must not drop them — loop until the
                         * kernel takes everything (or the socket dies). */
                        ssize_t sent = tcp_write_all(DATA_TCP_PORT, tx_buf, available);
                        if (sent > 0)
                            atomic_store(&tnc_last_host_traffic_ms, monotonic_ms());
                        if (sent < (ssize_t)available)
                            HLOGW("tcp-data", "DATA write failed (%zd/%zu), socket restarting",
                                  sent, available);
                    }
                }
            }
        }
    }

    arq_abandon_tcp_piece(&held_payload_ticket);
    held_payload_len = 0;
    tell_host_before_closing();
    close_ctl_client(&ctl_client, &data_client, true);
    close_data_client(&data_client);
    if (ctl_listener >= 0)
        SOCK_CLOSE(ctl_listener);
    if (data_listener >= 0)
        SOCK_CLOSE(data_listener);
    net_set_status(CTL_TCP_PORT, NET_NONE);
    net_set_status(DATA_TCP_PORT, NET_NONE);
    return NULL;
}

/********** ARQ TCP ports INTERFACES **********/
void *server_worker_thread_ctl(void *port)
{
    HLOGW("tcp", "server_worker_thread_ctl now runs unified ARQ reactor");
    return arq_reactor_thread(port);
}

/********** BROADCAST TCP port INTERFACE **********/

/*
 * Length-prefixed broadcast framing.
 *
 * The broadcast datalink uses fixed-size modem frames, so a short VARA/AX.25
 * frame is zero-padded up to frame_size for TX. Without recording the original
 * length, the receiver can only hand the client the whole padded frame, and a
 * VARA client then rejects it because the trailing zeros corrupt
 * its payload. To fix this we store the real payload length in a 2-byte
 * big-endian prefix right after the Mercury header and flag it with a header
 * extension bit, so the receiver delivers the exact original frame. Receivers
 * fall back to the legacy header-strip when the flag is absent.
 */
#define BCAST_LEN_SIZE       2     /* big-endian payload length after the header */
#define BCAST_EXT_LEN_PREFIX 0x01  /* header extension bit: length prefix present */
#define BCAST_EXT_KISS_STD   0x02  /* header extension bit: sender framed with
                                      standard KISS CMD_DATA/CMD_AX25 (0x00), so
                                      deliver with 0x00 (e.g. Reticulum). Clear =
                                      VARA compressed-callsign framing, deliver
                                      with CMD_AX25CALLSIGN (VARA). */
#define BCAST_EXT_KISS_DATA  0x04  /* header extension bit: sender framed with
                                      unformatted KISS CMD_DATA (0x02, e.g. a
                                      VARA beacon/ping), so deliver with 0x02.
                                      Mutually exclusive with _KISS_STD. */

/*
 * Normalises a decoded KISS broadcast frame and queues it to
 * data_tx_buffer_broadcast.
 *
 * VARA clients (CMD_AX25 / CMD_AX25CALLSIGN, and CMD_DATA frames that do not
 * already carry a Mercury header — e.g. a VARA beacon): inject the 1-byte
 * Mercury PACKET_TYPE_BROADCAST_DATA header plus a 2-byte length prefix
 * (flagged with BCAST_EXT_LEN_PREFIX), truncate if the payload would overflow,
 * then zero-pad to frame_size.  The sender's KISS framing is recorded in the
 * header extension (BCAST_EXT_KISS_STD for 0x00, BCAST_EXT_KISS_DATA for 0x02,
 * neither for 0x01) so the receiving side can mirror it.
 *
 * hermes-broadcast (CMD_DATA): a full modem frame (frame_len == frame_size)
 * with a Mercury broadcast header already in place — passed raw.  Oversized
 * CMD_DATA frames are discarded.
 *
 * Also latches bcast_reply_cmd so send_thread mirrors the client's framing.
 *
 * Returns true if the frame was queued, false if it was discarded.
 */
static bool bcast_frame_and_queue(uint8_t *decoded_frame, int frame_len,
                                  uint8_t kiss_cmd, size_t frame_size);

static bool bcast_process_decoded_frame(uint8_t *decoded_frame, int frame_len,
                                         uint8_t kiss_cmd, size_t frame_size)
{
    /* A station message, with BEACONMODE set: on that mode, not the listen
     * mode's ring.  The queue holds a few; past that this client waits, as it
     * does on a full broadcast ring.  One too big for that mode goes at the
     * listen mode instead, as with BEACONMODE -1: dropping it would tell the
     * client nothing. */
    int beacon_mode = atomic_load(&bcast_beacon_mode);
    if (kiss_cmd == CMD_MODEM_FRAME && beacon_mode >= 0 && frame_len > 0 &&
        frame_header_packet_type(decoded_frame[0]) == PACKET_TYPE_STATION)
    {
        int rc;
        while ((rc = modem_beacon_send(decoded_frame, (size_t)frame_len, beacon_mode)) == MODEM_BEACON_FULL &&
               !mercury_stop && !bcast_client_done)
            msleep(100);
        if (rc != MODEM_BEACON_BAD)
            return rc == 0;
        HLOGI("tcp-bcast", "Station message of %d bytes does not fit the BEACONMODE frame: sending it at the listen mode",
              frame_len);
    }

    /* Latch reply command — same framing style goes back to the client */
    atomic_store_explicit(&bcast_reply_cmd,
        (kiss_cmd == CMD_AX25 || kiss_cmd == CMD_AX25CALLSIGN)
            ? CMD_AX25CALLSIGN : CMD_DATA,
        memory_order_relaxed);
    return bcast_frame_and_queue(decoded_frame, frame_len, kiss_cmd, frame_size);
}

/* A message from the host program (mercury_host_chat_send, plane bcast): a
 * CMD_DATA message as a client's would be, but leaving the client's reply
 * framing alone, and refused -- not truncated -- when it does not fit one
 * frame.  0; -1 with no broadcast frame size yet; -2 too long. */
int broadcast_send_message(const uint8_t *msg, size_t len)
{
    uint8_t frame[MAX_PAYLOAD + 8];
    size_t frame_size = atomic_load(&broadcast_frame_size_cfg);

    if (frame_size == 0 || frame_size > MAX_PAYLOAD)
        return -1;
    if (!msg || len == 0 || len > frame_size - HEADER_SIZE - BCAST_LEN_SIZE)
        return -2;
    memcpy(frame, msg, len);
    return bcast_frame_and_queue(frame, (int)len, CMD_DATA, frame_size) ? 0 : -1;
}

size_t broadcast_message_max(void)
{
    size_t frame_size = atomic_load(&broadcast_frame_size_cfg);
    return frame_size > HEADER_SIZE + BCAST_LEN_SIZE ? frame_size - HEADER_SIZE - BCAST_LEN_SIZE : 0;
}

/* Frame a client's (or the host's) payload for the air and queue it: a raw
 * modem frame as it is, a message behind Mercury's header and length.
 * decoded_frame must have room for frame_size bytes. */
static bool bcast_frame_and_queue(uint8_t *decoded_frame, int frame_len,
                                  uint8_t kiss_cmd, size_t frame_size)
{
    /* CMD_DATA is used by two very different clients:
     *   - hermes-broadcast: a modem frame with a Mercury broadcast header
     *     already in place (PACKET_TYPE_BROADCAST_CONTROL/_DATA) → pass raw.
     *   - VARA beacons/pings: an unformatted KISS payload with no Mercury
     *     header, whose first byte is arbitrary → wrap it like an AX.25 frame
     *     so the receiver routes it to broadcast.
     *
     * The type bits alone are not enough: they are the top 3 of the first
     * byte, so 64 of 256 arbitrary first bytes look like a broadcast type --
     * 25%, including the whole lowercase alphabet.  A beacon starting with a
     * lowercase letter would be passed raw and lost.
     *
     * Frame LENGTH cannot be the second test either, tempting as it is.
     * hermes-broadcast does not always fill the modem frame: transmitter.c
     * sends payload frames as packet_size + RQ_HEADER_SIZE (== frame_size) but
     * CONFIG frames as packet_size alone, i.e. RQ_HEADER_SIZE short, and
     * relies on the zero-padding below to bring them up.  Requiring
     * frame_len == frame_size drops every config packet, and since its
     * receiver discards anything that is not exactly frame_size, the far end
     * never gets the RaptorQ configuration and can never start decoding.
     *
     * So validate the WHOLE header byte instead.  hermes-broadcast writes both
     * of its frame kinds with extension 0 (hermes_write_frame_header(...,
     * PACKET_RQ_CONFIG/PACKET_RQ_PAYLOAD, 0)), while a beacon's extension bits
     * are as arbitrary as the rest of its first byte.  Type plus a zero
     * extension takes the false-positive space from 64/256 to 2/256 (0.8%),
     * and to ZERO across a-z: the only printable ASCII that still collides is
     * a leading backtick. */
    /* Whether a payload is a modem frame or a message is SAID, not guessed.
     *
     * CMD_MODEM_FRAME means "already exactly one modem frame, transmit it
     * untouched".  Every other data-carrying command is a message, and gets
     * Mercury's 1-byte header and 2-byte length prefix so the far side can
     * recover its exact length from a frame the modem has zero-padded.
     *
     * There used to be an inference for CMD_DATA here, reading the payload's
     * own first byte to decide.  It was wrong in both directions and could not
     * be made right, because those are bytes the sender chooses: a message
     * beginning 0x60..0x9F was passed through unframed, and a real modem frame
     * sent under any other command was truncated by 3 bytes to make room for a
     * header it did not need.  That second case silently broke the UI's file
     * transfer.
     *
     * CMD_AX25 and CMD_AX25CALLSIGN are unchanged and always framed, which is
     * what VARA-compatible clients depend on. */
    bool is_raw_modem_frame = (kiss_cmd == CMD_MODEM_FRAME);

    /* hermes-broadcast / unformatted CMD_DATA frames never fragment: anything
     * larger than one modem frame is discarded (0x00/0x01 truncate instead). */
    if ((kiss_cmd == CMD_DATA || kiss_cmd == CMD_MODEM_FRAME) &&
        (size_t)frame_len > frame_size)
    {
        HLOGW("tcp-bcast", "Discarding broadcast frame: size %d exceeds modem frame size %zu",
              frame_len, frame_size);
        return false;
    }

    bool needs_wrap = !is_raw_modem_frame &&
                      (kiss_cmd == CMD_AX25 || kiss_cmd == CMD_AX25CALLSIGN ||
                       kiss_cmd == CMD_DATA);

    if (needs_wrap)
    {
        /* Persist the client's chat payload before it is shifted to make room
         * for the header + length prefix.  Raw hermes-broadcast frames are not
         * chat and are skipped; the printable-text filter also drops AX.25 /
         * Reticulum binary frames. */
        char my_call[CALLSIGN_MAX_SIZE];
        arq_conn_get_calls(my_call, NULL, NULL, CALLSIGN_MAX_SIZE);
        msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_TX, my_call, decoded_frame, (size_t)frame_len);

        /* Inject Mercury header + 2-byte payload-length prefix before the
         * payload, so the receiver can recover the exact frame length (the
         * modem zero-pads to frame_size). The length prefix is flagged in the
         * header, along with the sender's KISS framing (0x00 standard, 0x01
         * VARA callsign-compressed, 0x02 unformatted) so the receiving side can
         * mirror it. */
        size_t max_payload = frame_size - HEADER_SIZE - BCAST_LEN_SIZE;
        if ((size_t)frame_len > max_payload)
        {
            HLOGW("tcp-bcast", "Truncating VARA frame from %d to %zu to fit header+len",
                  frame_len, max_payload);
            frame_len = (int)max_payload;
        }
        uint8_t ext = BCAST_EXT_LEN_PREFIX;
        if (kiss_cmd == CMD_AX25)
            ext |= BCAST_EXT_KISS_STD;
        else if (kiss_cmd == CMD_DATA)
            ext |= BCAST_EXT_KISS_DATA;
        memmove(decoded_frame + HEADER_SIZE + BCAST_LEN_SIZE, decoded_frame, (size_t)frame_len);
        write_frame_header(decoded_frame, PACKET_TYPE_BROADCAST_DATA, ext);
        decoded_frame[HEADER_SIZE]     = (uint8_t)(((unsigned)frame_len >> 8) & 0xFF);
        decoded_frame[HEADER_SIZE + 1] = (uint8_t)((unsigned)frame_len & 0xFF);
        HLOGD("tcp-bcast", "Added Mercury broadcast header+len (cmd=0x%02X, payload=%d bytes)",
              kiss_cmd, frame_len);
        frame_len += HEADER_SIZE + BCAST_LEN_SIZE;
    }

    if ((size_t)frame_len > frame_size)
    {
        HLOGW("tcp-bcast", "Discarding broadcast frame: size %d exceeds modem frame size %zu",
              frame_len, frame_size);
        return false;
    }

    if ((size_t)frame_len < frame_size)
    {
        HLOGD("tcp-bcast", "Padding broadcast frame from %d to %zu bytes",
              frame_len, frame_size);
        memset(decoded_frame + frame_len, 0, frame_size - (size_t)frame_len);
    }

    write_buffer(data_tx_buffer_broadcast, decoded_frame, frame_size);
    HLOGI("tcp-bcast", "Broadcast frame queued for TX (%zu bytes, type=0x%02X)",
          frame_size, frame_header_packet_type(decoded_frame[0]));
    return true;
}

/*
 * Computes the payload slice and KISS command byte to send back to a broadcast
 * client.
 *
 * Length-prefixed frame (BCAST_EXT_LEN_PREFIX set in a BROADCAST_DATA header):
 * return exactly the original payload (header + 2-byte length stripped,
 * padding dropped) and reply with the sender's own KISS framing, carried in
 * the BCAST_EXT_KISS_STD / BCAST_EXT_KISS_DATA header bits: standard 0x00
 * (CMD_AX25, e.g. Reticulum) when _KISS_STD set, unformatted 0x02 (CMD_DATA,
 * e.g. a VARA beacon) when _KISS_DATA set, else CMD_AX25CALLSIGN (VARA) —
 * which is also what frames from pre-extension senders yield. This is detected
 * from the received frame itself, so it works on a receive-only station
 * regardless of the latched bcast_reply_cmd.
 *
 * Otherwise mirror the latched bcast_reply_cmd:
 *   CMD_DATA (hermes-broadcast): forward the full frame including the header.
 *   else (VARA legacy): strip the 1-byte Mercury header only.
 *
 * Sets *payload_out and *payload_len_out; returns the reply command byte.
 */
static uint8_t bcast_get_tx_payload(uint8_t *frame_buffer, size_t frame_size,
                                     uint8_t **payload_out, int *payload_len_out)
{
    /* A station message (the beacon) goes up whole, as it was sent: one
     * modem frame, at its own mode's size. */
    if (frame_size >= HEADER_SIZE &&
        frame_header_packet_type(frame_buffer[0]) == PACKET_TYPE_STATION)
    {
        *payload_out     = frame_buffer;
        *payload_len_out = (int)frame_size;
        return CMD_MODEM_FRAME;
    }

    /* A length-prefixed broadcast frame is self-describing: detect it from the
     * received frame's own header, independent of what the local client last
     * transmitted (bcast_reply_cmd defaults to CMD_DATA and is reset on every
     * client connect, so a receive-only station would otherwise forward the raw
     * padded frame). Deliver exactly the original payload and reply with the
     * sender's KISS command so a VARA client accepts it. */
    if (frame_size >= HEADER_SIZE + BCAST_LEN_SIZE &&
        frame_header_packet_type(frame_buffer[0]) == PACKET_TYPE_BROADCAST_DATA &&
        (frame_header_extension(frame_buffer[0]) & BCAST_EXT_LEN_PREFIX))
    {
        int len = ((int)frame_buffer[HEADER_SIZE] << 8) | (int)frame_buffer[HEADER_SIZE + 1];
        int max_len = (int)frame_size - HEADER_SIZE - BCAST_LEN_SIZE;
        if (len < 0) len = 0;
        if (len > max_len) len = max_len;
        *payload_out     = frame_buffer + HEADER_SIZE + BCAST_LEN_SIZE;
        *payload_len_out = len;
        uint8_t ext = frame_header_extension(frame_buffer[0]);
        if (ext & BCAST_EXT_KISS_STD)
            return CMD_AX25;
        if (ext & BCAST_EXT_KISS_DATA)
            return CMD_DATA;
        return CMD_AX25CALLSIGN;
    }

    /* Legacy / hermes-broadcast frames: mirror the latched client framing. */
    uint8_t reply_cmd = atomic_load_explicit(&bcast_reply_cmd, memory_order_relaxed);
    if (reply_cmd == CMD_DATA)
    {
        *payload_out     = frame_buffer;
        *payload_len_out = (int)frame_size;
    }
    else
    {
        *payload_out     = frame_buffer + HEADER_SIZE;
        *payload_len_out = (int)frame_size - HEADER_SIZE;
    }
    return reply_cmd;
}

/* Best-effort peer callsign from a "CALLSIGN: message" broadcast payload. */
static void bcast_store_peer(const uint8_t *payload, int len, char *peer, size_t peer_cap)
{
    for (int i = 0; i < len - 1; i++)
    {
        if (payload[i] == ':' && payload[i + 1] == ' ')
        {
            size_t n = (size_t)i;
            if (n >= peer_cap)
                n = peer_cap - 1;
            memcpy(peer, payload, n);
            peer[n] = '\0';
            return;
        }
    }
    peer[0] = '\0';
}

void broadcast_set_rx_tap(void (*tap)(const uint8_t *frame, size_t len, int mode, float snr))
{
    atomic_store(&bcast_rx_tap, tap);
}

/* Every broadcast frame the modem decodes, at the listen mode's size.
 *
 * Received chat is stored here, once, whoever is attached: it used to be
 * stored by the TCP client's worker only, so a station with no broadcast
 * client (an embedded host, or nobody at all) kept none of what it heard.
 * Raw hermes-broadcast/AX.25 frames are filtered out by the store's
 * printable-text check; the modem's zero padding is trimmed so trailing NULs
 * don't poison the next line.
 *
 * The host's tap sees every frame.  The TCP client gets it only while one is
 * attached: the RX ring is drained by that client's worker alone, and with
 * none, a full ring made the modem's RX thread wait for good. */
void broadcast_rx_frame(const uint8_t *frame, size_t len, int mode, float snr)
{
    uint8_t copy[MAX_PAYLOAD + 8];
    if (!frame || len == 0 || len > MAX_PAYLOAD)
        return;

    memcpy(copy, frame, len);
    uint8_t *payload_start;
    int payload_len;
    uint8_t cmd = bcast_get_tx_payload(copy, len, &payload_start, &payload_len);
    if (payload_len > 0 && cmd != CMD_MODEM_FRAME)   /* a beacon is not chat */
    {
        int text_len = payload_len;
        while (text_len > 0 && payload_start[text_len - 1] == '\0')
            text_len--;
        char peer[CALLSIGN_MAX_SIZE];
        bcast_store_peer(payload_start, text_len, peer, sizeof(peer));
        msg_store_feed(MSG_PLANE_BCAST, MSG_DIR_RX, peer, payload_start, (size_t)text_len);
    }

    void (*tap)(const uint8_t *, size_t, int, float) = atomic_load(&bcast_rx_tap);
    if (tap)
        tap(frame, len, mode, snr);

    /* Each frame behind its length: a station message is not the listen
     * mode's size, and the listen mode can change under buffered frames. */
    if (atomic_load(&bcast_client_present))
    {
        uint8_t rec[BCAST_RX_REC_HDR + MAX_PAYLOAD];
        uint16_t l = (uint16_t)len;
        memcpy(rec, &l, BCAST_RX_REC_HDR);
        memcpy(rec + BCAST_RX_REC_HDR, frame, len);
        write_buffer(data_rx_buffer_broadcast, rec, BCAST_RX_REC_HDR + len);
    }
}

void *send_thread(void *client_socket_ptr)
{
    int client_socket = *((int *)client_socket_ptr);
    size_t frame_size = atomic_load(&broadcast_frame_size_cfg);
    uint8_t *frame_buffer = NULL;
    uint8_t *kiss_buffer = NULL;

    if (frame_size == 0 || frame_size > MAX_PAYLOAD)
    {
        HLOGE("tcp-bcast", "Invalid broadcast frame size: %zu", frame_size);
        return NULL;
    }

    /* Size for the widest frame, not the listen mode's: each record says its
     * own size, and MAX_PAYLOAD is 1192 bytes, so this costs nothing. */
    frame_buffer = (uint8_t *)malloc(MAX_PAYLOAD);
    kiss_buffer = (uint8_t *)malloc((MAX_PAYLOAD * 2) + 3);

    if (!frame_buffer || !kiss_buffer)
    {
        HLOGE("tcp-bcast", "Failed to allocate memory for send buffer.");
        free(frame_buffer);
        free(kiss_buffer);
        return NULL;
    }

    while (!mercury_stop && !bcast_client_done)
    {
        /* Only this worker consumes the RX ring, and the server clears it
         * after joining us. broadcast_rx_frame writes each record whole, so
         * once its length is there the frame is too. Poll while none is. */
        if (size_buffer(data_rx_buffer_broadcast) < BCAST_RX_REC_HDR)
        {
            msleep(100);
            continue;
        }

        if (bcast_client_done)
            break;

        uint16_t rec_len;
        if (read_buffer(data_rx_buffer_broadcast, (uint8_t *)&rec_len, BCAST_RX_REC_HDR) < 0 ||
            rec_len == 0 || rec_len > MAX_PAYLOAD ||
            read_buffer(data_rx_buffer_broadcast, frame_buffer, rec_len) < 0)
            break;

        uint8_t *payload_start;
        int payload_len;
        uint8_t reply_cmd = bcast_get_tx_payload(frame_buffer, rec_len,
                                                  &payload_start, &payload_len);
        if (payload_len <= 0)
            continue;

        /* (received chat is stored where the frame is decoded:
         * broadcast_rx_frame) */
        int kiss_len = kiss_write_frame(payload_start, payload_len, reply_cmd, kiss_buffer);
        HLOGI("tcp-bcast", "Sending KISS frame to client: kiss_cmd=0x%02X payload=%d kiss_len=%d",
              reply_cmd, payload_len, kiss_len);
        if (send_all(client_socket, kiss_buffer, (size_t)kiss_len) < 0)
        {
            if (!mercury_stop && !bcast_client_done)
                HLOGW("tcp-bcast", "Error sending KISS broadcast frame (err=%d)",
                      sock_errno());
            break;
        }
    }

    free(frame_buffer);
    free(kiss_buffer);
    return NULL;
}

void *recv_thread(void *client_socket_ptr)
{
    int client_socket = *((int *)client_socket_ptr);
    size_t frame_size = atomic_load(&broadcast_frame_size_cfg);
    uint8_t *buffer = (uint8_t *)malloc(DATA_TX_BUFFER_SIZE);
    uint8_t decoded_frame[MAX_PAYLOAD];

    if (!buffer)
    {
        HLOGE("tcp-bcast", "Failed to allocate memory for recv buffer.");
        return NULL;
    }

    // Reset global KISS parser state for each new client session.
    kiss_reset_state();

    if (frame_size == 0 || frame_size > MAX_PAYLOAD)
    {
        HLOGE("tcp-bcast", "Invalid broadcast frame size: %zu", frame_size);
        goto cleanup;
    }

    HLOGI("tcp-bcast", "Receive thread started (expected frame_size=%zu)", frame_size);

    bool first_read = true;

    while (!mercury_stop && !bcast_client_done)
    {
        ssize_t received = recv(client_socket, (char *)buffer, DATA_TX_BUFFER_SIZE, 0);
        if (received > 0)
        {
            /* Nothing a web page sends is transmitted.  Checked on what is
             * read first, so it holds too for a client that waited in the
             * backlog and has since gone. */
            if (first_read && is_web_client_opening(buffer, received))
            {
                HLOGW("tcp-bcast", "broadcast connection is a web browser: closed. "
                      "This port is for KISS host programs");
                /* The server thread watches the socket, not this thread. */
                SOCK_SHUTDOWN(client_socket);
                break;
            }
            first_read = false;
            HLOGD("tcp-bcast", "recv %zd bytes from broadcast client", received);
            for (ssize_t i = 0; i < received; i++)
            {
                int frame_len = kiss_read(buffer[i], decoded_frame);
                if (frame_len <= 0)
                    continue;

                /* Re-read: see send_thread. */
                frame_size = atomic_load(&broadcast_frame_size_cfg);
                uint8_t kiss_cmd = kiss_last_command();
                HLOGI("tcp-bcast", "KISS frame decoded: cmd=0x%02X len=%d (listen-mode frame %zu)",
                      kiss_cmd, frame_len, frame_size);

                if (!bcast_process_decoded_frame(decoded_frame, frame_len, kiss_cmd, frame_size))
                    continue;
            }
        }
        else if (received == 0)
        {
            HLOGI("tcp-bcast", "Client disconnected.");
            break;
        }
        else if (received < 0)
        {
            int err = sock_errno();
            if (err == SOCK_EINTR)
                continue;
            if (err == SOCK_EAGAIN || err == SOCK_EWOULDBLOCK)
            {
                hermes_usleep(20000);
                continue;
            }
            /* The server thread shuts the socket down when the client has
             * gone, to wake this recv(); Windows then answers WSAESHUTDOWN
             * where Linux returns 0.  That is the client leaving, not an
             * error (N3JXB, closing VARA Terminal: "err=10058"). */
            if (err == SOCK_ESHUTDOWN)
            {
                HLOGI("tcp-bcast", "Client disconnected.");
                break;
            }
            HLOGW("tcp-bcast", "Error receiving TCP data (err=%d)", err);
            break;
        }
    }

cleanup:
    free(buffer);
    return NULL;
}


/* The independent broadcast thread can fail even after the engine has
 * reported startup. Include the endpoint and capture Winsock's error
 * before logging or closing the socket. */
static void broadcast_listener_error(int port, const char *operation)
{
    int err = sock_errno();
#if defined(_WIN32)
    HLOGE("tcp-bcast", "Broadcast unavailable: %s %s:%d failed (Winsock error %d)",
          operation, tnc_bind_address[0] ? tnc_bind_address : "0.0.0.0", port, err);
#else
    HLOGE("tcp-bcast", "Broadcast unavailable: %s %s:%d failed: %s (%d)",
          operation, tnc_bind_address[0] ? tnc_bind_address : "0.0.0.0", port, strerror(err), err);
#endif
}

void *tcp_server_thread(void *port_ptr)
{
    int tcp_port = *((int *)port_ptr);
    int tcp_socket, client_socket;
    struct sockaddr_in local_addr, client_addr;
    socklen_t client_addr_len = sizeof(client_addr);

    // Open TCP socket
    tcp_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (tcp_socket < 0)
    {
        broadcast_listener_error(tcp_port, "socket");
        return NULL;
    }

    if (sock_reuse_listen_addr(tcp_socket) < 0)
    {
        broadcast_listener_error(tcp_port, "SO_REUSEADDR");
        SOCK_CLOSE(tcp_socket);
        return NULL;
    }

    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sin_family = AF_INET;
    if (tnc_bind_sockaddr(&local_addr, "tcp-bcast") < 0)
    {
        SOCK_CLOSE(tcp_socket);
        return NULL;
    }
    local_addr.sin_port = htons(tcp_port);

    if (bind(tcp_socket, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
    {
        broadcast_listener_error(tcp_port, "bind");
        SOCK_CLOSE(tcp_socket);
        return NULL;
    }

    /* The server owns all descriptors; bounded waits avoid cross-thread close
     * races and work with both POSIX and Winsock nonblocking sockets. */
    if (set_nonblocking(tcp_socket) < 0)
    {
        broadcast_listener_error(tcp_port, "set_nonblocking");
        SOCK_CLOSE(tcp_socket);
        return NULL;
    }
    if (listen(tcp_socket, 1) < 0)
    {
        broadcast_listener_error(tcp_port, "listen");
        SOCK_CLOSE(tcp_socket);
        return NULL;
    }

    HLOGI("tcp-bcast", "Listening on TCP port %d", tcp_port);

    while (!mercury_stop)
    {
        struct pollfd listener = { .fd = tcp_socket, .events = POLLIN };
        int ready = poll(&listener, 1, 100);
        if (mercury_stop)
            break;
        if (ready == 0 || (ready < 0 && sock_errno() == SOCK_EINTR))
            continue;
        if (ready < 0 || (listener.revents & (POLLERR | POLLHUP | POLLNVAL)))
            break;
        client_addr_len = sizeof(client_addr);
        client_socket = accept(tcp_socket, (struct sockaddr *)&client_addr, &client_addr_len);
        if (client_socket < 0)
        {
            int err = sock_errno();
            if (err == SOCK_EINTR || err == SOCK_EAGAIN || err == SOCK_EWOULDBLOCK)
                continue;
            HLOGE("tcp-bcast", "Failed to accept client connection: %s", strerror(errno));
            if (mercury_stop)
                break; // Exit if shutdown flag is set
            continue; // Retry accepting a connection
        }

        if (mercury_stop || set_nonblocking(client_socket) < 0)
        {
            SOCK_CLOSE(client_socket);
            continue;
        }

        /* Known and left alone (#588): a second client waits in the listen
         * backlog while one holds this port, and any KISS frame it sends
         * then is read and transmitted once it is accepted, however late.
         * That holds even when it has given up: on Linux a client that
         * aborts with a reset (SO_LINGER 0) still has its buffered frame
         * returned by recv() before ECONNRESET.  A plain close() or a crash
         * ends with FIN, not a reset, so only that deliberate abort hits
         * this, and no KISS client is known to do it.  If late frames from
         * queued clients ever matter, refuse a second client here as the
         * control and data ports do. */
#if defined(SO_NOSIGPIPE)
        int opt = 1;
        setsockopt(client_socket, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&opt, sizeof(opt));
#endif
        HLOGI("tcp-bcast", "Client connected.");

        bcast_client_done = false;
        atomic_store_explicit(&bcast_reply_cmd, CMD_DATA, memory_order_relaxed);
        atomic_store(&bcast_client_present, true);

        /* New client, clean slate: drop any partial broadcast line left in the
         * store's feed buffer from the previous client. */
        msg_store_reset(MSG_PLANE_BCAST, MSG_DIR_RX);
        msg_store_reset(MSG_PLANE_BCAST, MSG_DIR_TX);

        pthread_t recv_tid, send_tid;

        if (pthread_create(&recv_tid, NULL, recv_thread, &client_socket) != 0)
        {
            SOCK_CLOSE(client_socket);
            continue;
        }
        bool send_started = pthread_create(&send_tid, NULL, send_thread, &client_socket) == 0;
        if (!send_started)
            bcast_client_done = true;

        /* recv_thread normally notices a clean FIN (recv()==0) and exits on
         * its own, letting the join below return.  Do not trust that alone:
         * if the client half-drops the link without a FIN -- or a non-blocking
         * read races the close -- recv_thread spins on EAGAIN forever and this
         * thread never returns to accept(), so the listen backlog fills and the
         * NEXT client's connect() hangs.  Watch the socket directly and, on
         * hangup/error, shut it down so recv() unblocks.  shutdown() keeps the
         * descriptor owned by this thread until the join, avoiding the
         * cross-thread close race. */
        while (!mercury_stop)
        {
            struct pollfd cfd = { .fd = client_socket, .events = POLLIN | POLLERR | POLLHUP };
            int r = poll(&cfd, 1, 100);
            if (mercury_stop)
                break;
            if (r < 0 && sock_errno() == SOCK_EINTR)
                continue;
            if (r <= 0)
                continue;
            if (cfd.revents & (POLLERR | POLLHUP | POLLNVAL))
                break;
            if (cfd.revents & POLLIN)
            {
                /* recv_thread consumes the data; peek to tell data from EOF. */
                char probe;
                ssize_t got = recv(client_socket, &probe, 1, MSG_PEEK);
                if (got == 0)
                    break; /* EOF: peer sent FIN */
                if (got < 0 && sock_errno() != SOCK_EAGAIN && sock_errno() != SOCK_EWOULDBLOCK)
                    break; /* reset or other error */
            }
        }
        SOCK_SHUTDOWN(client_socket);
        pthread_join(recv_tid, NULL);
        bcast_client_done = true;
        atomic_store(&bcast_client_present, false);
        if (send_started)
            pthread_join(send_tid, NULL);
        clear_buffer(data_rx_buffer_broadcast);

        SOCK_CLOSE(client_socket);
        HLOGI("tcp-bcast", "Waiting for a new client to connect...");
    }

    SOCK_CLOSE(tcp_socket);
    return NULL;
}

/*********** TNC / radio functions ***********/
void ptt_on()
{
    arq_set_trx(TX);
    if (radio_io_enabled())
        radio_io_key_on();
    /* Queue "PTT ON\r" asynchronously so a transient write failure on the
     * non-blocking CTL socket does NOT set NET_RESTART and kill the DATA
     * socket (which would send EOF to uucico and abort the UUCP session).
     * The PTT state change (arq_set_trx(TX)) is already synchronous and
     * is what the modem RX thread actually polls; the TCP notification to
     * uucpd is informational only. */
    (void)tnc_queue_line_critical("PTT ON\r");
    HLOGI("radio", "TX enabled (PTT ON)");
}

void ptt_off()
{
    arq_set_trx(RX);
    if (radio_io_enabled())
        radio_io_key_off();
    /* Same reasoning as ptt_on(): queue asynchronously. */
    (void)tnc_queue_line_critical("PTT OFF\r");
    HLOGI("radio", "TX disabled (PTT OFF)");
}

void tnc_send_connected()
{
    char buffer[128];
    char my_call[CALLSIGN_MAX_SIZE], src[CALLSIGN_MAX_SIZE], dst[CALLSIGN_MAX_SIZE];
    arq_conn_get_calls(my_call, src, dst, CALLSIGN_MAX_SIZE);
    const char *source_call = src[0] ? src : my_call;
    const char *dest_call   = dst[0] ? dst : my_call;
    int bw = arq_reported_bandwidth_hz();   /* separate locked call, AFTER the getter returns */
    /* a new session: its idle time counts from now, no DISCONNECT yet */
    atomic_store(&tnc_last_data_rx_ms, monotonic_ms());
    atomic_store(&tnc_last_host_traffic_ms, monotonic_ms());
    atomic_store(&tnc_last_disconnect_ms, 0);
    atomic_store(&tnc_disconnect_passed, false);
    atomic_store(&tnc_session_up, true);
    snprintf(buffer, sizeof(buffer), "CONNECTED %s %s %d\r",
             source_call, dest_call, bw);
    if (tnc_queue_line_critical(buffer) < 0)
        HLOGW("tcp-ctl", "Error queuing connected message");
}

void tnc_send_cqframe(const char *source_call, int bw_hz)
{
    char buffer[128];

    if (!source_call || source_call[0] == '\0')
        return;

    snprintf(buffer, sizeof(buffer), "CQFRAME %s %d\r", source_call, bw_hz);
    if (tnc_queue_line(buffer) < 0)
        HLOGW("tcp-ctl", "Error queuing CQFRAME message");
}

void tnc_send_pending()
{
    if (tnc_queue_line_critical("PENDING\r") < 0)
        HLOGW("tcp-ctl", "Error queuing pending message");
}

void tnc_send_cancelpending()
{
    if (tnc_queue_line_critical("CANCELPENDING\r") < 0)
        HLOGW("tcp-ctl", "Error queuing cancelpending message");
}

void tnc_send_disconnected()
{
    char buffer[128];
    snprintf(buffer, sizeof(buffer), "DISCONNECTED\r");
    atomic_store(&tnc_last_disconnect_ms, 0);
    atomic_store(&tnc_disconnect_passed, false);
    atomic_store(&tnc_session_up, false);
    if (tnc_queue_line_critical(buffer) < 0)
    {
        HLOGW("tcp-ctl", "Error queuing disconnected message");
        /* A lost DISCONNECTED is unrecoverable for the host: Pat/Winlink sit
         * there forever waiting for a connect result.  The queue path is
         * lossy by design (telemetry must not block a modem thread), so when
         * it is backed up, deliver this one state change straight to the
         * control socket instead of dropping it.  tcp_write() is mutex-guarded
         * and non-blocking, so this cannot stall the ARQ event loop. */
        (void)tcp_write(CTL_TCP_PORT, (uint8_t *)buffer, strlen(buffer));
    }
}

void tnc_send_registered(const char *callsign)
{
    char buffer[128];
    snprintf(buffer, sizeof(buffer), "REGISTERED %s\r", callsign);
    if (tnc_queue_line_critical(buffer) < 0)
        HLOGW("tcp-ctl", "Error queuing registered message");
}

void tnc_send_buffer(uint32_t bytes)
{
    char buffer[64];
    int last = atomic_load_explicit(&tnc_last_buffer_sent, memory_order_relaxed);

    if (last >= 0 && (uint32_t)last == bytes)
        return;

    snprintf(buffer, sizeof(buffer), "BUFFER %u\r", bytes);
    if (tnc_queue_line(buffer) == 0)
    {
        atomic_store_explicit(&tnc_last_buffer_sent, (int)bytes, memory_order_relaxed);
        atomic_store_explicit(&tnc_last_buffer_ms, monotonic_ms(), memory_order_relaxed);
        if (bytes > 0)
            atomic_store(&tnc_last_host_traffic_ms, monotonic_ms());
    }
}

/* Sent right after every CONNECTED, as VARA does, on a station with [crypto]
 * on (never with it off: the host gets what it got before encryption existed,
 * arq.c).  VARA's line has no room for the peer's key fingerprint; Mercury
 * logs it instead. */
void tnc_send_encryption(bool encrypted)
{
    const char *line = encrypted ? "ENCRYPTED LINK\r" : "UNENCRYPTED LINK\r";

    if (tnc_queue_line_critical(line) < 0)
        HLOGW("tcp-ctl", "Error queuing encryption status");
}

/* VARA's station status, after the REGISTERED lines with [crypto] optional or
 * required (the callers skip it with [crypto] off, so the host sees what it
 * saw before encryption existed): whether this station can encrypt the
 * sessions its client makes and answers now.  READY (no ENCRYPT OFF from this
 * client), else DISABLED.  The same line answers ENCRYPT ON|OFF (Mercury's
 * own command), DISABLED also with [crypto] off, where ON changes nothing. */
void tnc_send_crypto_status(void)
{
    bool on = arq_crypto_mode() != ARQ_CRYPTO_OFF && !arq_crypto_client_off();

    if (tnc_queue_line_critical(on ? "ENCRYPTION READY\r" : "ENCRYPTION DISABLED\r") < 0)
        HLOGW("tcp-ctl", "Error queuing encryption station status");
}

void tnc_send_cleantxbuffer(bool dropped_any)
{
    if (tnc_queue_line_critical(dropped_any ? "CLEANTXBUFFER OK\r"
                                            : "CLEANTXBUFFER BUFFEREMPTY\r") < 0)
        HLOGW("tcp-ctl", "Error queuing CLEANTXBUFFER reply");
}

/* Station ID (#754), only to a host that sent CWID ON (arq.c). */
void tnc_send_idsent(const char *call)
{
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "IDSENT %s\r", call ? call : "");
    if (tnc_queue_line(buffer) < 0)
        HLOGW("tcp-ctl", "Error queuing IDSENT message");
}

void tnc_send_idheard(const char *call, int snr_db)
{
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "IDHEARD %s %d\r", call ? call : "", snr_db);
    if (tnc_queue_line(buffer) < 0)
        HLOGW("tcp-ctl", "Error queuing IDHEARD message");
}

/* TNC notification callbacks registered into the ARQ layer.  Decouples ARQ
 * from this file: ARQ calls arq_tnc_send_*(), which dispatch here. */
static const arq_tnc_callbacks_t g_arq_tnc_cbs = {
    .send_pending       = tnc_send_pending,
    .send_cancelpending = tnc_send_cancelpending,
    .send_connected     = tnc_send_connected,
    .send_cqframe       = tnc_send_cqframe,
    .send_disconnected  = tnc_send_disconnected,
    .send_buffer        = tnc_send_buffer,
    .send_registered    = tnc_send_registered,
    .send_encryption    = tnc_send_encryption,
    .send_crypto_status = tnc_send_crypto_status,
    .send_bitrate       = tnc_send_bitrate_progress,
    .send_cleantxbuffer = tnc_send_cleantxbuffer,
    .send_idsent        = tnc_send_idsent,
    .send_idheard       = tnc_send_idheard,
};

void tnc_send_sn(float snr)
{
    char buffer[64];
    uint32_t bits;
    memcpy(&bits, &snr, sizeof bits);
    atomic_store_explicit(&last_sn_bits, bits, memory_order_relaxed);
    snprintf(buffer, sizeof(buffer), "SN %.1f\r", snr);
    (void)tnc_queue_line(buffer);
}

void tnc_send_busy(bool busy)
{
    /* VARA-compatible channel-occupancy notification: hosts (BPQ32,
     * Winlink) already understand "BUSY ON" / "BUSY OFF".  Edge-triggered by
     * the caller (the channel-busy detector), so this only fires on a real
     * CLEAR<->BUSY transition — which is why it goes out on the critical path
     * with the other state notifications.  There is no periodic refresh: a
     * dropped "BUSY ON" leaves a scanning host stepping over an occupied
     * channel until the next transition, which may be a whole QSO away. */
    (void)tnc_queue_line_critical(busy ? "BUSY ON\r" : "BUSY OFF\r");
}

void tnc_send_bitrate(uint32_t speed_level, uint32_t bps)
{
    char buffer[64];
    atomic_store_explicit(&last_bitrate_sl, speed_level, memory_order_relaxed);
    atomic_store_explicit(&last_bitrate_bps, bps, memory_order_relaxed);
    snprintf(buffer, sizeof(buffer), "BITRATE (%u) %u BPS\r", speed_level, bps);
    (void)tnc_queue_line(buffer);
}

/* A BITRATE line to say the link is still being worked on (the ARQ's
 * calling keepalive, arq.c call_progress): the rate given, unless the last
 * BITRATE sent was for the same speed level, whose rate it repeats -- the
 * modem's, from the codec, where the caller's is from the mode table (an
 * MFSK CALL read 63 bps from the modem and 58 from the table). */
void tnc_send_bitrate_progress(uint32_t speed_level, uint32_t bps)
{
    if (atomic_load_explicit(&last_bitrate_sl, memory_order_relaxed) == speed_level) {
        uint32_t last = atomic_load_explicit(&last_bitrate_bps, memory_order_relaxed);
        if (last) bps = last;
    }
    tnc_send_bitrate(speed_level, bps);
}

void tnc_send_monitor(const char *mode_name, const char *kind,
                      const char *detail, float snr_db)
{
    /* The longest is a gateway beacon's: a 9-character call, a 10-digit
     * frequency, six services and SNR=-12.3 make 126 bytes.  A cut line
     * would lose its \r and run into the next one. */
    char buffer[160];

    if (!mode_name) mode_name = "UNKNOWN";
    if (!kind)      kind = "FRAME";
    if (!detail)    detail = "";

    snprintf(buffer, sizeof(buffer), "MONITOR %s %s %s SNR=%.1f\r",
             mode_name, kind, detail, (double)snr_db);
    (void)tnc_queue_line(buffer);
}

float tnc_get_last_snr(void)
{
    uint32_t bits = atomic_load_explicit(&last_sn_bits, memory_order_relaxed);
    float val;
    memcpy(&val, &bits, sizeof val);
    return val;
}

uint32_t tnc_get_last_bitrate_bps(void)
{
    return atomic_load_explicit(&last_bitrate_bps, memory_order_relaxed);
}

void interfaces_set_broadcast_frame_size(size_t broadcast_frame_size)
{
    atomic_store(&broadcast_frame_size_cfg, broadcast_frame_size);
}

size_t interfaces_get_broadcast_frame_size(void)
{
    return atomic_load(&broadcast_frame_size_cfg);
}

/* A listener is up once it is LISTENING -- or already CONNECTED: the HERMES
 * stations' uucpd connects the instant the port opens, and on a Pi it got in
 * (and sent MYCALL, LISTEN ON, ...) 18 ms into startup, before this thread
 * looked.  Waiting for exactly LISTENING then timed out on a healthy port
 * ("ARQ listeners failed to start (ctl=3 data=3)"), init failed, and the
 * station sat deaf until the next restart. */
static bool port_up(int status) { return status == NET_LISTENING || status == NET_CONNECTED; }

static int wait_port_up(int port_type, int timeout_ms)
{
    for (int waited = 0; ; waited += 10)
    {
        int st = net_get_status(port_type);
        if (port_up(st) || waited >= timeout_ms)
            return st;
        hermes_usleep(10000);
    }
}

int interfaces_init(int arq_tcp_base_port, int broadcast_tcp_port, size_t broadcast_frame_size)
{
    arq_set_tnc_callbacks(&g_arq_tnc_cbs);
    arq_tcp_base_port_cfg = arq_tcp_base_port;
    broadcast_tcp_port_cfg = broadcast_tcp_port;
    atomic_store(&broadcast_frame_size_cfg, broadcast_frame_size);
    memset(tid_started, 0, sizeof(tid_started));

    /*************** ARQ TCP ports *******************/
    net_set_status(CTL_TCP_PORT, NET_NONE);
    net_set_status(DATA_TCP_PORT, NET_NONE);
    if (!tnc_txq)
        tnc_txq = circular_buf_init(tnc_txq_storage, TNC_TXQ_SIZE);
    atomic_store_explicit(&tnc_txq_open, true, memory_order_release);
    atomic_store_explicit(&tnc_last_buffer_sent, -1, memory_order_relaxed);

    if (pthread_create(&tid[0], NULL, arq_reactor_thread, (void *)&arq_tcp_base_port_cfg) != 0)
    {
        HLOGE("tcp", "Failed to start ARQ reactor thread");
        dispose_tnc_tx_queue();
        return EXIT_FAILURE;
    }
    tid_started[0] = true;

    /* The reactor opens its two listeners asynchronously.  Wait for both to
     * reach LISTENING so a bind failure (bad base port, port already in use,
     * privileged port) is reported here as an init failure, not as a
     * background mercury_stop that tears the process down *after*
     * mercury_engine_init() has already returned success — the confusing
     * "Mercury engine initialised" immediately followed by "Shutting down"
     * and an alarm-killed shutdown. */
    int ctl_status  = wait_port_up(CTL_TCP_PORT, 3000);
    int data_status = wait_port_up(DATA_TCP_PORT, 3000);
    if (!port_up(ctl_status) || !port_up(data_status))
    {
        HLOGE("tcp", "ARQ listeners failed to start (ctl=%d data=%d)",
              ctl_status, data_status);
        mercury_stop = true;
        pthread_join(tid[0], NULL);
        tid_started[0] = false;
        dispose_tnc_tx_queue();
        return EXIT_FAILURE;
    }


    /*************** BROADCAST TCP ports **************/
    // Create TCP BROADCAST server thread
    if (pthread_create(&tid[6], NULL, tcp_server_thread, (void *)&broadcast_tcp_port_cfg) != 0)
    {
        HLOGE("tcp", "Failed to start broadcast TCP thread");
        mercury_stop = true;
        if (tid_started[0])
        {
            pthread_join(tid[0], NULL);
            tid_started[0] = false;
        }
        dispose_tnc_tx_queue();
        return EXIT_FAILURE;
    }
    tid_started[6] = true;

    
    return EXIT_SUCCESS;
}

void interfaces_shutdown()
{
    int i;

    for (i = 0; i < 7; i++)
    {
        if (tid_started[i])
        {
            pthread_join(tid[i], NULL);
            tid_started[i] = false;
        }
    }
    dispose_tnc_tx_queue();
}
