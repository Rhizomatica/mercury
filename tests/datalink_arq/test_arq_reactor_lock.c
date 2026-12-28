/*
 * #579 regression: the TCP reactor never waits on the session lock
 *
 * The event loop delivers a session's received bytes into data_rx_buffer_arq
 * under g_sess_lock, and write_buffer waits on a full ring for its reader,
 * the TCP reactor.  Before #590 the reactor took g_sess_lock for its BUFFER
 * report (arq_get_runtime_snapshot, arq_is_link_connected) before draining
 * the ring, so a delivery larger than the ring's free room at that moment
 * left both threads waiting on each other for good: on the #579 bench the
 * receiver's log ended on three 2300-byte car_rx lines, the fourth never
 * fitting the 8 kB ring of the time.
 *
 * This holds the real g_sess_lock in the real cb_deliver_rx_data, blocked on
 * a full ring, and calls what the reactor calls (arq_buffer_bytes_nowait,
 * arq_link_connected_now, arq_call_in_progress, arq_discard_stale_rx) before
 * it drains the ring.  Each must return; if one waits on the lock, the test
 * reports the deadlock and stops.
 *
 * arq.c is included, as test_tcp_interfaces.c includes tcp_interfaces.c, for
 * its static lock and callbacks.  No ARQ thread is started.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "../../datalink_arq/arq.c"
#include <math.h>

#include <stdio.h>
#include <unistd.h>

#include "unity.h"

/* ---- what arq.c takes from the modem and its threads ---- */

cbuf_handle_t data_rx_buffer_arq;
cbuf_handle_t data_tx_buffer_arq;
cbuf_handle_t data_tx_buffer_arq_control;

int  arq_modem_queue_init(size_t capacity) { (void)capacity; return 0; }
void arq_modem_queue_shutdown(void) { }
static arq_action_t last_action;
int  arq_modem_enqueue(const arq_action_t *action) { last_action = *action; return 0; }
bool arq_modem_dequeue(arq_action_t *action, int timeout_ms) { (void)action; (void)timeout_ms; return false; }
void arq_modem_set_event_fn(void (*fn)(int mode, bool ptt_on)) { (void)fn; }
bool arq_modem_channel_busy(void) { return false; }
void arq_modem_crc_seed(uint16_t seed) { (void)seed; }
void arq_modem_floor_mode(int mode) { (void)mode; }
void arq_modem_ptt_off(void) { }
void arq_modem_cut_tx(const char *why) { (void)why; }
int  arq_modem_preferred_rx_mode(const arq_session_t *sess) { (void)sess; return 0; }
int  arq_modem_preferred_tx_mode(const arq_session_t *sess) { (void)sess; return 0; }

/* tcp_interfaces.c: whether a data client or the host reads the ring. */
static atomic_bool reader_attached;
bool tnc_rx_reader_attached(void) { return atomic_load(&reader_attached); }

/* ---- the #579 shape ---- */

#define FRAME   2300                                  /* a full carousel frame's payload */
#define NFRAMES (DATA_RX_BUFFER_SIZE / FRAME + 4)     /* more than the ring holds */
#define TOTAL   ((size_t)FRAME * NFRAMES)

static uint8_t       *received;
static atomic_bool    delivered_all;
static atomic_bool    reactor_done;
static atomic_int     reactor_step;                   /* the call it is in, for the report */
static bool           saw_connected_answer, saw_call_in_progress;
static int            buffer_figure = -1;

static const char *const step_name[] = {
    "start", "arq_buffer_bytes_nowait", "arq_link_connected_now",
    "arq_call_in_progress", "arq_discard_stale_rx", "drain", "done",
};

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void pause_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static uint8_t pattern_byte(size_t i) { return (uint8_t)(i * 31u + 7u); }

/* The event loop: one dispatch delivering a carousel burst, under the lock. */
static void *event_loop(void *arg)
{
    (void)arg;
    uint8_t frame[FRAME];
    pthread_mutex_lock(&g_sess_lock);
    for (int f = 0; f < NFRAMES; f++)
    {
        for (size_t i = 0; i < FRAME; i++)
            frame[i] = pattern_byte((size_t)f * FRAME + i);
        cb_deliver_rx_data(frame, FRAME);         /* waits on a full ring */
    }
    pthread_mutex_unlock(&g_sess_lock);
    atomic_store(&delivered_all, true);
    return NULL;
}

/* The reactor's pass: what it asks the ARQ before it drains the ring. */
static void *reactor(void *arg)
{
    (void)arg;
    atomic_store(&reactor_step, 1);
    buffer_figure = arq_buffer_bytes_nowait();
    atomic_store(&reactor_step, 2);
    bool connected = false;
    saw_connected_answer = arq_link_connected_now(&connected);
    atomic_store(&reactor_step, 3);
    saw_call_in_progress = arq_call_in_progress();
    atomic_store(&reactor_step, 4);
    arq_discard_stale_rx();                       /* gives up after ~1 s */
    atomic_store(&reactor_step, 5);

    size_t have = 0;
    uint8_t buf[4096];
    uint64_t until = mono_ms() + 10000;
    while (have < TOTAL && mono_ms() < until)
    {
        size_t n = size_buffer(data_rx_buffer_arq);
        if (n > sizeof(buf)) n = sizeof(buf);
        if (n > TOTAL - have) n = TOTAL - have;
        if (n > 0 && read_buffer(data_rx_buffer_arq, buf, n) == 0)
        {
            memcpy(received + have, buf, n);
            have += n;
        }
        else
            pause_ms(1);
    }
    atomic_store(&reactor_step, 6);
    atomic_store(&reactor_done, true);
    return NULL;
}

static uint8_t rx_storage[DATA_RX_BUFFER_SIZE];

void setUp(void)
{
    g_evq_head = g_evq_tail = g_evq_count = 0;
    atomic_store(&g_payload_sent, 0);
    atomic_store(&g_payload_written, 0);
    data_rx_buffer_arq = circular_buf_init(rx_storage, DATA_RX_BUFFER_SIZE);
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    g_initialized = true;
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    g_rx_dropped = 0;
    g_rx_abort_sent = false;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_init(&g_bus));
    atomic_store(&g_cmd_sent, 0);             /* a test may leave commands unhandled */
    atomic_store(&g_cmd_handled, 0);
    atomic_store(&reader_attached, true);
    received = calloc(1, TOTAL);
}

void tearDown(void)
{
    free(received);
    g_initialized = false;
    arq_cmd_msg_t left;                       /* a test's ABORT, not read: freed */
    while (chan_size(g_bus.tcp_cmd) > 0 && arq_channel_bus_recv_cmd(&g_bus, &left) == 0)
        ;
    arq_channel_bus_close(&g_bus);
    arq_channel_bus_dispose(&g_bus);
    circular_buf_free(data_rx_buffer_arq);
    circular_buf_free(g_app_tx_buf);
}

static void expect_event(arq_event_id_t id)
{
    arq_event_t ev;
    pthread_mutex_lock(&g_evq_lock);
    bool got = evq_pop_locked(&ev);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(id, ev.id);
}

/* The decoder can release its lock under the old answer, then enqueue
 * only when a different session is current. The event belongs to the
 * answer that matched the frame, not the one current at enqueue. */
void test_queue_keeps_the_session_of_the_decoded_round(void)
{
    uint8_t frame[10] = { 0x11, 0x22, 0, 0x33, 0x44, 0, 0x55, 0x66 };
    uint16_t crc = freedv_gen_crc16(frame, 8);
    uint16_t seed = 0x38B1;
    frame[8] = (uint8_t)((crc ^ seed) >> 8);
    frame[9] = (uint8_t)(crc ^ seed);
    uint16_t saved = g_sess.crc_seed;
    g_sess.crc_seed = 0x41B2;
    arq_event_t round = { .id = ARQ_EV_RX_CAROUSEL, .mode = FREEDV_MODE_DATAC16,
                          .from_control = true };
    enqueue_round(&round, frame, sizeof(frame));
    g_sess.crc_seed = saved;
    arq_event_t ev;
    pthread_mutex_lock(&g_evq_lock);
    bool got = evq_pop_locked(&ev);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_RX_CAROUSEL, ev.id);
    TEST_ASSERT_EQUAL_UINT16(seed, ev.rx_frame_seed);
    TEST_ASSERT_EQUAL_UINT(8, ev.payload_len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(frame, ev.payload, 8);

    /* A floor listener also supplies the seed it applied. Keep both
     * independent up to dispatch, even if they disagree. */
    uint16_t listener = 0x41B2;
    arq_handle_carousel_frame(frame, sizeof(frame), MERCURY_MODE_MFSK_N32,
                              false, 0.0f, 20, 0.0f, listener);
    pthread_mutex_lock(&g_evq_lock);
    got = evq_pop_locked(&ev);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_RX_CAROUSEL, ev.id);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, ev.mode);
    TEST_ASSERT_EQUAL_UINT16(listener, ev.rx_listener_seed);
    TEST_ASSERT_EQUAL_UINT16(seed, ev.rx_frame_seed);
    TEST_ASSERT_EQUAL_UINT(8, ev.payload_len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(frame, ev.payload, 8);

    /* A plain trailer, an empty payload and an oversized round cannot
     * become a seeded event or be truncated into a different one. */
    frame[8] = (uint8_t)(crc >> 8);
    frame[9] = (uint8_t)crc;
    enqueue_round(&round, frame, sizeof(frame));
    enqueue_round(&round, frame, 2);
    uint8_t large[sizeof(ev.payload) + 3] = {0};
    enqueue_round(&round, large, sizeof(large));
    TEST_ASSERT_EQUAL_UINT(0, g_evq_count);
}

/* A host burst while the event loop is still in a dispatch. Closing the
 * buffered channel lets the real bridge drain it synchronously. */
void test_payload_burst_leaves_room_for_disconnect(void)
{
    enum { CHUNK = 128 };
    uint8_t bytes[8192];     /* 64 writes, one per event queue slot */
    for (size_t i = 0; i < sizeof(bytes); ++i)
        bytes[i] = (uint8_t)(i / CHUNK + i);
    for (size_t i = 0; i < sizeof(bytes); i += CHUNK)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(bytes + i, CHUNK));
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_DISCONNECT };
    handle_cmd(&cmd);

    TEST_ASSERT_EQUAL_size_t(sizeof(bytes), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, received, sizeof(bytes)));
    TEST_ASSERT_EQUAL_MEMORY(bytes, received, sizeof(bytes));
    expect_event(ARQ_EV_APP_DATA_READY);
    expect_event(ARQ_EV_APP_DISCONNECT);
    TEST_ASSERT_EQUAL_size_t(0, g_evq_count);
}

void test_ready_notifications_do_not_cross_other_events_or_a_drain(void)
{
    g_evq_head = g_evq_tail = ARQ_EV_QUEUE_CAP - 1;
    arq_event_t ready = { .id = ARQ_EV_APP_DATA_READY };
    arq_event_t done = { .id = ARQ_EV_TX_COMPLETE };
    evq_push(&ready);
    evq_push(&ready);          /* tail wrapped to zero */
    evq_push(&done);
    evq_push(&done);
    evq_push(&ready);
    evq_push(&ready);
    expect_event(ready.id);
    expect_event(done.id);
    expect_event(done.id);
    expect_event(ready.id);
    TEST_ASSERT_EQUAL_size_t(0, g_evq_count);
    evq_push(&ready);
    expect_event(ready.id);
    TEST_ASSERT_EQUAL_size_t(0, g_evq_count);
}

void test_reactor_drains_while_a_delivery_waits_under_the_session_lock(void)
{
    atomic_store(&delivered_all, false);
    atomic_store(&reactor_done, false);
    atomic_store(&reactor_step, 0);

    pthread_t et, rt;
    pthread_create(&et, NULL, event_loop, NULL);

    /* The ring full and the event loop waiting on it, the lock held. */
    uint64_t until = mono_ms() + 5000;
    while (size_buffer(data_rx_buffer_arq) + FRAME <= DATA_RX_BUFFER_SIZE && mono_ms() < until)
        pause_ms(1);
    pause_ms(50);
    TEST_ASSERT_FALSE_MESSAGE(atomic_load(&delivered_all), "the delivery never had to wait");
    int busy = pthread_mutex_trylock(&g_sess_lock);
    if (busy == 0)
        pthread_mutex_unlock(&g_sess_lock);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, busy, "the event loop is not holding the session lock");

    pthread_create(&rt, NULL, reactor, NULL);
    until = mono_ms() + 15000;
    while (!(atomic_load(&reactor_done) && atomic_load(&delivered_all)) && mono_ms() < until)
        pause_ms(5);
    if (!atomic_load(&reactor_done) || !atomic_load(&delivered_all))
    {
        /* Both threads are stuck on the lock and the ring for good: nothing
         * after this can run beside them. */
        printf("%s:%d:%s:FAIL: the reactor waited on the session lock in %s "
               "while the event loop waited on it (#579 deadlock)\n",
               __FILE__, __LINE__, __func__, step_name[atomic_load(&reactor_step)]);
        fflush(stdout);
        _exit(1);
    }
    pthread_join(rt, NULL);
    pthread_join(et, NULL);

    TEST_ASSERT_FALSE(saw_connected_answer);      /* the lock was busy: no answer, no wait */
    TEST_ASSERT_TRUE(saw_call_in_progress);       /* busy reads as a call: the safe answer */
    TEST_ASSERT_EQUAL_INT(0, buffer_figure);      /* nothing of ours queued */
    for (size_t i = 0; i < TOTAL; i++)            /* the discard left a live session's bytes */
        if (received[i] != pattern_byte(i))
            TEST_FAIL_MESSAGE("received bytes differ from those delivered");
}

/* ---- no reader: drop, never wait ---- */

/* The event loop's delivery, which must end by deadline_ms; a stuck one is
 * reported and the binary stops (it holds the lock for good). */
static void deliver_burst_by(uint64_t deadline_ms, const char *what, int line)
{
    atomic_store(&delivered_all, false);
    pthread_t et;
    pthread_create(&et, NULL, event_loop, NULL);
    while (!atomic_load(&delivered_all) && mono_ms() < deadline_ms)
        pause_ms(2);
    if (!atomic_load(&delivered_all))
    {
        printf("%s:%d:%s:FAIL: the event loop waited on a full ring with nothing reading it\n",
               __FILE__, line, what);
        fflush(stdout);
        _exit(1);
    }
    pthread_join(et, NULL);
}

/* The ring holds the burst's first bytes, intact; the rest was counted. */
static void assert_ring_holds_the_start(void)
{
    size_t n = size_buffer(data_rx_buffer_arq);
    TEST_ASSERT_EQUAL_size_t(DATA_RX_BUFFER_SIZE, n);
    TEST_ASSERT_EQUAL_INT(0, read_buffer(data_rx_buffer_arq, received, n));
    for (size_t i = 0; i < n; i++)
        if (received[i] != pattern_byte(i))
            TEST_FAIL_MESSAGE("the kept bytes differ from the first ones delivered");
    TEST_ASSERT_EQUAL_size_t(TOTAL - DATA_RX_BUFFER_SIZE, g_rx_dropped);
}

void test_no_reader_keeps_what_fits_and_drops_the_rest(void)
{
    atomic_store(&reader_attached, false);
    deliver_burst_by(mono_ms() + 2000, __func__, __LINE__);
    assert_ring_holds_the_start();
}

void test_reader_leaving_frees_a_delivery_waiting_on_a_full_ring(void)
{
    atomic_store(&delivered_all, false);
    pthread_t et;
    pthread_create(&et, NULL, event_loop, NULL);
    uint64_t until = mono_ms() + 5000;
    while (size_buffer(data_rx_buffer_arq) < DATA_RX_BUFFER_SIZE && mono_ms() < until)
        pause_ms(1);
    pause_ms(50);
    TEST_ASSERT_FALSE_MESSAGE(atomic_load(&delivered_all), "the delivery never had to wait");

    atomic_store(&reader_attached, false);    /* the data client goes */
    until = mono_ms() + 1000;
    while (!atomic_load(&delivered_all) && mono_ms() < until)
        pause_ms(2);
    if (!atomic_load(&delivered_all))
    {
        printf("%s:%d:%s:FAIL: the event loop kept waiting after the reader left\n",
               __FILE__, __LINE__, __func__);
        fflush(stdout);
        _exit(1);
    }
    pthread_join(et, NULL);
    assert_ring_holds_the_start();
}

/* The commands the event loop queued for the command thread: types, in order. */
static int queued_cmds(int *types, int max)
{
    int n = 0;
    while (chan_size(g_bus.tcp_cmd) > 0 && n < max)
    {
        arq_cmd_msg_t cmd;
        TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &cmd));
        types[n++] = cmd.type;
    }
    return n;
}

void test_a_drop_ends_the_session_with_one_abort(void)
{
    atomic_store(&reader_attached, false);
    deliver_burst_by(mono_ms() + 2000, __func__, __LINE__);   /* several frames dropped */
    int types[8];
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, queued_cmds(types, 8), "one ABORT per session, not one per frame dropped");
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_ABORT, types[0]);
}

void test_nothing_is_delivered_after_a_drop_even_to_a_returning_reader(void)
{
    atomic_store(&reader_attached, false);
    deliver_burst_by(mono_ms() + 2000, __func__, __LINE__);
    size_t dropped = g_rx_dropped;
    TEST_ASSERT_GREATER_THAN(0, dropped);

    clear_buffer(data_rx_buffer_arq);         /* a client reconnects and reads */
    atomic_store(&reader_attached, true);
    uint8_t frame[FRAME] = {0};
    pthread_mutex_lock(&g_sess_lock);
    cb_deliver_rx_data(frame, FRAME);
    pthread_mutex_unlock(&g_sess_lock);
    TEST_ASSERT_EQUAL_size_t_MESSAGE(0, size_buffer(data_rx_buffer_arq), "bytes after the hole were delivered");
    TEST_ASSERT_EQUAL_size_t(dropped + FRAME, g_rx_dropped);

    rx_dropped_summary("Session ended");      /* the next session delivers again */
    pthread_mutex_lock(&g_sess_lock);
    cb_deliver_rx_data(frame, FRAME);
    pthread_mutex_unlock(&g_sess_lock);
    TEST_ASSERT_EQUAL_size_t(FRAME, size_buffer(data_rx_buffer_arq));
    int types[8];
    TEST_ASSERT_EQUAL_INT(1, queued_cmds(types, 8));          /* the first session's ABORT only */
}

/* The bus full when the first drop comes (the command thread behind), and
 * the peer silent after it: no delivery retries the ABORT.  The event loop
 * itself does, on its next pass, once the bus has room. */
static void *run_event_loop(void *arg)
{
    (void)arg;
    return arq_event_loop_worker(NULL);
}

void test_an_abort_the_full_bus_refused_goes_on_the_event_loops_next_pass(void)
{
    arq_cmd_msg_t filler;
    memset(&filler, 0, sizeof(filler));
    filler.type = ARQ_CMD_CLIENT_CONNECT;
    int cap = 0;
    while (arq_channel_bus_try_send_cmd(&g_bus, &filler) == 0)
        cap++;
    TEST_ASSERT_EQUAL_INT(ARQ_CH_CAP_TCP_CMD, cap);

    atomic_store(&reader_attached, false);
    deliver_burst_by(mono_ms() + 2000, __func__, __LINE__);   /* the drop, and then silence */
    TEST_ASSERT_GREATER_THAN(0, g_rx_dropped);
    TEST_ASSERT_FALSE_MESSAGE(g_rx_abort_sent, "the full bus took the ABORT");

    g_running = true;                         /* the real event loop, idle: no events, no deliveries */
    pthread_t lt;
    pthread_create(&lt, NULL, run_event_loop, NULL);
    pause_ms(700);                            /* a pass or two with the bus still full */
    pthread_mutex_lock(&g_sess_lock);
    bool sent_while_full = g_rx_abort_sent;
    pthread_mutex_unlock(&g_sess_lock);

    arq_cmd_msg_t cmd;                        /* the command thread catches up */
    for (int i = 0; i < cap; i++)
    {
        TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &cmd));
        TEST_ASSERT_EQUAL_INT(ARQ_CMD_CLIENT_CONNECT, cmd.type);
    }
    uint64_t until = mono_ms() + 2000;        /* a pass is at most 500 ms apart */
    bool sent = false;
    while (!sent && mono_ms() < until)
    {
        pause_ms(10);
        pthread_mutex_lock(&g_sess_lock);
        sent = g_rx_abort_sent;
        pthread_mutex_unlock(&g_sess_lock);
    }
    pause_ms(600);                            /* and no second one after it */
    g_running = false;
    pthread_mutex_lock(&g_evq_lock);
    pthread_cond_broadcast(&g_evq_cond);
    pthread_mutex_unlock(&g_evq_lock);
    pthread_join(lt, NULL);

    TEST_ASSERT_FALSE(sent_while_full);
    TEST_ASSERT_TRUE_MESSAGE(sent, "no ABORT on the event loop's passes once the bus had room");
    int types[8];
    TEST_ASSERT_EQUAL_INT(1, queued_cmds(types, 8));
    TEST_ASSERT_EQUAL_INT(ARQ_CMD_ABORT, types[0]);
}

/* ---- #818: MYCALL's OK waits for the command thread ----
 * arq_wait_tcp_cmds_handled() with the real command thread: once it says yes,
 * what was queued before it is in effect. */
static int submit_call(arq_cmd_type_t type, const char *call)
{
    arq_cmd_msg_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = type;
    snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", call);
    return arq_submit_tcp_cmd(&cmd);
}

void test_wait_returns_once_the_queued_callsigns_are_set(void)
{
    pthread_t bridge;
    pthread_create(&bridge, NULL, arq_cmd_bridge_worker, NULL);

    int refused = 0, timeouts = 0, early = 0;
    for (int i = 0; i < 500; i++)
    {
        char first[CALLSIGN_MAX_SIZE], second[CALLSIGN_MAX_SIZE];
        snprintf(first, sizeof(first), "T%d", i);
        snprintf(second, sizeof(second), "T%d-1", i);
        refused += submit_call(ARQ_CMD_SET_CALLSIGN, first) != 0;
        refused += submit_call(ARQ_CMD_ADD_SECONDARY_CALLSIGN, second) != 0;
        timeouts += !arq_wait_tcp_cmds_handled(5000);
        pthread_mutex_lock(&g_conn_lock);
        early += strcmp(arq_conn.my_call_sign, first) != 0 ||
                 arq_conn.secondary_call_count != 1 ||
                 strcmp(arq_conn.secondary_calls[0], second) != 0;
        pthread_mutex_unlock(&g_conn_lock);
    }

    arq_channel_bus_close(&g_bus);            /* ends the command thread */
    pthread_join(bridge, NULL);
    TEST_ASSERT_EQUAL_INT(0, refused);
    TEST_ASSERT_EQUAL_INT(0, timeouts);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, early, "the wait ended before the callsigns were set");
}

/* A command thread that is held up: the wait ends at its limit, and says so. */
void test_wait_gives_up_at_its_limit(void)
{
    TEST_ASSERT_TRUE(arq_wait_tcp_cmds_handled(0));            /* nothing queued */
    TEST_ASSERT_EQUAL_INT(0, submit_call(ARQ_CMD_SET_CALLSIGN, "TESTA"));   /* and no thread to take it */
    TEST_ASSERT_FALSE(arq_wait_tcp_cmds_handled(50));
}

/* ---- a short frame fills its mode's frame ----
 * The CQ and the station ID are 14 bytes.  Queued as they were for an MFSK
 * mode, the modem refused them for their size and sent them on DATAC16, from
 * a station that transmits only MFSK; nothing then told the ARQ the ID was
 * out, and the CONNECT held behind it waited 90 s. */
static void take_full_frame(int mode, uint8_t frame[INT_BUFFER_SIZE])
{
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    TEST_ASSERT_NOT_NULL(tm);
    size_t len = (size_t)tm->payload_bytes;
    TEST_ASSERT_EQUAL_INT(ARQ_ACTION_TX_CONTROL, last_action.type);
    TEST_ASSERT_EQUAL_INT(mode, last_action.mode);
    TEST_ASSERT_EQUAL_INT(1, last_action.frame_count);
    TEST_ASSERT_EQUAL_size_t(len, last_action.frame_size);
    TEST_ASSERT_EQUAL_size_t(len, size_buffer(data_tx_buffer_arq_control));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(data_tx_buffer_arq_control, frame, len));
    for (size_t i = STATION_ID_LEN; i < len; i++)
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, frame[i], "the padding is not zeros");
}

void test_cq_and_station_id_fill_the_frame_of_their_mode(void)
{
    static const struct { bool mfsk_only; int bw, mode; } c[] = {
        { false, ARQ_BANDWIDTH_FULL_HZ,   FREEDV_MODE_DATAC16 },
        { true,  ARQ_BANDWIDTH_FULL_HZ,   MERCURY_MODE_MFSK },
        { true,  ARQ_BANDWIDTH_NARROW_HZ, MERCURY_MODE_MFSK_N32 },
    };
    static uint8_t storage[DATA_TX_BUFFER_SIZE];
    data_tx_buffer_arq_control = circular_buf_init(storage, sizeof(storage));
    g_sess.control_mode = ARQ_CONTROL_MODE;
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "TESTA");
    atomic_store(&g_sid_mode, STATION_ID_ALWAYS_ON);

    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++)
    {
        uint8_t frame[INT_BUFFER_SIZE];
        char call[CALLSIGN_MAX_SIZE] = "";
        int bw = 0;
        arq_set_tx_mfsk_only(c[i].mfsk_only);
        arq_conn.bw = c[i].bw;

        arq_cmd_msg_t cmd = { .type = ARQ_CMD_SEND_CQ, .value = c[i].bw };
        snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", "TESTA");
        handle_cmd(&cmd);
        take_full_frame(c[i].mode, frame);
        TEST_ASSERT_GREATER_OR_EQUAL_INT(0, arq_protocol_parse_cq(frame, last_action.frame_size, call, &bw));
        TEST_ASSERT_EQUAL_STRING("TESTA", call);
        TEST_ASSERT_EQUAL_INT(c[i].bw, bw);

        call[0] = '\0';
        sid_key(1000, STATION_ID_OWED_CALL);
        take_full_frame(c[i].mode, frame);
        TEST_ASSERT_EQUAL_INT(0, station_id_parse(frame, last_action.frame_size, call));
        TEST_ASSERT_EQUAL_STRING("TESTA", call);
    }

    arq_set_tx_mfsk_only(false);
    atomic_store(&g_sid_mode, STATION_ID_ALLOW);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    circular_buf_free(data_tx_buffer_arq_control);
    data_tx_buffer_arq_control = NULL;
}

static int pending_sent, cancel_sent;
static void count_pending(void) { pending_sent++; }
static void count_cancel(void)  { cancel_sent++; }
static const arq_tnc_callbacks_t count_tnc = {
    .send_pending = count_pending,
    .send_cancelpending = count_cancel,
};

/* The event loop checks the scanner hold after each pass. The pass that
 * queues the DISCONNECT ends before the TX worker reports TX_STARTED. */
static void queue_abort_disconnect(void)
{
    arq_set_tnc_callbacks(&count_tnc);
    pending_sent = cancel_sent = 0;
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_DISCONNECTING;
    g_sess.crc_seed = 42;
    g_host_told = true;
    abort_hold(1000);
    TEST_ASSERT_EQUAL_INT(1, pending_sent);

    arq_event_t ev = { .id = ARQ_EV_TIMER_ACK };
    arq_fsm_dispatch(&g_sess, &ev);
    TEST_ASSERT_TRUE(arq_td_sent(&g_sess));
    TEST_ASSERT_FALSE(g_sess.tx_active);
    abort_hold(1700);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, cancel_sent, "released before TX_STARTED");
}

static void clear_abort_hold(void)
{
    g_host_told = false;
    abort_hold(1000 + ARQ_ABORT_SCAN_HOLD_MS + 20);
    arq_fsm_release(&g_sess);
    arq_set_tnc_callbacks(NULL);
}

void test_abort_hold_is_bounded_even_if_the_tx_worker_stalls(void)
{
    queue_abort_disconnect();
    abort_hold(1000 + ARQ_ABORT_SCAN_HOLD_MS - 1);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    abort_hold(1000 + ARQ_ABORT_SCAN_HOLD_MS);
    abort_hold(1000 + ARQ_ABORT_SCAN_HOLD_MS + 10);
    TEST_ASSERT_EQUAL_INT(1, cancel_sent);
    TEST_ASSERT_EQUAL_INT(2, pending_sent);
    clear_abort_hold();
}

void test_abort_holds_a_scanner_until_the_disconnect_finishes(void)
{
    queue_abort_disconnect();
    arq_event_t ev = { .id = ARQ_EV_TX_STARTED };
    arq_fsm_dispatch(&g_sess, &ev);
    abort_hold(1750);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    abort_hold(1000 + ARQ_PENDING_HOLD_MS);
    TEST_ASSERT_EQUAL_INT(2, pending_sent);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    ev.id = ARQ_EV_TX_COMPLETE;
    arq_fsm_dispatch(&g_sess, &ev);
    abort_hold(28500);
    abort_hold(28510);
    TEST_ASSERT_EQUAL_INT(1, cancel_sent);
    clear_abort_hold();
}

/* ---- an answer keyed while LISTENING ends the arrival hold too (#931) ----
 * The host is on PENDING from the frame's lock.  No session begins, so the
 * hold is what sends the CANCELPENDING, once the answer is out. */
static void no_frame(int ptype, int mode, size_t size, const uint8_t *frame, int burst)
{
    (void)ptype; (void)mode; (void)size; (void)frame; (void)burst;
}
static void no_pattern(int kind) { (void)kind; }

static void dispatch(arq_event_id_t id)
{
    arq_event_t ev = { .id = id, .session_id = 5 };
    arq_fsm_dispatch(&g_sess, &ev);
}

/* A 3.7 s frame has just been heard to its end, at 4700. */
static void lock_on_a_frame(void)
{
    static const arq_fsm_callbacks_t cbs = { .send_tx_frame = no_frame, .send_pattern = no_pattern };
    arq_fsm_set_callbacks(&cbs);
    arq_set_tnc_callbacks(&count_tnc);
    pending_sent = cancel_sent = 0;
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_LISTENING;
    g_sess.session_id = 5;
    atomic_store(&g_call_seen_ms, 1000);
    arrival_hold(1000);
    TEST_ASSERT_EQUAL_INT(1, pending_sent);
    atomic_store(&g_call_seen_ms, 4700);
    arrival_hold(4700);
}

static void end_arrival(void)
{
    static const arq_fsm_callbacks_t none = { 0 };
    atomic_store(&g_call_seen_ms, 0);
    g_arrival_ms = g_arrival_gone_ms = 0;
    arq_fsm_release(&g_sess);
    arq_fsm_init(&g_sess);
    arq_fsm_set_callbacks(&none);
    arq_set_tnc_callbacks(NULL);
}

void test_a_repeated_disconnect_answered_releases_the_scanner(void)
{
    lock_on_a_frame();
    g_sess.deadline_ms    = ARQ_LINGER_MS;      /* waiting for a repeat */
    g_sess.deadline_event = ARQ_EV_TIMER_RETRY;
    dispatch(ARQ_EV_RX_DISCONNECT);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_EV_TIMER_ACK, g_sess.deadline_event, "no answer due");
    arrival_hold(4800);
    dispatch(ARQ_EV_TIMER_ACK);
    dispatch(ARQ_EV_TX_STARTED);
    for (uint64_t t = 5500; t < 7400; t += 100)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, cancel_sent, "released under our answer");
    dispatch(ARQ_EV_TX_COMPLETE);
    arrival_hold(7400);
    arrival_hold(7400 + ARQ_ARRIVAL_GRACE_MS - 1);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    for (uint64_t t = 7400 + ARQ_ARRIVAL_GRACE_MS; t < 70000; t += 500)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT(1, cancel_sent);
    TEST_ASSERT_EQUAL_INT(1, pending_sent);
    end_arrival();
}

/* The DISCONNECT that answers a stale ACCEPT, 27 s long on the 500 Hz floor:
 * PENDING again every 20 s. */
void test_a_long_answer_keeps_the_scanner_held(void)
{
    lock_on_a_frame();
    dispatch(ARQ_EV_TIMER_ACK);
    dispatch(ARQ_EV_TX_STARTED);
    for (uint64_t t = 5500; t < 32500; t += 500)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT(2, pending_sent);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    dispatch(ARQ_EV_TX_COMPLETE);
    for (uint64_t t = 32500; t < 70000; t += 500)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT(1, cancel_sent);
    TEST_ASSERT_EQUAL_INT(2, pending_sent);
    end_arrival();
}

void test_an_answer_that_never_ends_releases_the_scanner(void)
{
    lock_on_a_frame();
    dispatch(ARQ_EV_TIMER_ACK);
    dispatch(ARQ_EV_TX_STARTED);
    for (uint64_t t = 5500; t < 1000 + 2 * ARQ_ARRIVAL_MAX_MS; t += 500)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT(0, cancel_sent);
    int pendings = pending_sent;
    for (uint64_t t = 1000 + 2 * ARQ_ARRIVAL_MAX_MS; t < 300000; t += 500)
        arrival_hold(t);
    TEST_ASSERT_EQUAL_INT(1, cancel_sent);
    TEST_ASSERT_EQUAL_INT(pendings, pending_sent);
    end_arrival();
}

/* ---- #410 review: a late connect's handshake holds the scanning host ----
 * The ACCEPT fallback's hold ended (CANCELPENDING, g_pending_ms 0), and the
 * caller connected later, inside the fallback: as the responder, the
 * encryption handshake runs before CONNECTED, up to ~50 s on the floor.
 * PENDING goes out again as it starts, so the host does not hop meanwhile. */
#if defined(ARQ_HAVE_CRYPTO)
#include <sodium.h>
#include <sys/stat.h>

static void write_key(const char *path, const uint8_t *k)
{
    FILE *f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(32, fwrite(k, 1, 32, f));
    fclose(f);
    chmod(path, 0600);
}
#endif

void test_late_connect_handshake_sends_pending_again(void)
{
#if !defined(ARQ_HAVE_CRYPTO)
    TEST_IGNORE_MESSAGE("built without libsodium");
#else
    char dir[] = "crypto_late_XXXXXX", key[64], peers[64], pub[96];
    uint8_t mine[32], peer_priv[32], peer_pub[32];

    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    TEST_ASSERT_TRUE(sodium_init() >= 0);
    randombytes_buf(mine, sizeof(mine));
    randombytes_buf(peer_priv, sizeof(peer_priv));
    TEST_ASSERT_EQUAL_INT(0, crypto_scalarmult_base(peer_pub, peer_priv));
    snprintf(key, sizeof(key), "%s/station.key", dir);
    snprintf(peers, sizeof(peers), "%s/peers", dir);
    snprintf(pub, sizeof(pub), "%s/PEERA.pub", peers);
    write_key(key, mine);
    TEST_ASSERT_EQUAL_INT(0, mkdir(peers, 0700));
    write_key(pub, peer_pub);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OPTIONAL, key, peers));

    arq_set_tnc_callbacks(&count_tnc);
    pending_sent = 0;
    g_sess.session_id = 0x2B;
    g_neg.session_id = 0x2B;
    g_neg.valid = true;
    g_neg.caller = false;
    g_neg.offer = true;
    g_neg.accept = true;

    /* The hold had ended: nothing outstanding. */
    g_pending_ms = 0;
    crypto_session_start("PEERA", "MYSTA");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, pending_sent, "no PENDING as the handshake started");

    /* A PENDING still outstanding (the usual connect): none more here.  (Set
     * by hand: this test's clock stands at 0, the "none" value.) */
    arq_xs_end(&g_xs);
    g_pending_ms = 12345;
    pending_sent = 0;
    crypto_session_start("PEERA", "MYSTA");
    TEST_ASSERT_EQUAL_INT(0, pending_sent);

    arq_xs_end(&g_xs);
    g_neg.valid = false;
    g_pending_ms = 0;
    arq_set_tnc_callbacks(NULL);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF, NULL, NULL));
    remove(pub); rmdir(peers); remove(key); rmdir(dir);
#endif
}

void test_decoded_zero_db_is_a_sample_for_the_next_average(void)
{
    g_sess.local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
    arq_update_link_metrics(0, 5.0f, 0, false);
    arq_update_link_metrics(0, NAN, 0, true);
    TEST_ASSERT_EQUAL_INT(ARQ_SNR_X10_UNKNOWN, g_sess.local_snr_x10);
    arq_update_link_metrics(0, 0.0f, 0, true);
    arq_update_link_metrics(0, -8.0f, 0, true);
    TEST_ASSERT_EQUAL_INT(-20, g_sess.local_snr_x10);
    arq_update_link_metrics(0, 6.0f, 0, true);
    TEST_ASSERT_EQUAL_INT(0, g_sess.local_snr_x10);
    arq_update_link_metrics(0, 4.0f, 0, true);
    TEST_ASSERT_EQUAL_INT(10, g_sess.local_snr_x10);
}

void test_idle_decoder_does_not_seed_the_next_session(void)
{
    g_sess.local_snr_x10 = ARQ_SNR_X10_UNKNOWN;
    g_sess.conn_state = ARQ_CONN_LISTENING;
    arq_update_link_metrics(0, -8.0f, 0, true);
    g_sess.conn_state = ARQ_CONN_DISCONNECTED;
    arq_update_link_metrics(0, 5.0f, 0, true);
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    arq_update_link_metrics(0, 6.0f, 0, true);
    TEST_ASSERT_EQUAL_INT(60, g_sess.local_snr_x10);
}

/* A late first CALL can run out of retries without an ACCEPT. After
 * the callee releases the negotiated width it must negotiate it again,
 * even for the same caller and session ID. Use arq.c's real bandwidth. */
void test_unanswered_call_does_not_inherit_a_released_bandwidth(void)
{
    static const arq_fsm_callbacks_t none = { 0 };
    arq_fsm_set_callbacks(&none);
    arq_fsm_init(&g_sess);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    dispatch(ARQ_EV_APP_LISTEN);
    arq_event_t call = { .id = ARQ_EV_RX_CALL, .session_id = 5,
        .local_call = "LOCAL1", .remote_call = "REMOTE1",
        .mode = FREEDV_MODE_DATAC16, .bw_hz = ARQ_BANDWIDTH_NARROW_HZ,
        .rx_age_ms = UINT32_MAX };
    arq_fsm_dispatch(&g_sess, &call);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, g_sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_BANDWIDTH_NARROW_HZ, arq_reported_bandwidth_hz());
    for (int i = 0; i <= ARQ_ACCEPT_RETRY_SLOTS; i++)
        dispatch(ARQ_EV_TIMER_RETRY);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, g_sess.conn_state);
    TEST_ASSERT_EQUAL_UINT16(0, g_sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(ARQ_BANDWIDTH_FULL_HZ, arq_reported_bandwidth_hz());

    call.rx_age_ms = 0;
    arq_fsm_dispatch(&g_sess, &call);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, g_sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_BANDWIDTH_NARROW_HZ, arq_reported_bandwidth_hz());
    arq_clear_session_bw();
    arq_fsm_release(&g_sess);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_queue_keeps_the_session_of_the_decoded_round);
    RUN_TEST(test_decoded_zero_db_is_a_sample_for_the_next_average);
    RUN_TEST(test_idle_decoder_does_not_seed_the_next_session);
    RUN_TEST(test_reactor_drains_while_a_delivery_waits_under_the_session_lock);
    RUN_TEST(test_no_reader_keeps_what_fits_and_drops_the_rest);
    RUN_TEST(test_reader_leaving_frees_a_delivery_waiting_on_a_full_ring);
    RUN_TEST(test_a_drop_ends_the_session_with_one_abort);
    RUN_TEST(test_nothing_is_delivered_after_a_drop_even_to_a_returning_reader);
    RUN_TEST(test_an_abort_the_full_bus_refused_goes_on_the_event_loops_next_pass);
    RUN_TEST(test_wait_returns_once_the_queued_callsigns_are_set);
    RUN_TEST(test_wait_gives_up_at_its_limit);
    RUN_TEST(test_payload_burst_leaves_room_for_disconnect);
    RUN_TEST(test_ready_notifications_do_not_cross_other_events_or_a_drain);
    RUN_TEST(test_late_connect_handshake_sends_pending_again);
    RUN_TEST(test_abort_holds_a_scanner_until_the_disconnect_finishes);
    RUN_TEST(test_abort_hold_is_bounded_even_if_the_tx_worker_stalls);
    RUN_TEST(test_a_repeated_disconnect_answered_releases_the_scanner);
    RUN_TEST(test_a_long_answer_keeps_the_scanner_held);
    RUN_TEST(test_an_answer_that_never_ends_releases_the_scanner);
    RUN_TEST(test_cq_and_station_id_fill_the_frame_of_their_mode);
    RUN_TEST(test_unanswered_call_does_not_inherit_a_released_bandwidth);
    return UNITY_END();
}
