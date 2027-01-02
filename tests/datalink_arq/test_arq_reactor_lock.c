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

    g_connect_sent = g_connect_floor = g_connect_handled = 0;
    g_dial_count = 0;
    g_dial_refused = false;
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

void test_disconnect_ignores_reserved_bytes(void)
{
    uint8_t frame[ARQ_CONTROL_FRAME_SIZE];
    TEST_ASSERT_EQUAL_INT(8, arq_protocol_build_disconnect(frame, sizeof(frame), 0x42, 128));
    for (size_t i = 8; i < sizeof(frame); i++)
        frame[i] = (uint8_t)(0xa0 + i);

    arq_handle_incoming_frame(frame, sizeof(frame), 0.0f);
    arq_event_t ev;
    pthread_mutex_lock(&g_evq_lock);
    bool got = evq_pop_locked(&ev);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_RX_DISCONNECT, ev.id);
    TEST_ASSERT_EQUAL_UINT8(0x42, ev.session_id);
    TEST_ASSERT_EQUAL_size_t(sizeof(frame), ev.disconnect_bytes);
    TEST_ASSERT_FALSE(ev.disconnect_more);
    TEST_ASSERT_EQUAL_UINT(0, ev.payload_len);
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

/* The peer ended the session. DISCONNECTED is already visible to the
 * command bridge, but the reply, then the host's notice, are still owed. */
static void peer_ended(void)
{
    static const arq_fsm_callbacks_t cbs = { .send_tx_frame = no_frame, .send_pattern = no_pattern };
    arq_fsm_set_callbacks(&cbs);
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    g_sess.session_id = 5;
    dispatch(ARQ_EV_RX_DISCONNECT);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, g_sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, g_sess.teardown);
}

static void take_connect(void)
{
    arq_event_t ev;
    pthread_mutex_lock(&g_evq_lock);
    while (g_evq_count && g_evq[g_evq_head].id == ARQ_EV_APP_DATA_READY)
        evq_pop_locked(&ev);
    bool got = evq_pop_locked(&ev);
    pthread_cond_signal(&g_evq_room);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_APP_CONNECT, ev.id);
    pthread_mutex_lock(&g_sess_lock);
    dispatch_connect(&ev);
    pthread_mutex_unlock(&g_sess_lock);
}

static void redial_during_reply(bool keyed)
{
    peer_ended();
    if (keyed)
    {
        dispatch(ARQ_EV_TIMER_ACK);
        dispatch(ARQ_EV_TX_STARTED);
        TEST_ASSERT_EQUAL_INT(ARQ_TD_NOTIFYING, g_sess.teardown);
    }
    uint8_t old[200] = { 1 };
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, old, sizeof(old)));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    handle_cmd(&cmd);
    take_connect();
    size_t left = size_buffer(g_app_tx_buf);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t_MESSAGE(0, left, "old bytes would go to the new station");
}

void test_redial_drops_old_bytes_before_the_peer_reply(void)
{
    redial_during_reply(false);
}

void test_redial_drops_old_bytes_during_the_peer_reply(void)
{
    redial_during_reply(true);
}

/* A host redial can arrive well before the second copy. Exercise the
 * real command and data paths while the FSM is still DISCONNECTED. */
void test_marked_disconnect_reserves_only_the_redials_bytes(void)
{
    static const arq_fsm_callbacks_t cbs = { .send_tx_frame = no_frame, .send_pattern = no_pattern };
    arq_fsm_set_callbacks(&cbs);
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    g_sess.session_id = 5;
    g_sess.control_mode = ARQ_CONTROL_MODE;
    uint8_t frame[ARQ_CONTROL_FRAME_SIZE] = {0};
    TEST_ASSERT_EQUAL_INT(ARQ_FRAME_HDR_SIZE,
                          arq_protocol_build_disconnect(frame, sizeof(frame), 5, 0));
    frame[ARQ_HDR_FLAGS_IDX] = ARQ_DISCONNECT_MORE;
    arq_handle_incoming_frame(frame, sizeof(frame), 0.0f);
    arq_event_t first;
    pthread_mutex_lock(&g_evq_lock);
    bool got = evq_pop_locked(&first);
    pthread_mutex_unlock(&g_evq_lock);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_TRUE(first.disconnect_more);
    TEST_ASSERT_EQUAL_UINT(0, first.payload_len);
    arq_fsm_dispatch(&g_sess, &first);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, g_sess.teardown);
    uint64_t due = g_sess.deadline_ms;
    TEST_ASSERT_TRUE(due > g_sess.state_enter_ms + ARQ_CHANNEL_GUARD_MS);

    uint8_t old[200] = { 1 }, next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, old, sizeof(old)));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    handle_cmd(&cmd);
    take_connect();
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, g_sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("BBB", g_sess.pending_connect_call);
    TEST_ASSERT_EQUAL_UINT64(due, g_sess.deadline_ms);
    TEST_ASSERT_EQUAL_size_t(0, size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, next, sizeof(next)));
    TEST_ASSERT_EQUAL_size_t(0, arq_discard_stale_tx());
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
    end_arrival();
}

/* The reactor holds a piece when the payload bus is full and retries
 * it after the control port has already crossed the redial. */
void test_data_held_by_the_reactor_does_not_follow_a_redial(void)
{
    peer_ended();
    uint8_t old = 1;
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&old, 1));
    uint64_t ticket = UINT64_MAX;
    TEST_ASSERT_NOT_EQUAL(0, arq_submit_tcp_piece(&old, 1, &ticket));
    TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    take_connect();

    arq_bytes_msg_t first;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_payload(&g_bus, &first));
    atomic_fetch_add(&g_payload_written, 1);
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_piece(&old, 1, &ticket));
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(0, size_buffer(g_app_tx_buf));
}

/* On an ordinary disconnect the callback empties the ring. It must
 * invalidate writes already on their way to the ring as well. */
void test_disconnected_callback_drops_old_payload_still_on_the_bus(void)
{
    peer_ended();
    uint8_t old = 1;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&old, 1));
    cb_notify_disconnected(false);
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(0, size_buffer(g_app_tx_buf));
}

/* The old reply's TX_COMPLETE may be ahead of the CONNECT in the
 * event queue. Ending the old session must not drop the new bytes. */
void test_completion_ahead_of_queued_connect_keeps_the_new_bytes(void)
{
    peer_ended();
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    uint8_t next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    chan_close(g_bus.tcp_payload);
    cb_notify_disconnected(false);
    g_sess.teardown = ARQ_TD_NONE;
    take_connect();
    arq_payload_bridge_worker(NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
}

/* A second dial can already be in the command channel when the old
 * session ends. Its generation is pending, not the idle generation. */
void test_disconnect_keeps_a_submitted_but_not_handled_connect(void)
{
    peer_ended();
    uint8_t old = 1, next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&old, 1));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    cb_notify_disconnected(false);
    g_sess.teardown = ARQ_TD_NONE;
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    take_connect();
    chan_close(g_bus.tcp_payload);
    arq_payload_bridge_worker(NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
}

/* RX_DISCONNECT can be detached by the loop but not yet dispatched
 * while the command worker observes CONNECTED and posts a new dial. */
void test_redial_behind_a_peer_end_not_yet_dispatched(void)
{
    static const arq_fsm_callbacks_t cbs = { .send_tx_frame = no_frame, .send_pattern = no_pattern };
    arq_fsm_set_callbacks(&cbs);
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    g_sess.session_id = 5;
    uint8_t prior[200] = { 1 }, next[50] = { 2 }, got[sizeof(next)];
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, prior, sizeof(prior)));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" }, sent;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    chan_close(g_bus.tcp_payload);
    pthread_t writer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));

    dispatch(ARQ_EV_RX_DISCONNECT);  /* already taken ahead of the CONNECT */
    take_connect();
    pthread_join(writer, NULL);
    TEST_ASSERT_EQUAL_STRING("BBB", g_sess.pending_connect_call[0] ?
                             g_sess.pending_connect_call : g_sess.remote_call);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, sizeof(got)));
    TEST_ASSERT_EQUAL_MEMORY(next, got, sizeof(next));
}

/* Below the TCP check: these dials already got OK before the host
 * saw CONNECTED. OLD won the race before dispatch. The writes for
 * BBB must not reach OLD, even if they arrive after dispatch. */
void test_rejected_dial_does_not_send_late_bytes_to_the_live_peer(void)
{
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    snprintf(arq_conn.dst_addr, CALLSIGN_MAX_SIZE, "OLD");
    uint8_t prior = 9, got;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&prior, 1));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" }, sent;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    uint8_t other = 1;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&other, 1));
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    take_connect();
    TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_payload(&other, 1));
    TEST_ASSERT_EQUAL_INT(ECANCELED, errno);
    chan_close(g_bus.tcp_payload);
    arq_payload_bridge_worker(NULL);
    TEST_ASSERT_EQUAL_STRING("OLD", arq_conn.dst_addr);
    TEST_ASSERT_EQUAL_size_t(1, size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, &got, 1));
    TEST_ASSERT_EQUAL_UINT8(prior, got);
    TEST_ASSERT_EQUAL_UINT(2, atomic_load(&g_payload_sent));
    g_sess.remote_call[0] = arq_conn.dst_addr[0] = '\0';
}

/* Dispatching the queued dial for BBB refuses it. A queued dial for
 * OLD is not a new session and must not retire OLD's earlier bytes. */
static void dispatch_submitted_call(void)
{
    arq_cmd_msg_t cmd;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &cmd));
    handle_cmd(&cmd);
    take_connect();
}

static void live_call_again(bool data_first)
{
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    snprintf(arq_conn.dst_addr, CALLSIGN_MAX_SIZE, "OLD");
    const arq_cmd_msg_t live = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "OLD" };
    const arq_cmd_msg_t other = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    const uint8_t prior = 1, refused = 99;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&prior, 1));
    for (uint8_t i = 2; i <= 4; i++) {
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&other));
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&refused, 1));
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&live));
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&i, 1));
    }

    pthread_t writer;
    size_t pending = 0;
    if (data_first) {
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
        uint64_t until = mono_ms() + 5000;
        while (chan_size(g_bus.tcp_payload) > 5 && mono_ms() < until)
            pause_ms(1);
        pending = chan_size(g_bus.tcp_payload);
    }
    for (int i = 0; i < 6; i++)
        dispatch_submitted_call();
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    if (data_first)
        pthread_join(writer, NULL);
    else
        arq_payload_bridge_worker(NULL);

    bool kept = strcmp(arq_conn.dst_addr, "OLD") == 0;
    g_sess.remote_call[0] = arq_conn.dst_addr[0] = '\0';
    TEST_ASSERT_TRUE(kept);
    if (data_first) TEST_ASSERT_EQUAL_size_t(5, pending);
    TEST_ASSERT_EQUAL_UINT(7, atomic_load(&g_payload_written));
    const uint8_t expected[] = { 1, 2, 3, 4 };
    uint8_t got[sizeof(expected)];
    TEST_ASSERT_EQUAL_size_t(sizeof(expected), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, sizeof(got)));
    TEST_ASSERT_EQUAL_MEMORY(expected, got, sizeof(got));
}

void test_return_to_live_call_preserves_writes_on_the_bus(void)
{
    live_call_again(false);
}

void test_return_to_live_call_with_data_worker_waiting(void)
{
    live_call_again(true);
}

/* The one piece held by the reactor can predate the refusal, or
 * belong to the refused dial itself. Resuming OLD cannot retag it. */
static void held_across_refusal(bool for_live)
{
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    snprintf(arq_conn.dst_addr, CALLSIGN_MAX_SIZE, "OLD");
    const arq_cmd_msg_t live = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "OLD" };
    const arq_cmd_msg_t other = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    uint8_t expected[ARQ_CH_CAP_TCP_PAYLOAD + 1], got[sizeof(expected)];
    memset(expected, 1, sizeof(expected));
    expected[ARQ_CH_CAP_TCP_PAYLOAD] = 2;
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(expected, 1));
    if (!for_live)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&other));
    uint8_t last = for_live ? 2 : 99;
    uint64_t ticket = UINT64_MAX;
    TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_piece(&last, 1, &ticket));
    TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
    if (for_live)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&other));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&live));
    dispatch_submitted_call();
    dispatch_submitted_call();

    pthread_t writer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
    uint64_t until = mono_ms() + 5000;
    while (atomic_load(&g_payload_written) < ARQ_CH_CAP_TCP_PAYLOAD && mono_ms() < until)
        pause_ms(1);
    int rc = arq_submit_tcp_piece(&last, 1, &ticket);
    chan_close(g_bus.tcp_payload);
    pthread_join(writer, NULL);
    g_sess.remote_call[0] = arq_conn.dst_addr[0] = '\0';
    TEST_ASSERT_EQUAL_INT(0, rc);
    size_t n = ARQ_CH_CAP_TCP_PAYLOAD + for_live;
    TEST_ASSERT_EQUAL_size_t(n, size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, n));
    TEST_ASSERT_EQUAL_MEMORY(expected, got, n);
}

void test_live_retry_survives_a_refusal_and_reselection(void)
{
    held_across_refusal(true);
}

void test_refused_retry_is_not_restored_on_reselection(void)
{
    held_across_refusal(false);
}

/* Fill the bus with one unresolved dial. Retrying a held piece or
 * abandoning a failed send must not use a slot per attempt. Reject
 * that whole dial, reselect OLD, then drain the bus. */
void test_refusal_with_a_full_bus_and_abandoned_retries(void)
{
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    const arq_cmd_msg_t live = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "OLD" };
    const arq_cmd_msg_t other = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    const uint8_t stale = 99, fresh = 17;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&other));
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&stale, 1));
    uint64_t ticket = UINT64_MAX;
    for (int i = 0; i < 2 * ARQ_CH_CAP_TCP_PAYLOAD; i++)
    {
        TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_piece(&stale, 1, &ticket));
        TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
        TEST_ASSERT_EQUAL_UINT64(1, ticket);
        TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_payload(&stale, 1));
        TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
        if (i % 3 == 0)
        {
            arq_abandon_tcp_piece(&ticket);
            arq_abandon_tcp_piece(&ticket);
            TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, ticket);
        }
    }
    TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_piece(&stale, 1, &ticket));
    TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
    dispatch_submitted_call();
    TEST_ASSERT_EQUAL_INT(-1, arq_queue_data(&stale, 1));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&live));
    dispatch_submitted_call();
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_piece(&stale, 1, &ticket));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, ticket);
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    TEST_ASSERT_EQUAL_INT(0, arq_queue_data(&fresh, 1));
    g_sess.remote_call[0] = '\0';
    TEST_ASSERT_EQUAL_size_t(0, g_dial_count);
    TEST_ASSERT_EQUAL_UINT(ARQ_CH_CAP_TCP_PAYLOAD, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(1, size_buffer(g_app_tx_buf));
    uint8_t got;
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, &got, 1));
    TEST_ASSERT_EQUAL_UINT8(fresh, got);
}

/* Release every write on approval, not just the first one; a stuck
 * entry would be mistaken for a rejection after the next CONNECT. */
void test_approval_preserves_multiple_backlogged_writes_per_dial(void)
{
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    const arq_cmd_msg_t live = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "OLD" };
    const arq_cmd_msg_t other = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    const arq_cmd_msg_t *calls[] = { &live, &other, &other, &live };
    const uint8_t want[] = { 1, 1, 1, 4, 4, 4 };
    uint8_t got[sizeof(want)];
    for (uint8_t i = 0; i < 4; i++)
    {
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(calls[i]));
        uint8_t mark = i + 1;
        for (int j = 0; j < 3; j++)
            TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&mark, 1));
    }
    for (int i = 0; i < 4; i++)
        dispatch_submitted_call();
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    g_sess.remote_call[0] = '\0';
    TEST_ASSERT_EQUAL_size_t(0, g_dial_count);
    TEST_ASSERT_EQUAL_size_t(sizeof(want), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, sizeof(got)));
    TEST_ASSERT_EQUAL_MEMORY(want, got, sizeof(got));
}

/* Fill all the slots with uncoalescible events, as if the loop were
 * busy with a long dispatch. A CONNECT is a fence, not a hint. */
static void fill_events_and_dial(bool shutdown)
{
    peer_ended();
    arq_event_t tick = { .id = ARQ_EV_TIMER_RETRY };
    for (int i = 0; i < ARQ_EV_QUEUE_CAP; i++)
        TEST_ASSERT_TRUE(evq_push(&tick));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    uint8_t next = 1;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&next, 1));
    pthread_t writer, commands;
    g_running = true;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&commands, NULL, arq_cmd_bridge_worker, NULL));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
    uint64_t until = mono_ms() + 5000;
    while ((chan_size(g_bus.tcp_payload) || chan_size(g_bus.tcp_cmd)) && mono_ms() < until)
        pause_ms(1);
    chan_close(g_bus.tcp_cmd);
    chan_close(g_bus.tcp_payload);
    if (shutdown)
    {
        g_initialized = false;
        g_running = false;
        pthread_mutex_lock(&g_app_tx_mtx);
        pthread_cond_broadcast(&g_tx_changed);
        pthread_mutex_unlock(&g_app_tx_mtx);
        pthread_mutex_lock(&g_evq_lock);
        pthread_cond_broadcast(&g_evq_room);
        pthread_mutex_unlock(&g_evq_lock);
    }
    else
    {
        pthread_mutex_lock(&g_evq_lock);
        while (evq_pop_locked(&tick))
            ;
        pthread_cond_signal(&g_evq_room);
        while (!g_evq_count)
            pthread_cond_wait(&g_evq_cond, &g_evq_lock);
        pthread_mutex_unlock(&g_evq_lock);
        take_connect();
    }
    pthread_join(commands, NULL);
    pthread_join(writer, NULL);
    g_running = false;
    TEST_ASSERT_EQUAL_UINT(1, atomic_load(&g_cmd_handled));
    TEST_ASSERT_EQUAL_UINT(1, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(shutdown ? 0 : 1, size_buffer(g_app_tx_buf));
    if (!shutdown)
        TEST_ASSERT_EQUAL_STRING("BBB", g_sess.pending_connect_call[0] ?
                                 g_sess.pending_connect_call : g_sess.remote_call);
    end_arrival();
}

/* A peer's end is pending when the host releases the radio. Keep
 * the command worker behind the full event queue, not the TCP reader. */
static void release_behind_full_queue(bool aborting)
{
    peer_ended();
    uint8_t tx[256], control[256];
    data_tx_buffer_arq = circular_buf_init(tx, sizeof(tx));
    data_tx_buffer_arq_control = circular_buf_init(control, sizeof(control));
    arq_event_t tick = { .id = ARQ_EV_TIMER_RETRY };
    for (int i = 0; i < ARQ_EV_QUEUE_CAP; i++)
        TEST_ASSERT_TRUE(evq_push(&tick));
    const arq_cmd_msg_t release = { .type = aborting ? ARQ_CMD_ABORT : ARQ_CMD_LISTEN_OFF };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&release));
    chan_close(g_bus.tcp_cmd);
    pthread_t commands;
    g_running = true;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&commands, NULL, arq_cmd_bridge_worker, NULL));

    uint64_t until = mono_ms() + 5000;
    while (chan_size(g_bus.tcp_cmd) && mono_ms() < until)
        pause_ms(1);
    /* A nonblocking enqueue would already count this command as handled. */
    until = mono_ms() + 50;
    while (!atomic_load(&g_cmd_handled) && mono_ms() < until)
        pause_ms(1);
    pthread_mutex_lock(&g_evq_lock);
    while (evq_pop_locked(&tick))
        ;
    pthread_cond_signal(&g_evq_room);
    pthread_mutex_unlock(&g_evq_lock);
    pthread_join(commands, NULL);
    g_running = false;
    bool got = evq_pop_locked(&tick);  /* worker joined, no other users */
    g_host_told = false;
    circular_buf_free(data_tx_buffer_arq);
    circular_buf_free(data_tx_buffer_arq_control);
    data_tx_buffer_arq = data_tx_buffer_arq_control = NULL;
    end_arrival();

    TEST_ASSERT_EQUAL_UINT(1, atomic_load(&g_cmd_handled));
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_INT(aborting ? ARQ_EV_APP_DISCONNECT : ARQ_EV_APP_STOP_LISTEN, tick.id);
    TEST_ASSERT_EQUAL_INT(aborting, tick.abort);
}

void test_listen_off_is_not_dropped_behind_a_full_queue(void)
{
    release_behind_full_queue(false);
}

void test_abort_is_not_dropped_behind_a_full_queue(void)
{
    release_behind_full_queue(true);
}

void test_redial_waits_for_a_full_event_queue(void)
{
    fill_events_and_dial(false);
}

void test_shutdown_with_an_outstanding_dial_and_a_full_event_queue(void)
{
    fill_events_and_dial(true);
}

/* A message sent immediately after CONNECT belongs to the new peer,
 * even when the command bridge hasn't read the dial yet. */
void test_redial_records_only_new_lines_against_the_new_peer(void)
{
    char path[] = "/tmp/mercury-redial-XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    TEST_ASSERT_EQUAL_INT(0, msg_store_init(path, 8));
    peer_ended();
    snprintf(arq_conn.dst_addr, CALLSIGN_MAX_SIZE, "OLD");
    const uint8_t prior[] = "old line\n", next[] = "new line\n";
    msg_store_feed(MSG_PLANE_ARQ, MSG_DIR_TX, "OLD", (const uint8_t *)"tail ", 5);
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(prior, sizeof(prior) - 1));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" }, sent;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next) - 1));
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    take_connect();
    chan_close(g_bus.tcp_payload);
    arq_payload_bridge_worker(NULL);
    char line[512] = {0};
    size_t count = msg_store_count();
    msg_store_get(0, line, sizeof(line));
    msg_store_shutdown();
    remove(path);
    end_arrival();

    TEST_ASSERT_EQUAL_size_t(1, count);
    TEST_ASSERT_NOT_NULL(strstr(line, "\"peer\":\"BBB\""));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"text\":\"new line\""));
}

/* The payload bridge has not yet run. A CONNECT to another station
 * crosses the old payload in the other channel. */
void test_redial_drops_only_pre_connect_bytes_still_on_the_payload_bus(void)
{
    peer_ended();
    uint8_t old[200] = { 1 }, next[50] = { 2 }, got[sizeof(next)];
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(old, sizeof(old)));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    take_connect();
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);

    size_t left = size_buffer(g_app_tx_buf);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(sizeof(next), left);
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, sizeof(got)));
    TEST_ASSERT_EQUAL_MEMORY(next, got, sizeof(next));
}

/* Let the data worker reach the new write before CONNECT is handled,
 * or stall it with an old write on a full ring. Both are legal orders. */
static void crossing_writes(bool full)
{
    peer_ended();
    static uint8_t prior[APP_TX_BUF_SIZE];
    uint8_t old[200] = { 1 }, next[50] = { 2 }, got[sizeof(next)];
    if (full)
        TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, prior, sizeof(prior)));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(old, sizeof(old)));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));

    pthread_t writer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
    uint64_t until = mono_ms() + 5000;
    while (chan_size(g_bus.tcp_payload) > (full ? 1 : 0) && mono_ms() < until)
        pause_ms(1);
    size_t pending = chan_size(g_bus.tcp_payload);
    size_t before = size_buffer(g_app_tx_buf);
    handle_cmd(&sent);
    take_connect();
    chan_close(g_bus.tcp_payload);
    pthread_join(writer, NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(full ? 1 : 0, pending);
    TEST_ASSERT_EQUAL_size_t(full ? sizeof(prior) : sizeof(old), before);
    TEST_ASSERT_EQUAL_UINT(2, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, sizeof(got)));
    TEST_ASSERT_EQUAL_MEMORY(next, got, sizeof(next));
}

void test_redial_keeps_new_bytes_when_payload_bridge_runs_first(void)
{
    crossing_writes(false);
}

void test_redial_discards_a_blocked_write_when_the_ring_was_full(void)
{
    crossing_writes(true);
}

void test_a_refused_connect_on_a_full_command_bus_does_not_hold_writes(void)
{
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CLIENT_CONNECT };
    for (int i = 0; i < ARQ_CH_CAP_TCP_CMD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    cmd.type = ARQ_CMD_CONNECT;
    TEST_ASSERT_NOT_EQUAL(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_EQUAL_UINT64(0, g_connect_sent);
    uint8_t next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
}

/* A peer reply is still not idle in the short window in which the
 * command bridge accepted CONNECT but the FSM has not yet seen it. */
void test_socket_closed_before_the_fsm_takes_the_redial(void)
{
    peer_ended();
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    arq_cmd_msg_t sent;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    uint8_t next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(next, sizeof(next)));
    chan_close(g_bus.tcp_payload);
    size_t lost = arq_discard_stale_tx();
    take_connect();
    arq_payload_bridge_worker(NULL);
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(0, lost);
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
}

void test_shutdown_releases_a_payload_waiting_for_space(void)
{
    static uint8_t prior[APP_TX_BUF_SIZE];
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, prior, sizeof(prior)));
    uint8_t tail[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(tail, sizeof(tail)));
    pthread_t writer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
    uint64_t until = mono_ms() + 5000;
    while (chan_size(g_bus.tcp_payload) && mono_ms() < until)
        pause_ms(1);
    g_initialized = false;
    pthread_mutex_lock(&g_app_tx_mtx);
    pthread_cond_broadcast(&g_tx_changed);
    pthread_mutex_unlock(&g_app_tx_mtx);
    chan_close(g_bus.tcp_payload);
    pthread_join(writer, NULL);
    TEST_ASSERT_EQUAL_UINT(1, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(sizeof(prior), size_buffer(g_app_tx_buf));
}

void test_data_reopen_keeps_a_queued_redials_bytes(void)
{
    peer_ended();
    snprintf(g_sess.pending_connect_call, CALLSIGN_MAX_SIZE, "BBB");
    uint8_t next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, next, sizeof(next)));
    size_t dropped = arq_discard_stale_tx();
    end_arrival();
    TEST_ASSERT_EQUAL_size_t(0, dropped);
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_size_t(sizeof(next), arq_discard_stale_tx()); /* really idle */
}

/* Even with the reply sent, the session-end callback can still owe an ID.
 * LISTEN OFF must not leave either that ID or a redial to key after a hop. */
void test_listen_off_during_peer_reply_releases_the_station_id(void)
{
    peer_ended();
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "AAA");
    atomic_store(&g_sid_mode, STATION_ID_ALWAYS_ON);
    sid_session_started(false);
    TEST_ASSERT_TRUE(sid_hold_connect("BBB"));
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_LISTEN_OFF };
    handle_cmd(&cmd);
    expect_event(ARQ_EV_APP_STOP_LISTEN);
    sid_session_ended();  /* from the old session's delayed callback */
    bool clear = !g_sid_connect[0] && !atomic_load(&g_sid_holding) &&
                 g_sid.owed == STATION_ID_OWED_NONE;
    sid_cancel_connect("test");
    station_id_unowe(&g_sid, STATION_ID_OWED_END);
    atomic_store(&g_sid_mode, STATION_ID_ALLOW);
    end_arrival();
    TEST_ASSERT_TRUE(clear);
}

/* LISTEN OFF sees CONNECTED in handle_cmd, but the peer's DISCONNECT
 * is already ahead of it. The ID becomes due only at event dispatch. */
void test_listen_off_behind_a_detached_disconnect_drops_the_id(void)
{
    static const arq_fsm_callbacks_t cbs = { .send_tx_frame = no_frame, .send_pattern = no_pattern };
    arq_fsm_set_callbacks(&cbs);
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    g_sess.session_id = 5;
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "AAA");
    atomic_store(&g_sid_mode, STATION_ID_ALWAYS_ON);
    sid_session_started(false);

    arq_event_t first = { .id = ARQ_EV_RX_DISCONNECT, .session_id = 5 }, second;
    arq_cmd_msg_t off = { .type = ARQ_CMD_LISTEN_OFF };
    handle_cmd(&off);
    TEST_ASSERT_TRUE(evq_pop_locked(&second));
    TEST_ASSERT_EQUAL_INT(ARQ_EV_APP_STOP_LISTEN, second.id);
    dispatch_queued(&first);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, g_sess.teardown);
    dispatch_queued(&second);
    sid_session_ended();  /* delayed end callback */
    bool clear = g_sid.owed == STATION_ID_OWED_NONE;
    station_id_unowe(&g_sid, STATION_ID_OWED_END);
    atomic_store(&g_sid_mode, STATION_ID_ALLOW);
    end_arrival();
    TEST_ASSERT_TRUE(clear);
}

void test_data_reopen_keeps_the_call_held_for_the_station_id(void)
{
    g_sess.conn_state = ARQ_CONN_LISTENING;
    snprintf(g_sid_connect, sizeof(g_sid_connect), "BBB");
    atomic_store(&g_sid_holding, true);
    uint8_t next[50] = { 2 };
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, next, sizeof(next)));
    size_t dropped = arq_discard_stale_tx();
    TEST_ASSERT_EQUAL_size_t(0, dropped);
    TEST_ASSERT_EQUAL_size_t(sizeof(next), size_buffer(g_app_tx_buf));
    sid_cancel_connect("test");
    TEST_ASSERT_EQUAL_size_t(0, arq_discard_stale_tx());
}

/* Cancelling a CONNECT held for a station ID need not end a session:
 * the call hasn't reached the FSM. Its bytes have to go here, even
 * behind another session's drain or with the next CONNECT on the bus. */
static void hold_dial_for_id(bool draining)
{
    arq_fsm_init(&g_sess);
    if (draining)
    {
        g_sess.conn_state = ARQ_CONN_CONNECTED;
        g_sess.teardown = ARQ_TD_DRAINING;
        snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "OLD");
    }
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "AAA");
    atomic_store(&g_sid_mode, STATION_ID_ALWAYS_ON);
    const arq_cmd_msg_t dial = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&dial));
    dispatch_submitted_call();
    TEST_ASSERT_EQUAL_STRING("BBB", g_sid_connect);
    uint8_t byte = 17;
    TEST_ASSERT_EQUAL_INT(0, arq_queue_data(&byte, 1));
    expect_event(ARQ_EV_APP_DATA_READY);
    TEST_ASSERT_EQUAL_INT(0, cb_fsm_tx_backlog());
    TEST_ASSERT_EQUAL_size_t(1, size_buffer(g_app_tx_buf));
}

static void end_id_dial(void)
{
    sid_cancel_connect("test");
    station_id_unowe(&g_sid, STATION_ID_OWED_END);
    atomic_store(&g_sid_mode, STATION_ID_ALLOW);
    g_host_told = false;
    arq_conn.dst_addr[0] = '\0';
    end_arrival();
}

void test_hangup_drops_the_held_calls_bytes_before_the_next_session(void)
{
    hold_dial_for_id(false);
    const arq_cmd_msg_t hangup = { .type = ARQ_CMD_DISCONNECT };
    handle_cmd(&hangup);
    expect_event(ARQ_EV_APP_DISCONNECT);
    size_t left = size_buffer(g_app_tx_buf);
    bool clear = !atomic_load(&g_sid_holding) && !g_sid_connect[0];
    /* The station is idle again: idle writes are permitted as before. */
    uint8_t byte = 18;
    int rc = arq_queue_data(&byte, 1);
    end_id_dial();
    TEST_ASSERT_TRUE(clear);
    TEST_ASSERT_EQUAL_size_t(0, left);
    TEST_ASSERT_EQUAL_INT(0, rc);
}

void test_client_exit_cannot_feed_the_held_call_into_an_old_drain(void)
{
    hold_dial_for_id(true);
    const arq_cmd_msg_t quit = { .type = ARQ_CMD_CLIENT_DISCONNECT };
    handle_cmd(&quit);
    /* The command worker has removed the hold. The event loop is still
     * draining OLD until it takes APP_DISCONNECT. */
    int available = cb_fsm_tx_backlog();
    uint8_t byte = 19;
    int rc = arq_queue_data(&byte, 1);
    cb_notify_disconnected(false);
    int idle = arq_queue_data(&byte, 1);
    end_id_dial();
    TEST_ASSERT_EQUAL_INT(0, available);
    TEST_ASSERT_EQUAL_INT(-1, rc);
    TEST_ASSERT_EQUAL_INT(0, idle);
}

/* ABORT is how an idle host empties the queue before another call.
 * The command and its successor can pass the bytes on the other bus. */
static void abort_before_call(bool held, bool dial)
{
    uint8_t tx[256], control[256];
    data_tx_buffer_arq = circular_buf_init(tx, sizeof(tx));
    data_tx_buffer_arq_control = circular_buf_init(control, sizeof(control));
    const uint8_t old = 84, fresh = 85;
    const arq_cmd_msg_t stop = { .type = ARQ_CMD_ABORT };
    const arq_cmd_msg_t call = { .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "CCC" };
    if (held)
        hold_dial_for_id(false);
    else
    {
        arq_fsm_init(&g_sess);
        snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "AAA");
        atomic_store(&g_sid_mode, STATION_ID_ALWAYS_ON);
        TEST_ASSERT_EQUAL_INT(0, arq_queue_data(&old, 1));
        expect_event(ARQ_EV_APP_DATA_READY);
    }
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&old, 1));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&stop));
    if (dial)
    {
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&call));
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&fresh, 1));
    }

    arq_cmd_msg_t cancel;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &cancel));
    handle_cmd(&cancel);
    expect_event(ARQ_EV_APP_DISCONNECT);
    if (dial)
    {
        dispatch_submitted_call();
        TEST_ASSERT_EQUAL_STRING("CCC", g_sid_connect);
    }
    else
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&fresh, 1));

    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);
    size_t left = size_buffer(g_app_tx_buf);
    uint8_t got = 0;
    if (left)
        TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, &got, 1));
    circular_buf_free(data_tx_buffer_arq);
    circular_buf_free(data_tx_buffer_arq_control);
    data_tx_buffer_arq = data_tx_buffer_arq_control = NULL;
    end_id_dial();

    TEST_ASSERT_EQUAL_UINT(2, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(1, left);
    TEST_ASSERT_EQUAL_UINT8(fresh, got);
}

void test_abort_held_call_retires_bus_writes_without_losing_the_next_dial(void)
{
    abort_before_call(true, true);
}

void test_idle_abort_empties_the_bus_before_idle_writes_resume(void)
{
    abort_before_call(false, false);
}

void test_idle_abort_preserves_the_next_dial_not_an_earlier_idle_write(void)
{
    abort_before_call(false, true);
}

/* The held dial fills the ring, the bus, then the reactor's retry slot.
 * Its cancellation must release the writer and retire all three. */
void test_cancel_held_call_releases_a_full_ring_bus_and_retry(void)
{
    hold_dial_for_id(false);
    static uint8_t rest[APP_TX_BUF_SIZE - 1];
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, rest, sizeof(rest)));
    const uint8_t b = 22;
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&b, 1));
    uint64_t ticket = UINT64_MAX;
    TEST_ASSERT_EQUAL_INT(-1, arq_submit_tcp_piece(&b, 1, &ticket));
    TEST_ASSERT_EQUAL_INT(EAGAIN, errno);

    pthread_t writer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&writer, NULL, arq_payload_bridge_worker, NULL));
    uint64_t until = mono_ms() + 5000;
    while (chan_size(g_bus.tcp_payload) == ARQ_CH_CAP_TCP_PAYLOAD && mono_ms() < until)
        pause_ms(1);
    size_t waiting = chan_size(g_bus.tcp_payload);
    pthread_mutex_lock(&g_sess_lock);
    bool cancelled = sid_cancel_connect("test");
    pthread_mutex_unlock(&g_sess_lock);
    int rc = arq_submit_tcp_piece(&b, 1, &ticket);
    chan_close(g_bus.tcp_payload);
    until = mono_ms() + 2000;
    while (!atomic_load(&g_payload_written) && mono_ms() < until)
        pause_ms(1);
    bool woke = atomic_load(&g_payload_written) != 0;
    if (!woke)   /* Also let a broken implementation reach the assertions. */
    {
        pthread_mutex_lock(&g_app_tx_mtx);
        reset_tx_locked();
        pthread_mutex_unlock(&g_app_tx_mtx);
    }
    pthread_join(writer, NULL);
    end_id_dial();

    TEST_ASSERT_EQUAL_size_t(ARQ_CH_CAP_TCP_PAYLOAD - 1, waiting);
    TEST_ASSERT_TRUE(cancelled);
    TEST_ASSERT_TRUE(woke);
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, ticket);
    TEST_ASSERT_EQUAL_UINT(ARQ_CH_CAP_TCP_PAYLOAD, atomic_load(&g_payload_sent));
    TEST_ASSERT_EQUAL_UINT(ARQ_CH_CAP_TCP_PAYLOAD, atomic_load(&g_payload_written));
    TEST_ASSERT_EQUAL_size_t(0, size_buffer(g_app_tx_buf));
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

typedef struct {
    char dir[32], key[64], peers[64], pub[96];
} test_keys_t;

static void configure_peera(test_keys_t *k, arq_crypto_mode_t mode)
{
    uint8_t mine[32], peer_priv[32], peer_pub[32];
    TEST_ASSERT_NOT_NULL(mkdtemp(k->dir));
    TEST_ASSERT_TRUE(sodium_init() >= 0);
    randombytes_buf(mine, sizeof(mine));
    randombytes_buf(peer_priv, sizeof(peer_priv));
    TEST_ASSERT_EQUAL_INT(0, crypto_scalarmult_base(peer_pub, peer_priv));
    snprintf(k->key, sizeof(k->key), "%s/station.key", k->dir);
    snprintf(k->peers, sizeof(k->peers), "%s/peers", k->dir);
    snprintf(k->pub, sizeof(k->pub), "%s/PEERA.pub", k->peers);
    write_key(k->key, mine);
    TEST_ASSERT_EQUAL_INT(0, mkdir(k->peers, 0700));
    write_key(k->pub, peer_pub);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(mode, k->key, k->peers));
}

static void remove_peera(const test_keys_t *k)
{
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(ARQ_CRYPTO_OFF, NULL, NULL));
    remove(k->pub); rmdir(k->peers); remove(k->key); rmdir(k->dir);
}
#endif

void test_late_connect_handshake_sends_pending_again(void)
{
#if !defined(ARQ_HAVE_CRYPTO)
    TEST_IGNORE_MESSAGE("built without libsodium");
#else
    test_keys_t keys = { .dir = "crypto_late_XXXXXX" };
    configure_peera(&keys, ARQ_CRYPTO_OPTIONAL);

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
    remove_peera(&keys);
#endif
}

/* arq:short_connect off, a CALL or an ACCEPT on a short connect frame goes no
 * further than arq_handle_incoming_connect_frame; the ordinary carriers are
 * taken either way, the short ones once it is on. */
void test_short_connect_off_takes_no_short_frame(void)
{
    static const struct { int mode; bool is_short; } on_carrier[] = {
        { MERCURY_MODE_MFSK_SC, true }, { MERCURY_MODE_MFSK_N32_SC, true },
        { MERCURY_MODE_MFSK, false },   { MERCURY_MODE_MFSK_N32, false },
    };
    char saved[CALLSIGN_MAX_SIZE];
    memcpy(saved, arq_conn.my_call_sign, sizeof(saved));
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "MYSTA");
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_short_connect));   /* off unless asked */
    for (int on = 0; on < 2; on++)
    {
        arq_protocol_set_short_connect(on);
        for (size_t i = 0; i < sizeof(on_carrier) / sizeof(on_carrier[0]); i++)
            for (int accept = 0; accept < 2; accept++)
            {
                uint8_t frame[INT_BUFFER_SIZE] = {0};
                int n = accept ? arq_protocol_build_accept(frame, sizeof(frame), 0x2A, "PEERA", "MYSTA", 2300,
                                                           0, false, -5.0f, 0x1234, false, false, false)
                               : arq_protocol_build_call(frame, sizeof(frame), 0x2A, "PEERA", "MYSTA",
                                                         2300, false, false);
                TEST_ASSERT_GREATER_THAN_INT(0, n);
                bool taken = on || !on_carrier[i].is_short;
                char what[64];
                snprintf(what, sizeof(what), "%s on mode %d, short_connect %d",
                         accept ? "ACCEPT" : "CALL", on_carrier[i].mode, on);
                g_evq_head = g_evq_tail = g_evq_count = 0;
                TEST_ASSERT_EQUAL_INT_MESSAGE(taken, arq_handle_incoming_connect_frame(frame, (size_t)n, -5.0f,
                                                                                       on_carrier[i].mode, 0), what);
                TEST_ASSERT_EQUAL_INT_MESSAGE(taken, (int)g_evq_count, what);
                if (taken)
                {
                    TEST_ASSERT_EQUAL_INT_MESSAGE(accept ? ARQ_EV_RX_ACCEPT : ARQ_EV_RX_CALL, g_evq[0].id, what);
                    TEST_ASSERT_EQUAL_INT_MESSAGE(on_carrier[i].mode, g_evq[0].mode, what);
                }
            }
    }
    arq_protocol_set_short_connect(false);
    memcpy(arq_conn.my_call_sign, saved, sizeof(saved));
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

/* A dial rejected locally has no session-end callback. A new caller
 * must not inherit the rejection, or any of the rejected dial's data. */
static void incoming_after_refusal(bool pending)
{
#if !defined(ARQ_HAVE_CRYPTO)
    (void)pending;
    TEST_IGNORE_MESSAGE("built without libsodium");
#else
    test_keys_t keys = { .dir = "crypto_ref_XXXXXX" };
    configure_peera(&keys, ARQ_CRYPTO_REQUIRED);

    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_LISTENING;
    const uint8_t stale = 99, fresh = 1;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&stale, 1));
    const arq_cmd_msg_t dial = { .type = ARQ_CMD_CONNECT, .arg0 = "MYSTA", .arg1 = "NOKEY" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&dial));
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&stale, 1));
    arq_cmd_msg_t cmd;
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &cmd));
    handle_cmd(&cmd);
    bool refused = g_dial_refused && !g_evq_count;
    int late = arq_submit_tcp_payload(&stale, 1);

    if (pending)
    {
        const arq_cmd_msg_t next = { .type = ARQ_CMD_CONNECT, .arg0 = "MYSTA", .arg1 = "PEERA" };
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&next));
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&fresh, 1));
    }
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    snprintf(g_sess.remote_call, CALLSIGN_MAX_SIZE, "PEERA");
    g_neg.session_id = g_sess.session_id;
    g_neg.valid = g_neg.offer = g_neg.accept = true;
    g_neg.caller = false;
    cb_notify_connected("PEERA", "MYSTA", false);
    if (pending)
    {
        TEST_ASSERT_TRUE(g_connect_sent > g_connect_handled);
        dispatch_submitted_call();
    }
    int rc = arq_submit_tcp_payload(&fresh, 1);
    TEST_ASSERT_EQUAL_INT(0, chan_close(g_bus.tcp_payload));
    arq_payload_bridge_worker(NULL);

    arq_xs_end(&g_xs);
    g_neg.valid = false;
    g_pending_ms = 0;
    g_sid_session = false;
    arq_conn.src_addr[0] = arq_conn.dst_addr[0] = '\0';
    arq_fsm_release(&g_sess);
    remove_peera(&keys);
    TEST_ASSERT_TRUE(refused);
    TEST_ASSERT_EQUAL_INT(-1, late);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc, "host data lost on the incoming call");
    TEST_ASSERT_EQUAL_size_t(0, g_dial_count);
    const uint8_t want[] = { fresh, fresh };
    uint8_t got[sizeof(want)];
    size_t n = pending ? 2 : 1;
    TEST_ASSERT_EQUAL_size_t(n, size_buffer(g_app_tx_buf));
    TEST_ASSERT_EQUAL_INT(0, read_buffer(g_app_tx_buf, got, n));
    TEST_ASSERT_EQUAL_MEMORY(want, got, n);
#endif
}

void test_incoming_call_after_a_crypto_refused_dial_keeps_host_data(void)
{
    incoming_after_refusal(false);
}

void test_incoming_call_leaves_a_later_dial_for_dispatch(void)
{
    incoming_after_refusal(true);
}

/* The host may fill the payload bus immediately after CONNECT gets OK.
 * Hold the command worker and the FSM in turn, without relying on a
 * particular scheduler or the size of the kernel's TCP buffers. */
void test_full_payload_bus_during_a_queued_connect_is_backpressure(void)
{
    arq_fsm_init(&g_sess);
    g_sess.conn_state = ARQ_CONN_LISTENING;
    arq_cmd_msg_t cmd = { .type = ARQ_CMD_CLIENT_CONNECT }, sent;
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    TEST_ASSERT_FALSE(arq_call_in_progress());
    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));

    atomic_fetch_add(&g_cmd_handled, 1);
    cmd = (arq_cmd_msg_t){ .type = ARQ_CMD_CONNECT, .arg0 = "AAA", .arg1 = "BBB" };
    TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_cmd(&cmd));
    uint8_t byte = 1;
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_submit_tcp_payload(&byte, 1));
    TEST_ASSERT_NOT_EQUAL(0, arq_submit_tcp_payload(&byte, 1));
    TEST_ASSERT_EQUAL_INT(EAGAIN, errno);
    bool queued = arq_call_in_progress();

    TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_cmd(&g_bus, &sent));
    handle_cmd(&sent);
    atomic_fetch_add(&g_cmd_handled, 1);
    TEST_ASSERT_EQUAL_size_t(1, g_evq_count);
    bool forwarded = arq_call_in_progress();
    arq_bytes_msg_t payload;
    for (int i = 0; i < ARQ_CH_CAP_TCP_PAYLOAD; i++)
        TEST_ASSERT_EQUAL_INT(0, arq_channel_bus_recv_payload(&g_bus, &payload));
    arq_fsm_release(&g_sess);
    TEST_ASSERT_TRUE(queued);
    TEST_ASSERT_TRUE(forwarded);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_disconnect_ignores_reserved_bytes);
    RUN_TEST(test_queue_keeps_the_session_of_the_decoded_round);
    RUN_TEST(test_incoming_call_after_a_crypto_refused_dial_keeps_host_data);
    RUN_TEST(test_incoming_call_leaves_a_later_dial_for_dispatch);
    RUN_TEST(test_full_payload_bus_during_a_queued_connect_is_backpressure);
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
    RUN_TEST(test_short_connect_off_takes_no_short_frame);
    RUN_TEST(test_ready_notifications_do_not_cross_other_events_or_a_drain);
    RUN_TEST(test_late_connect_handshake_sends_pending_again);
    RUN_TEST(test_abort_holds_a_scanner_until_the_disconnect_finishes);
    RUN_TEST(test_abort_hold_is_bounded_even_if_the_tx_worker_stalls);
    RUN_TEST(test_redial_drops_old_bytes_before_the_peer_reply);
    RUN_TEST(test_redial_drops_old_bytes_during_the_peer_reply);
    RUN_TEST(test_marked_disconnect_reserves_only_the_redials_bytes);
    RUN_TEST(test_redial_drops_only_pre_connect_bytes_still_on_the_payload_bus);
    RUN_TEST(test_redial_records_only_new_lines_against_the_new_peer);
    RUN_TEST(test_rejected_dial_does_not_send_late_bytes_to_the_live_peer);
    RUN_TEST(test_return_to_live_call_preserves_writes_on_the_bus);
    RUN_TEST(test_return_to_live_call_with_data_worker_waiting);
    RUN_TEST(test_live_retry_survives_a_refusal_and_reselection);
    RUN_TEST(test_refused_retry_is_not_restored_on_reselection);
    RUN_TEST(test_refusal_with_a_full_bus_and_abandoned_retries);
    RUN_TEST(test_approval_preserves_multiple_backlogged_writes_per_dial);
    RUN_TEST(test_redial_waits_for_a_full_event_queue);
    RUN_TEST(test_listen_off_is_not_dropped_behind_a_full_queue);
    RUN_TEST(test_abort_is_not_dropped_behind_a_full_queue);
    RUN_TEST(test_shutdown_with_an_outstanding_dial_and_a_full_event_queue);
    RUN_TEST(test_redial_behind_a_peer_end_not_yet_dispatched);
    RUN_TEST(test_completion_ahead_of_queued_connect_keeps_the_new_bytes);
    RUN_TEST(test_disconnect_keeps_a_submitted_but_not_handled_connect);
    RUN_TEST(test_data_held_by_the_reactor_does_not_follow_a_redial);
    RUN_TEST(test_disconnected_callback_drops_old_payload_still_on_the_bus);
    RUN_TEST(test_redial_keeps_new_bytes_when_payload_bridge_runs_first);
    RUN_TEST(test_redial_discards_a_blocked_write_when_the_ring_was_full);
    RUN_TEST(test_a_refused_connect_on_a_full_command_bus_does_not_hold_writes);
    RUN_TEST(test_socket_closed_before_the_fsm_takes_the_redial);
    RUN_TEST(test_shutdown_releases_a_payload_waiting_for_space);
    RUN_TEST(test_data_reopen_keeps_a_queued_redials_bytes);
    RUN_TEST(test_listen_off_during_peer_reply_releases_the_station_id);
    RUN_TEST(test_listen_off_behind_a_detached_disconnect_drops_the_id);
    RUN_TEST(test_data_reopen_keeps_the_call_held_for_the_station_id);
    RUN_TEST(test_hangup_drops_the_held_calls_bytes_before_the_next_session);
    RUN_TEST(test_client_exit_cannot_feed_the_held_call_into_an_old_drain);
    RUN_TEST(test_abort_held_call_retires_bus_writes_without_losing_the_next_dial);
    RUN_TEST(test_idle_abort_empties_the_bus_before_idle_writes_resume);
    RUN_TEST(test_idle_abort_preserves_the_next_dial_not_an_earlier_idle_write);
    RUN_TEST(test_cancel_held_call_releases_a_full_ring_bus_and_retry);
    RUN_TEST(test_a_repeated_disconnect_answered_releases_the_scanner);
    RUN_TEST(test_a_long_answer_keeps_the_scanner_held);
    RUN_TEST(test_an_answer_that_never_ends_releases_the_scanner);
    RUN_TEST(test_cq_and_station_id_fill_the_frame_of_their_mode);
    RUN_TEST(test_unanswered_call_does_not_inherit_a_released_bandwidth);
    return UNITY_END();
}
