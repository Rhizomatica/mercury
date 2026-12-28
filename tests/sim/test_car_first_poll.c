/* tests/sim/test_car_first_poll.c -- [arq] first_poll_floor: where the
 * caller's polls go before the callee has ever been heard.  Includes
 * carousel.c for its statics.
 *
 * Bench (CCIR poor, -3 and -6 dB): the caller took the ACCEPT, its DATAC16
 * poll was lost, the next one 23.5 s later too, and the callee, connected
 * only by a frame of the caller's, never was.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"
#include "sim_clock.h"
#include "sim_channel.h"
#include "sim_endpoint.h"
#include "sim_core.h"
#include "arq_fsm.h"
#include "freedv_api.h"

/* --- a caller alone, its keydowns written down --- */

static car_t car;
static car_frame_t keyed[16];
static uint64_t keyed_at[16];
static int nkeyed;
static uint64_t now_ms;

static void io_keydown(void *ctx, const car_frame_t *frames, int n)
{
    (void)ctx;
    TEST_ASSERT_TRUE(n > 0 && nkeyed < 16);
    keyed_at[nkeyed] = now_ms;
    keyed[nkeyed++] = frames[0];
}
static size_t io_tx_pending(void *ctx) { (void)ctx; return 0; }
static size_t io_tx_read(void *ctx, uint8_t *buf, size_t max) { (void)ctx; (void)buf; (void)max; return 0; }
static void io_bind_rx(void *ctx, int mode) { (void)ctx; (void)mode; }
static void io_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

static void caller_after(int accept_mode, int tx_level, bool pattern)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.keydown = io_keydown; io.bind_rx = io_bind_rx;
    io.tx_pending = io_tx_pending; io.tx_read = io_tx_read;
    io.pattern = pattern ? io_pattern : NULL;
    nkeyed = 0;
    now_ms = 100000;
    car_init(&car, &io, 0, tx_level);
    car.peer_snr_db = -4.5f; car.peer_snr_ms = now_ms;    /* the CALL's reading: not control-deaf */
    car_seed_accept_mode(&car, accept_mode);
    car_start_sender(&car, now_ms);
}
static void caller(int tx_level, bool pattern) { caller_after(ARQ_CONTROL_MODE, tx_level, pattern); }

/* The caller runs on, hearing nothing, until it has keyed n times. */
static void run_unheard(int n)
{
    for (int i = 0; i < 1000 && nkeyed < n; i++) {
        int before = nkeyed;
        uint64_t d = car_next_deadline(&car);
        TEST_ASSERT_TRUE(d != UINT64_MAX);
        if (d > now_ms) now_ms = d;
        car_on_time(&car, now_ms);
        if (nkeyed > before) {
            now_ms += (uint64_t)sim_channel_airtime_ms(keyed[nkeyed - 1].mode, 0);
            car_on_tx_done(&car, now_ms);
        }
    }
    TEST_ASSERT_EQUAL_INT(n, nkeyed);
}

static bool on_floor(int i)
{
    return keyed[i].mode == lmode(&car, 0) && keyed[i].bytes[0] == CTL_FLOOR_MARK;
}
static bool on_ctl_mode(int i) { return keyed[i].mode == ctl_mode(&car); }

void setUp(void) { car_set_first_poll_floor(false); }
void tearDown(void) { car_set_first_poll_floor(false); }

/* Off, as before: every poll on the control mode, 23.5 s apart. */
void test_off_every_poll_stays_on_the_control_mode(void)
{
    caller(0, true);
    run_unheard(4);
    for (int i = 0; i < 4; i++) TEST_ASSERT_TRUE(on_ctl_mode(i));
    for (int i = 1; i < 4; i++)
        TEST_ASSERT_UINT64_WITHIN(500, 23500, keyed_at[i] - keyed_at[i - 1]);
    TEST_ASSERT_FALSE(car.floor_ask);
}

void test_on_the_polls_after_an_unanswered_first_go_on_the_floor(void)
{
    car_set_first_poll_floor(true);
    caller(0, true);
    run_unheard(4);
    TEST_ASSERT_TRUE(on_ctl_mode(0));
    for (int i = 1; i < 4; i++) TEST_ASSERT_TRUE(on_floor(i));
    /* The second goes out when it would have; the third after the slot of a
     * poll as long as the floor's. */
    TEST_ASSERT_UINT64_WITHIN(500, 23500, keyed_at[1] - keyed_at[0]);
    TEST_ASSERT_TRUE(keyed_at[2] - keyed_at[1] >
                     23500 + sim_channel_airtime_ms(lmode(&car, 0), 0) - sim_channel_airtime_ms(ctl_mode(&car), 0) - 500);
}

/* The callee's decoder is on another rung: it would not hear the floor. */
void test_on_a_start_above_the_floor_changes_nothing(void)
{
    car_set_first_poll_floor(true);
    caller(2, true);
    run_unheard(3);
    for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(on_ctl_mode(i));
}

/* An ACCEPT on MFSK, the floor's or another, comes late already. */
void test_on_after_an_accept_on_mfsk_changes_nothing(void)
{
    int modes[2] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    car_set_first_poll_floor(true);
    for (int k = 0; k < 2; k++) {
        caller_after(modes[k], 0, true);
        run_unheard(3);
        for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(on_ctl_mode(i));
    }
}

void test_on_without_patterns_changes_nothing(void)
{
    car_set_first_poll_floor(true);
    caller(0, false);
    run_unheard(3);
    for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(on_ctl_mode(i));
}

/* Heard once, an unanswered poll goes again as it does off... */
void test_on_a_silence_after_the_peer_was_heard_changes_nothing(void)
{
    car_frame_t was[3]; uint64_t at[3];
    for (int on = 0; on < 2; on++) {
        car_set_first_poll_floor(on);
        caller(0, true);
        car.m_heard_ever = true;
        run_unheard(3);
        if (!on) { memcpy(was, keyed, sizeof(was)); memcpy(at, keyed_at, sizeof(at)); continue; }
        for (int i = 0; i < 3; i++) {
            TEST_ASSERT_TRUE(on_ctl_mode(i));
            TEST_ASSERT_EQUAL_INT(was[i].mode, keyed[i].mode);
            TEST_ASSERT_EQUAL_UINT64(at[i], keyed_at[i]);
        }
    }
}

/* ...and heard after a floor poll, its control is back on the control mode. */
void test_on_heard_after_a_floor_poll_leaves_the_floor(void)
{
    car_set_first_poll_floor(true);
    caller(0, true);
    run_unheard(2);
    TEST_ASSERT_TRUE(on_floor(1));
    car.idle_poll = true;
    TEST_ASSERT_EQUAL_INT(lmode(&car, 0), my_ctl_mode(&car));
    car.m_heard_ever = true;
    TEST_ASSERT_EQUAL_INT(ctl_mode(&car), my_ctl_mode(&car));
}

/* --- two stations --- */

typedef struct { uint64_t a_up, b_up, sent, end; bool floor_ask; } run_t;

static uint8_t blob[1024], rx[2048];

/* A calls B at -5 dB; once B has the CALL, A's DATAC16 frames are lost for
 * lose_ms.  Then 1 KB from A, with a silence of its own in it:
 * cut_ms after the write A's frames are lost for 60 s. */
static run_t session(bool on, uint64_t lose_ms, uint64_t cut_ms)
{
    run_t r = {0};
    car_set_first_poll_floor(on);
    sim_channel_cfg_t cfg = { .seed = 7, .per = 0.0, .guard_ms = 150 };
    sim_t *s = sim_create(&cfg, "A0AAA", "B0BBB");
    TEST_ASSERT_NOT_NULL(s);
    sim_set_rx_snr(s, -5.0f);
    sim_set_snr(s, -5.0);
    sim_set_half_duplex(s, true);
    sim_set_carrier_sense(s, true, 300);
    arq_event_t listen = { .id = ARQ_EV_APP_LISTEN };
    sim_inject(s, sim_b(s), &listen);
    arq_event_t conn = { .id = ARQ_EV_APP_CONNECT };
    snprintf(conn.remote_call, CALLSIGN_MAX_SIZE, "%s", "B0BBB");
    uint64_t t0 = sim_clock_now();
    sim_inject(s, sim_a(s), &conn);

    uint64_t lossy = 0;
    while (sim_clock_now() - t0 < 120000 && !r.b_up) {
        if (sim_run_until_idle(s, 100) == 0) break;
        uint64_t t = sim_clock_now() - t0;
        if (!r.a_up && sim_endpoint_session(sim_a(s))->conn_state == ARQ_CONN_CONNECTED) r.a_up = t;
        if (lose_ms && !lossy && sim_endpoint_session(sim_b(s))->conn_state == ARQ_CONN_ACCEPTING) {
            sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 1.0);
            lossy = t;
        }
        if (lossy && t - lossy >= lose_ms) sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 0.0);
        if (sim_endpoint_session(sim_b(s))->conn_state == ARQ_CONN_CONNECTED) r.b_up = t;
    }
    sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 0.0);
    if (r.b_up) {
        for (size_t i = 0; i < sizeof(blob); i++) blob[i] = (uint8_t)(i * 7 + (i >> 5));
        sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
        arq_event_t ready = { .id = ARQ_EV_APP_DATA_READY };
        sim_inject(s, sim_a(s), &ready);
        uint64_t t1 = sim_clock_now();
        size_t got = 0;
        while (sim_clock_now() - t1 < 600000 && got < sizeof(blob)) {
            uint64_t t = sim_clock_now() - t1;
            if (cut_ms) sim_set_snr_asym(s, t >= cut_ms && t < cut_ms + 60000 ? -30.0 : -5.0, -5.0);
            if (sim_run_until_idle(s, 100) == 0) break;
            got = sim_endpoint_delivered(sim_b(s), rx, sizeof(rx));
        }
        r.sent = got;
        r.end = sim_clock_now() - t0;
        TEST_ASSERT_EQUAL_MEMORY(blob, rx, got);
    }
    r.floor_ask = sim_endpoint_session(sim_a(s))->car->floor_ask;
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    return r;
}

static void same(run_t a, run_t b)
{
    TEST_ASSERT_EQUAL_UINT64(a.a_up, b.a_up);
    TEST_ASSERT_EQUAL_UINT64(a.b_up, b.b_up);
    TEST_ASSERT_EQUAL_UINT64(a.sent, b.sent);
    TEST_ASSERT_EQUAL_UINT64(a.end, b.end);
}

/* The caller's DATAC16 frames lost for 55 s: off the callee is not up in the
 * bench's 60 s; on, the floor poll brings it up, and the data goes. */
void test_a_lost_first_poll_connects_on_the_floor(void)
{
    run_t off = session(false, 55000, 0), on = session(true, 55000, 0);
    TEST_ASSERT_TRUE(off.a_up > 0 && off.a_up == on.a_up);
    TEST_ASSERT_TRUE(off.b_up == 0 || off.b_up > 60000);
    TEST_ASSERT_TRUE(on.b_up > 0 && on.b_up < 60000);
    TEST_ASSERT_TRUE(on.floor_ask);
    TEST_ASSERT_EQUAL_UINT64(sizeof(blob), on.sent);
}

void test_an_answered_first_poll_changes_nothing(void)
{
    run_t off = session(false, 0, 0), on = session(true, 0, 0);
    TEST_ASSERT_EQUAL_UINT64(sizeof(blob), off.sent);
    TEST_ASSERT_FALSE(on.floor_ask);
    same(off, on);
}

void test_a_silence_in_the_middle_changes_nothing(void)
{
    run_t clean = session(false, 0, 0), off = session(false, 0, 30000), on = session(true, 0, 30000);
    TEST_ASSERT_EQUAL_UINT64(sizeof(blob), off.sent);
    TEST_ASSERT_TRUE(off.end > clean.end);          /* the silence cost it something */
    TEST_ASSERT_FALSE(on.floor_ask);
    same(off, on);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_off_every_poll_stays_on_the_control_mode);
    RUN_TEST(test_on_the_polls_after_an_unanswered_first_go_on_the_floor);
    RUN_TEST(test_on_a_start_above_the_floor_changes_nothing);
    RUN_TEST(test_on_after_an_accept_on_mfsk_changes_nothing);
    RUN_TEST(test_on_without_patterns_changes_nothing);
    RUN_TEST(test_on_a_silence_after_the_peer_was_heard_changes_nothing);
    RUN_TEST(test_on_heard_after_a_floor_poll_leaves_the_floor);
    RUN_TEST(test_a_lost_first_poll_connects_on_the_floor);
    RUN_TEST(test_an_answered_first_poll_changes_nothing);
    RUN_TEST(test_a_silence_in_the_middle_changes_nothing);
    return UNITY_END();
}
