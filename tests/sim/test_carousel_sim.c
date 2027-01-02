/* tests/sim/test_carousel_sim.c -- the carousel data plane through the real
 * ARQ FSM, on the two-FSM sim
 *
 * test_carousel runs the carousel alone; this runs it inside arq_fsm.c: the
 * CALL/ACCEPT connect (the ACCEPT is the first poll), the session CRC seed,
 * the payload decoder binding (sim_core delivers a payload frame only in the
 * mode the receiver is bound to), keydowns of separate bursts, the lost-peer
 * watchdog and the DISCONNECT.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "modem_mfsk.h"
#include "modem_psk.h"             /* MERCURY_MODE_PSK3 */
#include "sim_clock.h"
#include "sim_channel.h"
#include "sim_endpoint.h"
#include "sim_core.h"

#include "arq_fsm.h"
#include "carousel.h"
#include "carousel.h"
#include "arq.h"
#include "arq_timing.h"
#include "freedv_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int arq_test_session_bw_hz;   /* arq_test_stubs.c: the negotiated BW */

void setUp(void)    { }
void tearDown(void)
{
    arq_test_session_bw_hz = ARQ_BANDWIDTH_FULL_HZ;
    arq_protocol_set_short_connect(false);
    atomic_store(&arq_silence_fallback_s, ARQ_SILENCE_FALLBACK_S_DEFAULT);
}

static sim_t *make_sim(uint64_t seed, double per)
{
    sim_channel_cfg_t chan = { .seed = seed, .per = per, .guard_ms = 100 };
    sim_t *s = sim_create(&chan, "A0AAA", "B0BBB");
    TEST_ASSERT_NOT_NULL(s);
    sim_set_half_duplex(s, true);
    sim_set_carrier_sense(s, true, 400);
    return s;
}

static void connect_ab(sim_t *s)
{
    arq_event_t listen = { .id = ARQ_EV_APP_LISTEN };
    sim_inject(s, sim_b(s), &listen);
    arq_event_t conn = { .id = ARQ_EV_APP_CONNECT };
    snprintf(conn.remote_call, CALLSIGN_MAX_SIZE, "%s", "B0BBB");
    sim_inject(s, sim_a(s), &conn);
}

static void queue(sim_t *s, sim_endpoint_t *ep, const uint8_t *data, size_t len)
{
    sim_endpoint_queue_tx(ep, data, len);
    arq_event_t dready = { .id = ARQ_EV_APP_DATA_READY };
    sim_inject(s, ep, &dready);
}

static void fill(uint8_t *b, size_t n, int k)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)((i * (size_t)k + 7) & 0xFF);
}

/* Delivered is an exact prefix of sent. */
static bool intact_prefix(sim_endpoint_t *dst, const uint8_t *sent, size_t sent_len, size_t *got)
{
    static uint8_t rx[64 * 1024];
    size_t n = sim_endpoint_delivered(dst, rx, sizeof(rx));
    if (got) *got = n;
    return n <= sent_len && memcmp(rx, sent, n) == 0;
}

static arq_conn_state_t state(sim_endpoint_t *ep) { return sim_endpoint_session(ep)->conn_state; }

/* Measured NVIS (pathsim --midlat-dist-nvis --snr 10), per-mode erasure: as
 * ab_bench, conn_bench and carousel_sim.c. */
static const sim_mode_per_t NVIS[] = {
    { FREEDV_MODE_DATAC15, 0.20 }, { FREEDV_MODE_DATAC16, 0.20 },
    { FREEDV_MODE_DATAC13, 0.30 }, { FREEDV_MODE_DATAC14, 0.30 },
    { FREEDV_MODE_DATAC4,  0.45 }, { FREEDV_MODE_DATAC3,  0.67 },
    { FREEDV_MODE_DATAC1,  0.89 }, { FREEDV_MODE_DATAC17, 0.93 },
    { FREEDV_MODE_QAM16C2, 0.95 }, { MERCURY_MODE_PSK3,   0.05 },   /* as carousel_sim.c */
};
#define NVIS_N ((int)(sizeof(NVIS) / sizeof(NVIS[0])))

void test_car_connect_seeds_both_ends(void)
{
    sim_t *s = make_sim(1, 0.0);
    connect_ab(s);
    sim_run_until_idle(s, 120000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_TRUE(sim_endpoint_session(sim_a(s))->car_active);
    TEST_ASSERT_TRUE(sim_endpoint_session(sim_b(s))->car_active);
    uint16_t sa = sim_endpoint_crc_seed(sim_a(s)), sb = sim_endpoint_crc_seed(sim_b(s));
    TEST_ASSERT_NOT_EQUAL(0, sa);
    TEST_ASSERT_EQUAL_UINT16(sa, sb);
    sim_destroy(s);
}

/* A decoded ACCEPT can arrive without carrier sense. Check the first
 * poll, data already queued and a write partway through the guard. */
void test_car_first_keydown_guards_unsensed_accept(void)
{
    for (int write = 0; write <= 2; write++) {
        sim_t *s = make_sim(1, 0.0);
        sim_set_sense_miss(s, 1.0, 7);
        sim_endpoint_t *a = sim_a(s);
        uint8_t msg[] = "first";
        if (write == 1) sim_endpoint_queue_tx(a, msg, sizeof(msg));
        connect_ab(s);
        for (int i = 0; i < 1000 && state(a) != ARQ_CONN_CONNECTED; i++)
            sim_run_until_idle(s, 20);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(a));
        uint64_t accepted = sim_endpoint_session(a)->state_enter_ms;
        if (write == 2) {
            sim_run_until_idle(s, ARQ_CHANNEL_GUARD_MS / 2);
            TEST_ASSERT_FALSE(sim_keyed(s, a));
            queue(s, a, msg, sizeof(msg));
        }
        for (int i = 0; i < 100 && !sim_keyed(s, a); i++)
            sim_run_until_idle(s, 20);
        TEST_ASSERT_TRUE(sim_keyed(s, a));
        uint64_t gap = sim_clock_now() - accepted;
        TEST_ASSERT_GREATER_OR_EQUAL_UINT64(ARQ_CHANNEL_GUARD_MS, gap);
        TEST_ASSERT_LESS_OR_EQUAL_UINT64(ARQ_CHANNEL_GUARD_MS + 150, gap);
        /* Any queued data should go before B's first answer. */
        for (int i = 0; i < 1500 && !sim_keyed(s, sim_b(s)); i++)
            sim_run_until_idle(s, 20);
        TEST_ASSERT_TRUE(sim_keyed(s, sim_b(s)));
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        if (write) {
            size_t got;
            TEST_ASSERT_TRUE(intact_prefix(sim_b(s), msg, sizeof(msg), &got));
            TEST_ASSERT_EQUAL_size_t(sizeof(msg), got);
        }
        sim_destroy(s);
    }
}

/* Data queued after the connect: the idle station takes the turn. */
void test_car_transfer_after_connect(void)
{
    static uint8_t blob[8192];
    fill(blob, sizeof(blob), 13);
    sim_t *s = make_sim(42, 0.0);
    connect_ab(s);
    sim_run_until_idle(s, 120000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    queue(s, sim_a(s), blob, sizeof(blob));
    sim_run_until_idle(s, 1800000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    /* The session's byte counters (the UI's bytes transmitted / received)
     * follow the carousel too; they stayed at 0 on air (Pedro, 2026-10-02). */
    const arq_timing_ctx_t *tm = sim_timing(s);
    TEST_ASSERT_EQUAL_UINT64(sizeof(blob), tm->tx_bytes);
    TEST_ASSERT_EQUAL_UINT64(sizeof(blob), tm->rx_bytes);
    TEST_ASSERT_TRUE(tm->frames_tx > 0 && tm->frames_rx > 0);
    sim_destroy(s);
}

/* Both have data before the connect: the first round, then a handover. */
void test_car_bidirectional(void)
{
    static uint8_t ab[8192], ba[8192];
    fill(ab, sizeof(ab), 13);
    fill(ba, sizeof(ba), 29);
    sim_t *s = make_sim(7, 0.02);
    sim_endpoint_queue_tx(sim_a(s), ab, sizeof(ab));
    sim_endpoint_queue_tx(sim_b(s), ba, sizeof(ba));
    connect_ab(s);
    sim_run_until_idle(s, 1800000);
    size_t got_b, got_a;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), ab, sizeof(ab), &got_b));
    TEST_ASSERT_TRUE(intact_prefix(sim_a(s), ba, sizeof(ba), &got_a));
    TEST_ASSERT_EQUAL_size_t(sizeof(ab), got_b);
    TEST_ASSERT_EQUAL_size_t(sizeof(ba), got_a);
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
}

void test_car_lossy(void)
{
    static uint8_t blob[4096];
    fill(blob, sizeof(blob), 5);
    sim_t *s = make_sim(3, 0.25);
    sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
    connect_ab(s);
    sim_run_until_idle(s, 3600000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
    sim_destroy(s);
}

/* The peer vanishes mid-transfer: the session ends, it does not hang. */
void test_car_peer_loss_disconnects(void)
{
    static uint8_t blob[16384];
    fill(blob, sizeof(blob), 3);
    sim_t *s = make_sim(9, 0.0);
    sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
    connect_ab(s);
    sim_run_until_idle(s, 20000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    sim_set_per(s, 1.0);
    sim_run_until_idle(s, 900000);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    sim_destroy(s);
}

/* Run for ms of virtual time; the keydowns ep began in it. */
static int keydowns_in(sim_t *s, sim_endpoint_t *ep, uint64_t ms)
{
    int n = 0;
    bool was = sim_keyed(s, ep);
    for (uint64_t t = 0; t < ms; t += 100) {
        sim_run_until_idle(s, 100);
        bool k = sim_keyed(s, ep);
        if (k && !was) n++;
        was = k;
    }
    return n;
}

/* Connected both ends, nothing queued either way, at snr_db. */
static sim_t *idle_session(uint64_t seed, double snr_db)
{
    sim_t *s = make_sim(seed, 0.0);
    sim_set_snr(s, snr_db);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    return s;
}

/* #384: the peer leaves an idle session.  The lost-peer watchdog ran only
 * with data in flight, and the caller polled the vanished peer for 10 min,
 * until the operator aborted.  The caller ends 331 s after the loss: its
 * silence moves its control to the floor, and it waits for a floor poll the
 * callee would be listening for (car_recover_by_ms, #623). */
void test_car_idle_peer_loss_disconnects(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_set_per(s, 1.0);
    sim_run_until_idle(s, 360000);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    sim_destroy(s);
}

/* A lossy link, nothing to send either way: the session stays up.  An
 * unanswered idle poll was asked again only at the backoff (60 s), and the
 * lost-peer watchdog's 240 s holds three of those: two or three lost in a row
 * ended the session. */
void test_car_idle_lossy_link_stays_connected(void)
{
    int up = 0;
    for (uint64_t seed = 1; seed <= 20; seed++) {
        sim_t *s = idle_session(seed, 10.0);
        sim_set_per(s, 0.2);
        sim_run_until_idle(s, 1800000);
        up += state(sim_a(s)) == ARQ_CONN_CONNECTED && state(sim_b(s)) == ARQ_CONN_CONNECTED;
        sim_destroy(s);
    }
    TEST_ASSERT_EQUAL_INT(20, up);
}

/* #384: DISCONNECT after the peer has gone quiet: one try, not three. */
void test_car_disconnect_quiet_peer_one_try(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_set_per(s, 1.0);
    sim_run_until_idle(s, 150000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    int n = keydowns_in(s, sim_a(s), 120000);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    sim_destroy(s);
}

/* #384: Winlink's tail -- the client sends FF, the RMS answers FQ, and the
 * client hangs up as FQ arrives.  Everything was delivered, but the caller's
 * DISCONNECT waited for its carousel to go idle, after an ack and an idle
 * poll: 41 s, past the B2 client's 30 s before it forces the disconnect. */
void test_car_disconnect_after_reply_is_prompt(void)
{
    sim_t *s = idle_session(1, 10.0);
    uint8_t ff[40], fq[8];
    memset(ff, 'F', sizeof(ff)); memset(fq, 'Q', sizeof(fq));
    static uint8_t rx[256];
    queue(s, sim_a(s), ff, sizeof(ff));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(ff); i++)
        sim_run_until_idle(s, 100);
    queue(s, sim_b(s), fq, sizeof(fq));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(fq); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_size_t(sizeof(fq), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    sim_run_until_idle(s, 20000);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
}

/* B2F's tail: the caller's FQ reaches the callee, whose application hangs up
 * on it with nothing of its own left to send.  Its DISCONNECT took the slot
 * of the ack it owed, so the caller never heard the FQ arrive ("3 bytes of
 * ours undelivered" at every end, KG9NI-K7EK, 2026-11-04).  Now the callee
 * answers first, saying it has hung up (M_END): the caller has the ack, and
 * ends the session itself. */
void test_car_callee_hangup_acks_last_bytes(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        sim_t *s = idle_session(seed, 10.0);
        uint8_t fq[3] = { 'F', 'Q', '\r' };
        static uint8_t rx[64];
        queue(s, sim_a(s), fq, sizeof(fq));
        for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(fq); i++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_EQUAL_size_t(sizeof(fq), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_b(s), &disc);

        const car_t *car = sim_endpoint_session(sim_a(s))->car;
        size_t inflight = car_tx_inflight(car);
        bool caller_ended;
        /* ...read as the caller leaves CONNECTED, on the frame that took it out */
        for (int i = 0; i < 6000 && state(sim_a(s)) == ARQ_CONN_CONNECTED; i++) {
            sim_run_until_idle(s, 100);
            inflight = car_tx_inflight(car);
        }
        caller_ended = state(sim_a(s)) == ARQ_CONN_DISCONNECTING;
        sim_run_until_idle(s, 60000);

        TEST_ASSERT_EQUAL_size_t_MESSAGE(0, inflight, "the caller left with its FQ unconfirmed");
        TEST_ASSERT_TRUE_MESSAGE(caller_ended, "the caller did not end the session on the M_END");
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
        TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_a(s)));
        TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_b(s)));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* The caller's application answers just after the caller chose to ack the
 * callee's last bytes, before the ack is keyed (K7EK-KG9NI, 2026-12-21
 * 23:49:22Z), on the MFSK floor, where the ack carries no round: the round
 * goes in the ack's place.  The ack went alone, and the answer waited out the
 * callee's slot after it: 25 s to deliver, not 14. */
void test_car_late_answer_goes_in_place_of_the_ack(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        sim_t *s = idle_session(seed, -4.0);
        uint8_t banner[35] = "B2A-thirty-five-bytes-of-banner---";
        uint8_t answer[27] = "A2B-twenty-seven-bytes----";
        static uint8_t rx[64];
        queue(s, sim_b(s), banner, sizeof(banner));
        for (int i = 0; i < 12000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(banner); i++)
            sim_run_until_idle(s, 50);
        TEST_ASSERT_EQUAL_size_t(sizeof(banner), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));

        sim_run_until_idle(s, 300);       /* past the choice, before the key */
        queue(s, sim_a(s), answer, sizeof(answer));
        uint64_t t0 = sim_clock_now();
        while (sim_clock_now() - t0 < 60000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(answer))
            sim_run_until_idle(s, 100);
        uint64_t took = sim_clock_now() - t0;
        TEST_ASSERT_EQUAL_size_t(sizeof(answer), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
        TEST_ASSERT_EQUAL_MEMORY(answer, rx, sizeof(answer));
        TEST_ASSERT_LESS_THAN_UINT64_MESSAGE(18000, took, "the answer waited behind an ack of its own");

        /* the ack the round displaced still comes: nothing of the callee's is left over */
        sim_run_until_idle(s, 30000);
        TEST_ASSERT_EQUAL_size_t(0, car_tx_inflight(sim_endpoint_session(sim_b(s))->car));
        TEST_ASSERT_EQUAL_size_t(sizeof(banner), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* ...and its application hangs up 2 s after that answer, as BPQ32 does on its
 * FQ.  The round went in the ack's place and acknowledges nothing, so the ack
 * is still owed, and the DISCONNECT waits for it: it goes as soon as the round
 * is answered, not with the next idle poll (46 s from the hang-up, not 29). */
void test_car_late_answer_then_hangup_ends_soon(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        sim_t *s = idle_session(seed, -4.0);
        uint8_t banner[35] = "B2A-thirty-five-bytes-of-banner---";
        uint8_t answer[27] = "A2B-twenty-seven-bytes----";
        static uint8_t rx[64];
        queue(s, sim_b(s), banner, sizeof(banner));
        for (int i = 0; i < 12000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(banner); i++)
            sim_run_until_idle(s, 50);
        TEST_ASSERT_EQUAL_size_t(sizeof(banner), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));

        sim_run_until_idle(s, 300);       /* past the choice, before the key */
        queue(s, sim_a(s), answer, sizeof(answer));
        sim_run_until_idle(s, 2000);
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_a(s), &disc);
        uint64_t t0 = sim_clock_now();
        const car_t *car = sim_endpoint_session(sim_b(s))->car;
        size_t inflight = car_tx_inflight(car);
        while (sim_clock_now() - t0 < 120000 &&
               (state(sim_a(s)) == ARQ_CONN_CONNECTED || state(sim_a(s)) == ARQ_CONN_DISCONNECTING ||
                state(sim_b(s)) == ARQ_CONN_CONNECTED || state(sim_b(s)) == ARQ_CONN_DISCONNECTING)) {
            if (state(sim_b(s)) == ARQ_CONN_CONNECTED) inflight = car_tx_inflight(car);
            sim_run_until_idle(s, 100);
        }
        uint64_t took = sim_clock_now() - t0;

        TEST_ASSERT_EQUAL_size_t(sizeof(answer), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
        TEST_ASSERT_EQUAL_MEMORY(answer, rx, sizeof(answer));
        TEST_ASSERT_EQUAL_size_t_MESSAGE(0, inflight, "the callee was hung up on with its last bytes unconfirmed");
        TEST_ASSERT_LESS_THAN_UINT64_MESSAGE(32000, took, "the DISCONNECT waited for an idle poll");
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* The mirror case (#585): the callee's last bytes reach the caller, whose
 * application hangs up on them at once, with nothing of its own left.  The
 * ack the caller owed waits APP_GRACE_MS for an answer to carry, and its
 * DISCONNECT, keyed inside that wait, took the ack's place: the callee logged
 * "20 bytes of ours unconfirmed" with every byte delivered (P2P and a TNC
 * probe, 2026-11-16).  Now the caller acks first, then ends the session. */
void test_car_caller_hangup_acks_last_bytes(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        sim_t *s = idle_session(seed, 10.0);
        uint8_t last[20] = "B2A-twenty-bytes-yy";
        static uint8_t rx[64];
        queue(s, sim_b(s), last, sizeof(last));
        for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(last); i++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_EQUAL_size_t(sizeof(last), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_a(s), &disc);

        const car_t *car = sim_endpoint_session(sim_b(s))->car;
        size_t inflight = car_tx_inflight(car);
        /* ...read as the callee leaves CONNECTED, on the DISCONNECT that took
         * it out: what it would call unconfirmed */
        for (int i = 0; i < 6000 && state(sim_b(s)) == ARQ_CONN_CONNECTED; i++) {
            inflight = car_tx_inflight(car);
            sim_run_until_idle(s, 100);
        }
        sim_run_until_idle(s, 60000);

        TEST_ASSERT_EQUAL_size_t_MESSAGE(0, inflight, "the callee was hung up on with its last bytes unconfirmed");
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
        TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_a(s)));
        TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_b(s)));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* #585 at the floor: the caller's ack of the callee's last bytes is a
 * 13.5 s MFSK keydown, and its teardown ends 31 s after the hang-up, past
 * the 30 s at which a Winlink client forces its own.  Its second DISCONNECT
 * then finds the drain over (the ack went at 14 s) and the teardown under
 * way, which it lets carry on: the callee still has its bytes acknowledged. */
void test_car_caller_hangup_at_floor_survives_second_disconnect(void)
{
    for (uint64_t seed = 1; seed <= 4; seed++) {
        sim_t *s = idle_session(seed, -10.0);
        uint8_t last[20] = "B2A-twenty-bytes-yy";
        static uint8_t rx[64];
        queue(s, sim_b(s), last, sizeof(last));
        for (int i = 0; i < 12000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(last); i++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_EQUAL_size_t(sizeof(last), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_a(s), &disc);
        uint64_t t0 = sim_clock_now();

        const car_t *car = sim_endpoint_session(sim_b(s))->car;
        size_t inflight = car_tx_inflight(car);
        while (sim_clock_now() - t0 < 30000) {
            if (state(sim_b(s)) == ARQ_CONN_CONNECTED) inflight = car_tx_inflight(car);
            sim_run_until_idle(s, 100);
        }
        /* the client's own, 30 s on: the drain is over by then */
        TEST_ASSERT_NOT_EQUAL_MESSAGE(ARQ_CONN_CONNECTED, state(sim_a(s)), "the caller still drains at 30 s");
        sim_inject(s, sim_a(s), &disc);
        for (int i = 0; i < 6000 && state(sim_b(s)) == ARQ_CONN_CONNECTED; i++) {
            inflight = car_tx_inflight(car);
            sim_run_until_idle(s, 100);
        }
        sim_run_until_idle(s, 120000);

        TEST_ASSERT_EQUAL_size_t_MESSAGE(0, inflight, "the callee was hung up on with its last bytes unconfirmed");
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* An end whose application hangs up while the peer is still sending: the
 * rest of the peer's data has no one to read it.  Until now that end's
 * DISCONNECT waited for all of it (car_is_drained needed the peer's
 * direction done), up to the 148 s drain budget at the floor, and the caller
 * answered each round with a pattern, which cannot say it has hung up: the
 * sender never knew (on air, VE4KLM -> K7EK, 13 Dec 2026 21:55Z: 149 s, 682
 * bytes unread; the callee: 8, 10 and 11 Dec).  Now the session ends within
 * an exchange or two of the hang-up.  Returns the time from the hang-up to
 * both ends out of the session. */
static uint64_t hangup_mid_stream(uint64_t seed, double snr_db, bool caller_hangs_up)
{
    sim_t *s = idle_session(seed, snr_db);
    sim_set_per(s, (double)(seed - 1) * 0.05);       /* 0 to 15 % of frames lost */
    sim_endpoint_t *tx = caller_hangs_up ? sim_b(s) : sim_a(s);
    sim_endpoint_t *rxe = caller_hangs_up ? sim_a(s) : sim_b(s);
    static uint8_t big[3000], rx[4096];
    fill(big, sizeof(big), 13);
    queue(s, tx, big, sizeof(big));
    for (int i = 0; i < 12000 && sim_endpoint_delivered(rxe, rx, sizeof(rx)) == 0; i++)
        sim_run_until_idle(s, 100);
    size_t got = sim_endpoint_delivered(rxe, rx, sizeof(rx));
    TEST_ASSERT_TRUE_MESSAGE(got > 0 && got < sizeof(big), "the hang-up does not come mid-stream");
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, rxe, &disc);
    uint64_t t0 = sim_clock_now();
    while (sim_clock_now() - t0 < 400000 &&
           (state(sim_a(s)) == ARQ_CONN_CONNECTED || state(sim_a(s)) == ARQ_CONN_DISCONNECTING ||
            state(sim_b(s)) == ARQ_CONN_CONNECTED || state(sim_b(s)) == ARQ_CONN_DISCONNECTING))
        sim_run_until_idle(s, 100);
    uint64_t took = sim_clock_now() - t0;
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_TRUE_MESSAGE(intact_prefix(rxe, big, sizeof(big), NULL), "delivered data corrupt");
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    return took;
}

/* Both ways in flight when the caller hangs up: its own data still goes,
 * all of it, and the callee's stops. */
void test_car_caller_hangup_both_ways_delivers_its_own(void)
{
    const double snr[] = { -10.0, -5.0, 10.0 };
    for (int k = 0; k < 3; k++) {
        sim_t *s = idle_session(1, snr[k]);
        static uint8_t big[3000], mine[600], rx[4096];
        fill(big, sizeof(big), 13); fill(mine, sizeof(mine), 5);
        queue(s, sim_b(s), big, sizeof(big));
        for (int i = 0; i < 12000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) == 0; i++)
            sim_run_until_idle(s, 100);
        queue(s, sim_a(s), mine, sizeof(mine));
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_a(s), &disc);
        uint64_t t0 = sim_clock_now();
        while (sim_clock_now() - t0 < 400000 &&
               (state(sim_a(s)) == ARQ_CONN_CONNECTED || state(sim_a(s)) == ARQ_CONN_DISCONNECTING ||
                state(sim_b(s)) == ARQ_CONN_CONNECTED || state(sim_b(s)) == ARQ_CONN_DISCONNECTING))
            sim_run_until_idle(s, 100);
        size_t got = 0;
        bool ok = intact_prefix(sim_b(s), mine, sizeof(mine), &got);
        char msg[128];
        snprintf(msg, sizeof(msg), "%.0f dB: %zu of %zu bytes of the caller's delivered, %llu ms",
                 snr[k], got, sizeof(mine), (unsigned long long)(sim_clock_now() - t0));
        TEST_ASSERT_TRUE_MESSAGE(ok && got == sizeof(mine), msg);
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

void test_car_caller_hangup_mid_stream_ends_soon(void)
{
    const double snr[] = { -10.0, -5.0, 10.0 };
    for (int k = 0; k < 3; k++)
        for (uint64_t seed = 1; seed <= 4; seed++) {
            uint64_t took = hangup_mid_stream(seed, snr[k], true);
            char msg[96];
            snprintf(msg, sizeof(msg), "%.0f dB seed %d: %llu ms from the caller's hang-up",
                     snr[k], (int)seed, (unsigned long long)took);
            TEST_ASSERT_TRUE_MESSAGE(took <= 45000, msg);
        }
}

void test_car_callee_hangup_mid_stream_ends_soon(void)
{
    const double snr[] = { -10.0, -5.0, 10.0 };
    for (int k = 0; k < 3; k++)
        for (uint64_t seed = 1; seed <= 4; seed++) {
            uint64_t took = hangup_mid_stream(seed, snr[k], false);
            char msg[96];
            snprintf(msg, sizeof(msg), "%.0f dB seed %d: %llu ms from the callee's hang-up",
                     snr[k], (int)seed, (unsigned long long)took);
            TEST_ASSERT_TRUE_MESSAGE(took <= 45000, msg);
        }
}

/* An application hangs up with its own data still to go and the peer's on its
 * way: what arrives from then on nobody reads, so the peer is never told it
 * was delivered.  It was, down to BUFFER 0 (specs/teardown/HangupAck.tla). */
void test_car_hangup_acknowledges_nothing_unread(void)
{
    const double snr[] = { -10.0, -5.0, 10.0 };
    for (int k = 0; k < 6; k++) {
        sim_t *s = idle_session(1, snr[k / 2]);
        sim_endpoint_t *gone = k & 1 ? sim_a(s) : sim_b(s), *peer = k & 1 ? sim_b(s) : sim_a(s);
        static uint8_t mine[600], theirs[300], rx[1024];
        fill(mine, sizeof(mine), 5); fill(theirs, sizeof(theirs), 13);
        queue(s, gone, mine, sizeof(mine));
        queue(s, peer, theirs, sizeof(theirs));
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, gone, &disc);
        TEST_ASSERT_EQUAL_size_t(0, sim_endpoint_delivered(gone, rx, sizeof(rx)));
        bool ended = false;
        for (int i = 0; i < 6000 && !ended; i++) {
            sim_run_until_idle(s, 100);
            ended = state(peer) != ARQ_CONN_CONNECTED;
            if (ended) break;
            sim_endpoint_set_active(peer);
            size_t held = (size_t)sim_endpoint_callbacks()->tx_backlog() +
                          car_tx_inflight(sim_endpoint_session(peer)->car);
            TEST_ASSERT_EQUAL_size_t_MESSAGE(sizeof(theirs), held, "bytes nobody read were acknowledged");
        }
        TEST_ASSERT_TRUE_MESSAGE(ended, "the session did not end");
        TEST_ASSERT_EQUAL_size_t(0, sim_endpoint_delivered(gone, rx, sizeof(rx)));
        size_t got = 0;
        TEST_ASSERT_TRUE(intact_prefix(peer, mine, sizeof(mine), &got));
        TEST_ASSERT_EQUAL_size_t_MESSAGE(sizeof(mine), got, "the last data of the end that hung up");
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

/* The caller's ack says M_END and the path dies before its DISCONNECT: the
 * callee ends on the quiet caller at 120 s, not at the 240 s watchdog
 * (K7EK -> KG9NI, 7 Dec 2026 09:04Z). */
void test_car_callee_ends_when_the_callers_disconnect_is_lost(void)
{
    for (uint64_t seed = 1; seed <= 8; seed++) {
        sim_t *s = idle_session(seed, 10.0);
        uint8_t last[20] = "B2A-twenty-bytes-yy";
        static uint8_t rx[64];
        queue(s, sim_b(s), last, sizeof(last));
        for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(last); i++)
            sim_run_until_idle(s, 100);
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, sim_a(s), &disc);
        const car_t *car = sim_endpoint_session(sim_b(s))->car;
        for (int i = 0; i < 6000 && !car_caller_hung_up(car); i++)
            sim_run_until_idle(s, 10);
        TEST_ASSERT_TRUE_MESSAGE(car_caller_hung_up(car), "the callee never heard the M_END");
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
        sim_set_per(s, 1.0);
        uint64_t t0 = sim_clock_now();
        while (sim_clock_now() - t0 < 300000 && state(sim_b(s)) == ARQ_CONN_CONNECTED)
            sim_run_until_idle(s, 100);
        uint64_t took = sim_clock_now() - t0;
        TEST_ASSERT_TRUE_MESSAGE(took >= 100000 && took <= 125000,
                                 "not the quiet caller's 120 s");
        sim_run_until_idle(s, 60000);
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
        TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
        sim_destroy(s);
    }
}

/* #736: a receiver deaf to the sender's control, after its "done" ack.  A
 * starts 321 bytes at -5 dB (B polls MFSK2K), then drops to -8 dB, so
 * B decodes A's last MFSK2K round below the control mode and acks naming
 * nothing (s_idle_rung).  On air (K7EK to VE4KLM, 2026-12-04 23:09Z) B's
 * decoder stayed on MFSK2K and heard none of A's MFSK polls until its 90 s
 * fallback.  Now B listens at the floor, and A, on that ack, sends its next
 * round there.  reply: B answers 1 s after the ack (A's poll for it comes on
 * the floor); else A writes another message 28 s after it (its next round,
 * unasked).  *floor: both ends at the floor after the ack.  Returns the ms
 * from the write to delivery (UINT64_MAX: not in 300 s), 0 if the path was
 * not reached (B's ack not from deaf, or its decoder already at the floor). */
static uint64_t deaf_ack_case(uint64_t seed, bool reply, bool losses, bool *floor)
{
    static uint8_t first[321], second[47], rx[512];
    fill(first, sizeof(first), 5);
    fill(second, sizeof(second), 11);
    sim_t *s = make_sim(seed, 0.03);
    sim_set_snr_asym(s, -5.0, 10.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    const car_t *ca = sim_endpoint_session(sim_a(s))->car, *cb = sim_endpoint_session(sim_b(s))->car;
    queue(s, sim_a(s), first, sizeof(first));
    /* With gap pieces counted, waiting for the whole message changes
     * the channel only after the last round has already been keyed. */
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(first) / 2; i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(1, cb->rx_level);
    sim_set_snr_asym(s, -8.0, 7.0);
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(first); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_size_t(sizeof(first), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
    TEST_ASSERT_EQUAL_MEMORY(first, rx, sizeof(first));
    /* B's ack: a keydown asking for nothing, from deaf, bound above the floor */
    bool acked = false, keyed = false, above = false;
    for (int i = 0; i < 12000 && !acked; i++) {
        int rx_before = cb->rx_level;
        sim_run_until_idle(s, 10);
        bool k = sim_keyed(s, sim_b(s));
        if (k && !keyed && !cb->master && cb->ctl_deaf && cb->poll_n <= 0) { acked = true; above = rx_before > 0; }
        keyed = k;
    }
    if (!acked || !above) { sim_destroy(s); return 0; }
    for (int i = 0; i < 300 && sim_keyed(s, sim_b(s)); i++) sim_run_until_idle(s, 10);   /* the ack ends */
    sim_run_until_idle(s, 1000);                                                          /* A has it */
    *floor = cb->rx_level == 0 && ca->tx_level == 0;
    /* Keep the SNR cliff in both runs. Isolate the fallback bound
     * from an independent erasure of the following message. */
    if (!losses) sim_set_per(s, 0.0);
    sim_endpoint_t *from = reply ? sim_b(s) : sim_a(s), *to = reply ? sim_a(s) : sim_b(s);
    if (!reply) sim_run_until_idle(s, 27000);
    size_t base = sim_endpoint_delivered(to, rx, sizeof(rx));
    uint64_t t0 = sim_clock_now();
    queue(s, from, second, sizeof(second));
    for (int i = 0; i < 3000 && sim_endpoint_delivered(to, rx, sizeof(rx)) < base + sizeof(second); i++)
        sim_run_until_idle(s, 100);
    uint64_t took = sim_endpoint_delivered(to, rx, sizeof(rx)) >= base + sizeof(second) ? sim_clock_now() - t0 : UINT64_MAX;
    if (took != UINT64_MAX)
        TEST_ASSERT_EQUAL_MEMORY(second, rx + base, sizeof(second));   /* rx: the last read */
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    return took;
}

/* Both ends at the floor after the ack, and the next message there within
 * half the 90 s fallback: B's reply (before #736: its fallback, 107 s in the
 * sim, and on air BPQ32 aborted first), or A's next message (S's half
 * alone: 49-65 s, A's round going on MFSK2K, where B no longer listened,
 * then its REQ and a floor round). */
static void deaf_ack_bounded(bool reply, bool losses)
{
    int reached = 0;
    for (uint64_t seed = 1; seed <= 8; seed++) {
        bool floor = false;
        uint64_t took = deaf_ack_case(seed, reply, losses, &floor);
        if (!took) continue;
        reached++;
        char msg[96];
        snprintf(msg, sizeof msg, "seed %llu: %s took %llu ms", (unsigned long long)seed,
                 reply ? "the reply" : "the next message", (unsigned long long)took);
        TEST_ASSERT_TRUE_MESSAGE(floor, "after a deaf receiver's ack, both ends at the floor");
        /* With 3% loss seed 8 loses the first floor transmission.
         * Even with the retry, finish within a minute, before fallback. */
        TEST_ASSERT_TRUE_MESSAGE(took <= (losses ? 60000 : 45000), msg);
    }
    TEST_ASSERT_TRUE_MESSAGE(reached >= 4, "the deaf ack path reached in under half the seeds");
}

void test_car_deaf_ack_then_reply_at_the_floor(void)        { deaf_ack_bounded(true, false); }
void test_car_deaf_ack_then_next_message_at_the_floor(void) { deaf_ack_bounded(false, false); }
void test_car_deaf_ack_with_followup_loss(void)
{
    deaf_ack_bounded(true, true);
    deaf_ack_bounded(false, true);
}

/* #392: the Winlink tail.  The RMS (callee) hangs up as its FQ is on the
 * air, and the client's slow app answers the FQ only after its own ack has
 * gone.  Both ends leave the session cleanly, and the RMS's application gets
 * nothing after it hung up (host_released): the client's late bytes are
 * dropped, so no drain could have carried them (#398). */
void test_car_winlink_tail_ends_cleanly(void)
{
    sim_t *s = idle_session(2, 10.0);
    uint8_t ff[40], fq[8], ack[4];
    memset(ff, 'F', sizeof(ff)); memset(fq, 'Q', sizeof(fq)); memset(ack, 'A', sizeof(ack));
    static uint8_t rx[256];

    queue(s, sim_a(s), ff, sizeof(ff));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(ff); i++)
        sim_run_until_idle(s, 100);

    queue(s, sim_b(s), fq, sizeof(fq));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(fq); i++)
        sim_run_until_idle(s, 100);

    /* The RMS hangs up, then the client's slow app sends its final byte. */
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    for (int i = 0; i < 20; i++) sim_run_until_idle(s, 100);   /* ~2 s: the FQ ack goes first */
    queue(s, sim_a(s), ack, sizeof(ack));

    sim_run_until_idle(s, 60000);

    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_a(s)));
    TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_b(s)));
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    TEST_ASSERT_EQUAL_size_t(sizeof(ff), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
    sim_destroy(s);
}

/* The callee's application hangs up right after the caller's last word,
 * with its own last reply not yet acknowledged: below the inline poll its
 * DISCONNECT then waited for a poll to acknowledge the reply and another to
 * give it a slot.  Its answer says it has hung up (M_END), and the caller,
 * holding everything, ends the session itself: the caller is the one that
 * keys the DISCONNECT. */
void test_car_callee_hangup_is_ended_by_the_caller(void)
{
    sim_t *s = make_sim(1, 0.0);
    sim_set_rx_snr(s, -5.0f);
    sim_set_snr(s, -5.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    uint8_t ff[40], fq[16], fb[8];
    memset(ff, 'F', sizeof(ff)); memset(fq, 'Q', sizeof(fq)); memset(fb, 'B', sizeof(fb));
    static uint8_t rx[256];
    queue(s, sim_a(s), ff, sizeof(ff));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(ff); i++)
        sim_run_until_idle(s, 100);
    queue(s, sim_b(s), fq, sizeof(fq));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(fq); i++)
        sim_run_until_idle(s, 100);
    queue(s, sim_a(s), fb, sizeof(fb));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(ff) + sizeof(fb); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_size_t(sizeof(ff) + sizeof(fb), sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_CONNECTED, state(sim_b(s)), "the reply was acknowledged already");
    bool caller_ended = false;
    for (int i = 0; i < 3000 && (state(sim_a(s)) != ARQ_CONN_DISCONNECTED ||
                                 state(sim_b(s)) == ARQ_CONN_CONNECTED); i++) {
        sim_run_until_idle(s, 100);
        if (state(sim_a(s)) == ARQ_CONN_DISCONNECTING) caller_ended = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(caller_ended, "the callee's DISCONNECT, not the caller's, ended the session");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, state(sim_b(s)));
    TEST_ASSERT_EQUAL_size_t(sizeof(fq), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
}

/* The callee writes its last word and hangs up at once (the Fyne client's
 * reply, then DISCONNECT): the caller must not end on the callee's M_END
 * before it holds that word, or the word is dropped (on air, 2026-10-18). */
void test_car_callee_last_word_then_hangup(void)
{
    sim_t *s = make_sim(1, 0.0);
    sim_set_rx_snr(s, -5.0f);
    sim_set_snr(s, -5.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    uint8_t ff[40], fq[16];
    memset(ff, 'F', sizeof(ff)); memset(fq, 'Q', sizeof(fq));
    static uint8_t rx[256];
    queue(s, sim_a(s), ff, sizeof(ff));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(ff); i++)
        sim_run_until_idle(s, 100);
    queue(s, sim_b(s), fq, sizeof(fq));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    for (int i = 0; i < 3000 && (state(sim_a(s)) != ARQ_CONN_DISCONNECTED ||
                                 state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_size_t_MESSAGE(sizeof(fq), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)),
                                     "the callee's last word reached the caller");
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
}

/* The callee says its application has hung up (M_END) with its last word
 * still to send, and then the channel dies (on air, N3JXB -> KG9NI-1, 1.9.22:
 * the M_END at 14:36:03, nothing decoded after it).  The caller used to poll
 * for that word until the 240 s lost-peer watchdog; it ends the session once
 * the callee has been silent as long as the callee's own drain, at most
 * 120 s. */
void test_car_callee_hangup_then_silence_ends_early(void)
{
    sim_t *s = make_sim(1, 0.0);
    sim_set_snr(s, 5.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    static uint8_t word[3000];
    fill(word, sizeof(word), 5);
    static uint8_t rx[4096];
    /* As on air: the callee hangs up with its last word queued, and its
     * poll acknowledging the caller's last bytes says so. */
    queue(s, sim_b(s), word, sizeof(word));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    uint8_t mine[5] = { 'b', 'y', 'e', '\r', '\n' };
    queue(s, sim_a(s), mine, sizeof(mine));

    arq_session_t *a = sim_endpoint_session(sim_a(s));
    for (int i = 0; i < 6000 && state(sim_a(s)) == ARQ_CONN_CONNECTED && !car_peer_ending(a->car); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_TRUE_MESSAGE(car_peer_ending(a->car), "the caller heard the callee's M_END");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_TRUE_MESSAGE(sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(word),
                             "the callee's last word is still on its way");

    sim_set_per(s, 1.0);                          /* the channel dies */
    uint64_t last_rx = a->car_last_rx_ms;
    bool sent_disconnect = false;
    uint64_t left_at = 0;                         /* when the caller left CONNECTED */
    for (int i = 0; i < 3000 && state(sim_a(s)) != ARQ_CONN_DISCONNECTED; i++) {
        sim_run_until_idle(s, 100);
        if (!left_at && state(sim_a(s)) != ARQ_CONN_CONNECTED) left_at = sim_clock_now();
        if (state(sim_a(s)) == ARQ_CONN_DISCONNECTING) sent_disconnect = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(sent_disconnect, "the caller told the callee");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL_UINT64(0, left_at);
    uint64_t gone_ms = left_at - last_rx;
    char msg[96];
    snprintf(msg, sizeof(msg), "the caller ended %llu ms after the callee went quiet",
             (unsigned long long)gone_ms);
    /* The wait (the callee's own drain: the drain timeout or the budget,
     * whichever is longer, at most 120 s), and a keydown of slack: the
     * watchdog's 240 s is well past it. */
    uint64_t wait = (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000;
    if (car_drain_budget_ms(a->car) > wait) wait = car_drain_budget_ms(a->car);
    if (wait > 120000) wait = 120000;
    TEST_ASSERT_TRUE_MESSAGE(gone_ms <= wait + 20000, msg);
    sim_destroy(s);
}

/* The callee hangs up with its last word still to send, and then stops
 * hearing the caller: on air (K7EK -> VE4KLM, 5 Dec 2026, 15:11Z) K7EK got
 * the word, but VE4KLM decoded neither its ACK nor its DISCONNECT, and K7EK
 * left at 15:13:57.  VE4KLM drained to the budget (149 s), keyed its
 * DISCONNECT in a slot, and then waited the whole end wait (180 s) for a
 * caller silent since 10:13:08 local: its host heard DISCONNECTED 5.5 min
 * after its own DISCONNECT.  A caller silent for ARQ_CAR_PEER_QUIET_MS is
 * gone, in the teardown as in the drain: the callee ends there. */
/* arq_fsm.c's ARQ_CAR_PEER_QUIET_MS: a peer silent this long is gone */
#define PEER_QUIET_MS 120000
void test_car_callee_teardown_ends_on_a_quiet_caller(void)
{
    sim_t *s = make_sim(1, 0.0);
    sim_set_snr(s, 5.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    /* more than the drain can deliver: it runs to its deadline */
    static uint8_t word[60000];
    fill(word, sizeof(word), 7);
    queue(s, sim_b(s), word, sizeof(word));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);

    /* As on air, the callee hears the caller until 53 s before its drain
     * gives up: not quiet then, so its teardown waits for slots. */
    arq_session_t *b = sim_endpoint_session(sim_b(s));
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, b->teardown);
    uint64_t kill_at = b->teardown_deadline_ms - 53000;
    for (int i = 0; i < 6000 && sim_clock_now() < kill_at; i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_TD_DRAINING, b->teardown, "the callee still drains");
    sim_set_snr_asym(s, -40.0, 5.0);              /* the callee stops hearing the caller */

    bool tore_down = false;
    uint64_t left_at = 0, last_rx = 0, td_at = 0;
    for (int i = 0; i < 9000 && !left_at; i++) {
        sim_run_until_idle(s, 100);
        last_rx = b->car_last_rx_ms;
        if (state(sim_b(s)) == ARQ_CONN_DISCONNECTING && !tore_down) {
            tore_down = true;
            td_at = sim_clock_now();
        }
        if (tore_down && state(sim_b(s)) != ARQ_CONN_DISCONNECTING) left_at = sim_clock_now();
    }
    TEST_ASSERT_TRUE_MESSAGE(tore_down, "the callee tore down");
    TEST_ASSERT_NOT_EQUAL_UINT64(0, left_at);
    char msg[160];
    snprintf(msg, sizeof(msg), "the teardown began %llu ms and the callee left %llu ms after it last heard the caller",
             (unsigned long long)(td_at - last_rx), (unsigned long long)(left_at - last_rx));
    /* the teardown is the non-quiet one, as on air */
    TEST_ASSERT_TRUE_MESSAGE(td_at - last_rx < PEER_QUIET_MS, msg);
    /* The quiet rule's 120 s and a keydown of slack; the end wait's 180 s
     * from the teardown's start is well past it. */
    TEST_ASSERT_TRUE_MESSAGE(left_at - last_rx <= PEER_QUIET_MS + 20000, msg);
    sim_destroy(s);
}

/* The ACCEPT got through, but not a single request before both silence
 * fallbacks. The callee still has a session seed but no carousel yet. */
static void lost_opening(int bw_hz, int short_mode, int floor)
{
    int saved = arq_conn.bw;
    arq_conn.bw = arq_test_session_bw_hz = bw_hz;
    sim_t *s = make_sim(912, 0.0);
    arq_session_t *a = sim_endpoint_session(sim_a(s));
    arq_session_t *b = sim_endpoint_session(sim_b(s));
    if (short_mode) {
        /* A first CALL on MFSK starts on the floor already. Lose only
         * the DATAC16 answer so a short repeat keeps the higher grant. */
        arq_protocol_set_short_connect(true);
        sim_set_return_mode_per(s, FREEDV_MODE_DATAC16, 1.0);
    }
    connect_ab(s);
    /* Loss is decided at scheduling time. Let B start the ACCEPT. */
    for (int i = 0; i < 1200 && !sim_keyed(s, sim_b(s)); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_TRUE(sim_keyed(s, sim_b(s)));
    int opening = b->car_rx_level;
    TEST_ASSERT_GREATER_THAN(0, opening);
    if (short_mode) {
        TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, b->call_rx_mode);
        if (short_mode == MERCURY_MODE_MFSK_SC && floor == MERCURY_MODE_MFSK_N32)
            sim_set_rx_snr(s, ARQ_SC_DEEP_FLOOR_DB);
        for (int i = 0; i < 1200 && b->call_rx_mode != short_mode; i++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_EQUAL_INT(short_mode, b->call_rx_mode);
        sim_set_rx_snr(s, 12.0f);
        for (int i = 0; i < 1200 && !sim_keyed(s, sim_b(s)); i++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_TRUE(sim_keyed(s, sim_b(s)));
        sim_set_return_mode_per(s, FREEDV_MODE_DATAC16, 0.0);
    }
    sim_set_per(s, 1.0);
    for (int i = 0; i < 1200 && state(sim_a(s)) != ARQ_CONN_CONNECTED; i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    if (short_mode) TEST_ASSERT_EQUAL_INT(short_mode, a->call_rx_mode);
    TEST_ASSERT_EQUAL_INT(opening, a->car_tx_level);
    TEST_ASSERT_EQUAL_INT(floor, a->floor_mode);
    TEST_ASSERT_EQUAL_INT(floor, b->floor_mode);
    uint8_t msg[30];
    fill(msg, sizeof(msg), 17);
    queue(s, sim_a(s), msg, sizeof(msg));
    sim_run_until_idle(s, 118000);
    TEST_ASSERT_FALSE(b->car_active);
    TEST_ASSERT_EQUAL_INT(floor, arq_fsm_accept_floor(b));
    TEST_ASSERT_EQUAL_INT(opening, b->car_rx_level);

    sim_set_per(s, 0.0);
    sim_run_until_idle(s, 120000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), msg, sizeof(msg), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(msg), got);
    TEST_ASSERT_GREATER_THAN(0, sim_mode_frames(s, floor));
    TEST_ASSERT_TRUE(b->car_active);
    TEST_ASSERT_EQUAL_INT(-1, arq_fsm_accept_floor(b));
    TEST_ASSERT_EQUAL_INT(car_piece_for_start(opening), b->car->piece);
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    arq_conn.bw = saved;
}

/* Lost control does not tell S which payload rung M is still using.
 * Check the first 30 bytes, not just entering CONNECTED on a frame
 * that the carousel then ignores. Times are from M's CONNECTED. */
static void delayed_first_write(int bw_hz, int silence_s, bool no_ctl,
                                int clear_s, int write_s, int by_s)
{
    int saved = arq_conn.bw;
    arq_conn.bw = arq_test_session_bw_hz = bw_hz;
    atomic_store(&arq_silence_fallback_s, silence_s);
    sim_t *s = make_sim(912, 0.0);
    connect_ab(s);
    for (int i = 0; i < 1200 && !sim_keyed(s, sim_b(s)); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_TRUE(sim_keyed(s, sim_b(s)));
    sim_set_per(s, 1.0);      /* ACCEPT already in flight */
    for (int i = 0; i < 1200 && state(sim_a(s)) != ARQ_CONN_CONNECTED; i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    int level = sim_endpoint_session(sim_b(s))->car_rx_level;
    TEST_ASSERT_GREATER_THAN(0, level);
    sim_run_until_idle(s, clear_s * 1000);
    sim_set_per(s, 0.0);
    if (no_ctl) {
        const sim_mode_per_t notch[] = { { FREEDV_MODE_DATAC16, 1.0 } };
        sim_set_mode_per(s, notch, 1, 12.0f);
    }
    sim_run_until_idle(s, (write_s - clear_s) * 1000);
    uint8_t msg[30];
    fill(msg, sizeof(msg), 17);
    queue(s, sim_a(s), msg, sizeof(msg));
    sim_run_until_idle(s, (by_s - write_s) * 1000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), msg, sizeof(msg), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(msg), got);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_EQUAL_INT(-1, arq_fsm_accept_floor(sim_endpoint_session(sim_b(s))));
    TEST_ASSERT_EQUAL_INT(car_piece_for_start(level), sim_endpoint_session(sim_b(s))->car->piece);
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    arq_conn.bw = saved;
    arq_test_session_bw_hz = ARQ_BANDWIDTH_FULL_HZ;
    atomic_store(&arq_silence_fallback_s, ARQ_SILENCE_FALLBACK_S_DEFAULT);
}

void test_car_keeps_opening_after_hold_with_datac16_lost(void)
{
    delayed_first_write(ARQ_BANDWIDTH_NARROW_HZ, 230, true, 0, 160, 190);
}

void test_car_keeps_round_in_flight_at_hold_release(void)
{
    delayed_first_write(ARQ_BANDWIDTH_FULL_HZ, 150, false, 78, 80, 95);
    delayed_first_write(ARQ_BANDWIDTH_NARROW_HZ, 150, false, 78, 80, 115);
}

void test_car_delivers_the_connecting_floor_round(void)
{
    delayed_first_write(ARQ_BANDWIDTH_FULL_HZ, 150, false, 160, 160, 190);
}

void test_car_recovers_lost_opening_on_floor(void)
{
    lost_opening(ARQ_BANDWIDTH_FULL_HZ, 0, MERCURY_MODE_MFSK);
    lost_opening(ARQ_BANDWIDTH_NARROW_HZ, 0, MERCURY_MODE_MFSK_N32);
}

void test_car_recovers_lost_opening_after_short_accept(void)
{
    lost_opening(ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK);
    lost_opening(ARQ_BANDWIDTH_NARROW_HZ, MERCURY_MODE_MFSK_N32_SC, MERCURY_MODE_MFSK_N32);
    lost_opening(ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32);
}

/* The callee's ACCEPTs never reach the caller: it falls back to LISTENING
 * still seeded, to catch the caller's first round in case the caller did
 * connect.  The caller never comes, and the seed must not outlive the wait:
 * a seeded station drops every plain frame, broadcast included. */
void test_car_accept_fallback_seed_expires(void)
{
    sim_t *s = make_sim(3, 0.0);
    connect_ab(s);
    for (int i = 0; i < 200 && state(sim_b(s)) != ARQ_CONN_ACCEPTING; i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, state(sim_b(s)));
    sim_set_per(s, 1.0);
    sim_run_until_idle(s, 900000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, state(sim_b(s)));
    TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_b(s)));
    sim_destroy(s);
}

/* DISCONNECT after the data: both ends leave the session, the seed is gone. */
void test_car_disconnect_after_transfer(void)
{
    static uint8_t blob[2048];
    fill(blob, sizeof(blob), 11);
    sim_t *s = make_sim(5, 0.0);
    sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
    connect_ab(s);
    sim_run_until_idle(s, 600000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    sim_run_until_idle(s, 300000);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_a(s)));
    TEST_ASSERT_EQUAL_UINT16(0, sim_endpoint_crc_seed(sim_b(s)));
    sim_destroy(s);
}

/* ABORT mid-transfer (#218): the session goes at once, without delivering
 * the rest first as DISCONNECT does -- and the peer is told, not left to
 * time out. */
void test_car_abort_skips_the_drain(void)
{
    static uint8_t blob[16384];
    fill(blob, sizeof(blob), 7);
    sim_t *s = make_sim(5, 0.0);
    sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
    connect_ab(s);
    sim_run_until_idle(s, 30000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_a(s), &ab);
    sim_run_until_idle(s, 60000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
    TEST_ASSERT_TRUE_MESSAGE(got < sizeof(blob), "ABORT drained the whole transfer first");
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_b(s)));
    sim_destroy(s);
}

/* Run until ep has left the session (neither CONNECTED nor DISCONNECTING),
 * at most ms; the virtual ms it took, counting its keydowns. */
static uint64_t ms_to_leave(sim_t *s, sim_endpoint_t *ep, uint64_t ms, int *keydowns)
{
    int n = 0;
    bool was = sim_keyed(s, ep);
    uint64_t t = 0;
    for (; t < ms; t += 100) {
        arq_conn_state_t st = state(ep);
        if (st != ARQ_CONN_CONNECTED && st != ARQ_CONN_DISCONNECTING) break;
        sim_run_until_idle(s, 100);
        bool k = sim_keyed(s, ep);
        if (k && !was) n++;
        was = k;
    }
    if (keydowns) *keydowns = n;
    return t;
}

/* ABORT to a peer that has gone quiet, but not yet for ARQ_CAR_PEER_QUIET_MS:
 * one DISCONNECT, and the station is free within a retry interval of it.  It
 * went through all three, 53 s, while the operator's next CONNECT waited (on
 * air, N3JXB -> KG9NI-1, 1.9.23: ABORT 80 s into the silence). */
void test_car_abort_quiet_peer_one_disconnect(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_set_per(s, 1.0);
    sim_run_until_idle(s, 80000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_a(s), &ab);
    int n;
    uint64_t t = ms_to_leave(s, sim_a(s), 120000, &n);
    char msg[96];
    snprintf(msg, sizeof msg, "%d DISCONNECTs, free after %llu ms", n, (unsigned long long)t);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, n, msg);
    TEST_ASSERT_TRUE_MESSAGE(t <= 30000, msg);
    sim_destroy(s);
}

/* ABORT during a DISCONNECT already retrying, as BPQ32 sends it 30 s after
 * its DISCONNECT and Pat after 60 s: our DISCONNECT is out, so it is not
 * sent again, and the session ends with the retry interval running.  It
 * carried on with every retry. */
void test_car_abort_during_teardown_ends_it(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_run_until_idle(s, 20000);
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    sim_set_per(s, 1.0);                    /* the DISCONNECT goes unanswered */
    /* until the first DISCONNECT has gone out and off the air */
    const arq_session_t *sa = sim_endpoint_session(sim_a(s));
    for (int i = 0; i < 1200 && !(sa->conn_state == ARQ_CONN_DISCONNECTING &&
                                  sa->teardown == ARQ_TD_SENT && !sa->tx_active); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_TD_SENT, sa->teardown);
    TEST_ASSERT_TRUE_MESSAGE(sa->tx_retries_left > 0, "no retries were left to cut");
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_a(s), &ab);
    int n;
    uint64_t t = ms_to_leave(s, sim_a(s), 120000, &n);
    char msg[96];
    snprintf(msg, sizeof msg, "%d more DISCONNECTs, free after %llu ms", n, (unsigned long long)t);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, n, msg);
    TEST_ASSERT_TRUE_MESSAGE(t <= 10000, msg);
    sim_destroy(s);
}

/* The callee hangs up, its DISCONNECT waiting for a slot of the caller's
 * that never comes (the caller hears nothing more), and then ABORTs, as a
 * BBS's BPQ32 does 30 s on: its DISCONNECT keys without the slot and it is
 * free within the 15 s before BPQ32's scan hops (abort_key_by), not at the
 * end of the callee's 180 s end wait, nor of the 30 s slot wait #514 had. */
void test_car_callee_abort_caps_the_slot_wait(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_run_until_idle(s, 20000);
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    for (int i = 0; i < 20000 && state(sim_b(s)) != ARQ_CONN_DISCONNECTING; i++)
        sim_run_until_idle(s, 10);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_TD_SENT, sim_endpoint_session(sim_b(s))->teardown);
    sim_set_per(s, 1.0);                    /* no slot of the caller's is heard now */
    sim_run_until_idle(s, 30000);           /* BPQ32: 30 s with no DISCONNECTED */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(sim_b(s)));
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_b(s), &ab);
    int n;
    uint64_t t = ms_to_leave(s, sim_b(s), 240000, &n);
    char msg[64];
    snprintf(msg, sizeof msg, "%d keydowns, free after %llu ms", n, (unsigned long long)t);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, n, msg);
    TEST_ASSERT_TRUE_MESSAGE(t <= 15000, msg);
    sim_destroy(s);
}

/* The callee's ABORTed DISCONNECT, timed as two copies (the link lost:
 * unretried_disconnect_copies) to be off the air a margin before BPQ32's
 * scan hop (abort_key_by), and held past that key-by time on a busy
 * channel: once the channel clears it goes out of turn as one copy, the
 * second no longer fitting.  The cut was measured against
 * teardown_deadline_ms, which each hold moves one ARQ_CHANNEL_DEFER_MS on,
 * so the hold never read as a step past it and both copies went: on air
 * (2026-12-16, Nilson PU2UIT-4 -> Artur PU2UIT-7, mercuryv2 c283ef4d) a
 * DISCONNECT held 14.5 s past its key-by was 6.8 s on the air. */
void test_car_callee_abort_held_past_key_by_sends_one_copy(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_run_until_idle(s, 20000);
    sim_endpoint_t *me = sim_b(s);
    const arq_session_t *ss = sim_endpoint_session(me);
    /* The caller gone, and a carrier on the callee's channel from now on. */
    sim_set_snr(s, 60.0);
    sim_set_per(s, 1.0);
    sim_force_carrier(s, 1, sim_clock_now());          /* the callee is index 1 */
    for (int i = 0; i < 6000 && !(state(me) == ARQ_CONN_DISCONNECTING && arq_td_lost(ss)); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(me));
    TEST_ASSERT_TRUE_MESSAGE(arq_td_lost(ss), "the callee's teardown is not the lost link's");
    TEST_ASSERT_FALSE_MESSAGE(arq_td_sent(ss), "the DISCONNECT went out over the carrier");
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, me, &ab);
    sim_run_until_idle(s, 10);
    uint64_t key_by = ss->abort_key_by_ms;
    TEST_ASSERT_TRUE_MESSAGE(key_by > sim_clock_now(), "no key-by time ahead of the ABORT");
    /* Held on the carrier two deferral steps past the key-by time, then the
     * carrier ends (the blind bound may hold it on a while yet). */
    sim_run_until_idle(s, key_by + 2 * ARQ_CHANNEL_DEFER_MS - sim_clock_now());
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(me));
    TEST_ASSERT_FALSE_MESSAGE(arq_td_sent(ss), "the DISCONNECT went out over the carrier");
    sim_force_carrier(s, 1, 0);
    uint64_t on_at = 0, off_at = 0;
    for (int i = 0; i < 2000 && !off_at; i++) {
        sim_run_until_idle(s, 10);
        bool k = sim_keyed(s, me) && arq_td_sent(ss);
        if (k && !on_at) on_at = sim_clock_now();
        if (!k && on_at) off_at = sim_clock_now();
    }
    TEST_ASSERT_TRUE_MESSAGE(on_at, "the DISCONNECT never went out once the channel cleared");
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(FREEDV_MODE_DATAC16);
    uint64_t one = tm ? (uint64_t)(tm->frame_duration_s * 1000.0f) : 3740;
    char msg[128];
    snprintf(msg, sizeof msg, "keyed %llu ms past the key-by, %llu ms on the air (one copy: %llu ms)",
             (unsigned long long)(on_at - key_by), (unsigned long long)(off_at - on_at),
             (unsigned long long)one);
    printf("  %s\n", msg);
    TEST_ASSERT_TRUE_MESSAGE(off_at - on_at < one + one / 2, msg);
    sim_destroy(s);
}


/* The callee ABORTs on a live link: one DISCONNECT, in its next slot, and
 * both ends leave the session. */
void test_car_callee_abort_one_disconnect(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_run_until_idle(s, 20000);
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_b(s), &ab);
    int n;
    uint64_t t = ms_to_leave(s, sim_b(s), 120000, &n);
    char msg[96];
    snprintf(msg, sizeof msg, "%d keydowns, free after %llu ms", n, (unsigned long long)t);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, n, msg);
    TEST_ASSERT_TRUE_MESSAGE(t <= 90000, msg);
    sim_run_until_idle(s, 60000);
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    sim_destroy(s);
}

/* ABORT just after the caller's DISCONNECT is out, on a good link, and a
 * CONNECT to the same peer at once: the caller waits out the retry interval
 * running, so its CALL comes after the peer's reply.  Ending at once, the
 * CALL keyed over that reply (both keyed 640 ms) to a peer still replying,
 * which takes no CALL: connected after 24.0 s, against 13.8 s. */
void test_car_abort_then_redial_keeps_clear_of_the_reply(void)
{
    sim_t *s = idle_session(9, 10.0);
    sim_run_until_idle(s, 20000);
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    const arq_session_t *sa = sim_endpoint_session(sim_a(s));
    for (int i = 0; i < 1200 && !(sa->conn_state == ARQ_CONN_DISCONNECTING &&
                                  sa->teardown == ARQ_TD_SENT && !sa->tx_active); i++)
        sim_run_until_idle(s, 10);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_TD_SENT, sa->teardown);
    arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_a(s), &ab);
    arq_event_t conn = { .id = ARQ_EV_APP_CONNECT };
    snprintf(conn.remote_call, CALLSIGN_MAX_SIZE, "%s", "B0BBB");
    sim_inject(s, sim_a(s), &conn);
    int both = 0;
    uint64_t t;
    for (t = 0; t < 120000 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                 state(sim_b(s)) == ARQ_CONN_CONNECTED); t += 10) {
        sim_run_until_idle(s, 10);
        if (sim_keyed(s, sim_a(s)) && sim_keyed(s, sim_b(s))) both++;
    }
    char msg[96];
    snprintf(msg, sizeof msg, "connected after %llu ms, both keyed %d ms", (unsigned long long)t, both * 10);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, both, msg);
    TEST_ASSERT_TRUE_MESSAGE(t <= 20000, msg);
    sim_destroy(s);
}

/* An ABORT on a link whose control mode reaches the other end only part of
 * the time, though its MFSK does (on air, KG9NI calling K7EK, 2026-11-11,
 * 16:15: KG9NI heard K7EK at -6 to -7 dB; K7EK's acknowledgement of the B2
 * "FQ" and both its DISCONNECTs were lost, and KG9NI sat out its 240 s
 * watchdog).  The aborting end's host ABORTs 30 s after B has the last of
 * A's data, as K7EK's did 37 s after the FQ.  callee_aborts: B (the callee)
 * ABORTs and the B-to-A direction is the lossy one, else A (the caller)
 * ABORTs and A-to-B is.  Returns how many of n peers were told (left
 * CONNECTED within 60 s of the ABORT). */
static int ctl_loss_abort_told_by(int n, uint64_t seed0, bool callee_aborts)
{
    static uint8_t blob[3000];
    fill(blob, sizeof(blob), 7);
    int told = 0;
    for (int k = 0; k < n; k++) {
        sim_t *s = make_sim(seed0 + (uint64_t)k, 0.0);
        if (callee_aborts) {
            sim_set_snr_asym(s, 5.0, -6.5);
            sim_set_return_mode_per(s, FREEDV_MODE_DATAC16, 0.4);
        } else {
            sim_set_snr_asym(s, -6.5, 5.0);
            sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 0.4);
        }
        connect_ab(s);
        for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                      state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
            sim_run_until_idle(s, 100);
        if (state(sim_a(s)) != ARQ_CONN_CONNECTED || state(sim_b(s)) != ARQ_CONN_CONNECTED) {
            sim_destroy(s);
            continue;
        }
        sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
        static uint8_t rx[4096];
        for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(blob); i++)
            sim_run_until_idle(s, 100);
        sim_run_until_idle(s, 30000);
        arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
        sim_endpoint_t *ender = callee_aborts ? sim_b(s) : sim_a(s);
        sim_endpoint_t *peer  = callee_aborts ? sim_a(s) : sim_b(s);
        sim_inject(s, ender, &ab);
        for (int i = 0; i < 600 && state(peer) == ARQ_CONN_CONNECTED; i++)
            sim_run_until_idle(s, 100);
        if (state(peer) != ARQ_CONN_CONNECTED) told++;
        sim_destroy(s);
    }
    return told;
}

static int ctl_loss_abort_told(int n, uint64_t seed0) { return ctl_loss_abort_told_by(n, seed0, true); }

/* Without CAR_DEAF_LOSS, 20 of 30.  A caller that misses two answers to its
 * asks in a row while it still hears the callee takes itself deaf to the
 * control mode for 60 s (carousel.c, ctl_deaf_on_asks), and the callee's
 * DISCONNECT goes on MFSK: 25.  The 5 left lost single answers, or an answer
 * to a round, then the one DISCONNECT on DATAC16.  That one DISCONNECT now
 * goes twice in its keydown to a caller that hears the control mode below
 * -3 dB (unretried_disconnect_copies): 28 (115 of 120 from seed 1000,
 * against 105).  The short control frame's hold in an idle session put
 * the DISCONNECT into the caller's idle poll: 27 (#629 review; 314 of 360
 * from seeds 300, 1000 and 5000); held only where the caller answers
 * (car_unsensed_round_ms), 341 of 360, as without it. */
void test_car_ctl_loss_callee_abort_tells_the_caller(void)
{
    int told = ctl_loss_abort_told(30, 300);
    char msg[64];
    snprintf(msg, sizeof msg, "%d of 30 callers told", told);
    TEST_ASSERT_TRUE_MESSAGE(told >= 28, msg);
}

/* The same with the caller ABORTing and its direction the lossy one (on air,
 * 2026-11-15 23:05: VE4KLM's JNOS reset the forward, and its one DISCONNECT
 * on DATAC16 to K7EK, which heard VE4KLM's DATAC16 at -3 to -9 dB, was lost;
 * K7EK sat out its 240 s watchdog).  With one DISCONNECT, 17 of 30 (72 of
 * 120 from seed 1000); with two (unretried_disconnect_copies), 21 (99). */
void test_car_ctl_loss_caller_abort_tells_the_callee(void)
{
    int told = ctl_loss_abort_told_by(30, 300, false);
    char msg[64];
    snprintf(msg, sizeof msg, "%d of 30 callees told", told);
    TEST_ASSERT_TRUE_MESSAGE(told >= 21, msg);
}

/* What became of an ABORT's one DISCONNECT, from the ABORT on. */
typedef struct {
    uint64_t own;       /* a keydown of ep's on the air at the ABORT ran on this long */
    bool     keyed;     /* the DISCONNECT went out */
    uint64_t at;        /* ...this long after the ABORT */
    uint64_t off;       /* ...and was off the air this long after the ABORT */
    uint64_t both;      /* ms it was on the air with the peer keyed too */
    uint64_t both_sensed;   /* ...of those, with a keydown of the peer's a
                             * decoder of ep's had held sync on */
    uint64_t both_unsensed; /* ...of those, with one it had not: nothing
                             * had told ep it was there */
    uint64_t both_decoded;  /* ...of all, with a keydown of the peer's ep had
                             * decoded a frame of before it keyed: the frame
                             * said whether more followed, and
                             * car_peer_keydown_until holds the key to the
                             * end of what it said (#815) */
    uint64_t both_untold;   /* ...of all, before the peer was told: past
                             * that, a keydown of its is its answer to the
                             * DISCONNECT, keyed over a second copy the
                             * peer no longer needs */
    uint64_t told;      /* the peer left CONNECTED this long after the ABORT; 0: not within ms */
    bool     cut;       /* ep left the session with its DISCONNECT still on the air */
} abort_fate_t;

static abort_fate_t abort_fate(sim_t *s, sim_endpoint_t *ep, sim_endpoint_t *peer, uint64_t ms)
{
    const arq_session_t *ss = sim_endpoint_session(ep);
    abort_fate_t f = { 0 };
    bool own = ss->tx_active && !arq_td_sent(ss);
    bool peer_was = false, peer_sensed = false, peer_decoded = false;
    uint64_t peer_since = 0;
    for (uint64_t t = 0; t < ms; t += 50) {
        /* sim_core omits TX_STARTED with carrier sensing off. Check the
         * medium itself: QUEUED alone is not evidence that we keyed. */
        bool sent = arq_td_sent(ss) && !own && sim_keyed(s, ep);
        if (own && !ss->tx_active) { own = false; f.own = t; }
        if (sent && !f.keyed) f.keyed = true;
        bool on = f.keyed && !f.off && sim_keyed(s, ep);
        if (on && !f.at) f.at = t;
        if (f.keyed && !f.off && !on && !own) f.off = t;
        /* A keydown of the peer's we sensed: a decoder of ours held sync on
         * it before we keyed.  Only that says anything of the rule; one we
         * did not sense, nothing of ours could have seen coming. */
        bool peer_now = sim_keyed(s, peer);
        if (peer_now && !peer_was) {
            peer_since = sim_clock_now();
            /* A keydown already on the air at the ABORT began before this
             * loop: only a lock still held now is a witness of it. */
            peer_sensed = t == 0 && ss->last_rx_sync_ms &&
                          sim_clock_now() - ss->last_rx_sync_ms < ARQ_CHANNEL_SYNC_HOLD_MS;
            peer_decoded = false;
        }
        if (!peer_now) peer_sensed = peer_decoded = false;
        /* A frame of that keydown decoded before we keyed.  One already on
         * the air at the ABORT: its start is not known here, so a frame of
         * it decoded before the loop is not counted (the class errs small). */
        if (peer_now && !sim_keyed(s, ep) && ss->car_last_rx_ms >= peer_since) peer_decoded = true;
        if (peer_now && !sim_keyed(s, ep) && ss->last_rx_sync_ms >= peer_since) peer_sensed = true;
        peer_was = peer_now;
        if (on && peer_now) {
            f.both += 50;
            if (peer_sensed) f.both_sensed += 50; else f.both_unsensed += 50;
            if (peer_decoded) f.both_decoded += 50;
            if (!f.told) f.both_untold += 50;
        }
        if (on && ss->conn_state != ARQ_CONN_DISCONNECTING) f.cut = true;
        if (!f.told && state(peer) != ARQ_CONN_CONNECTED) f.told = t ? t : 1;
        if (f.told && (f.off || !f.keyed) && state(ep) != ARQ_CONN_DISCONNECTING) break;
        sim_run_until_idle(s, 50);
    }
    return f;
}

/* The callee decodes a frame of a keydown of the caller's that says more of
 * it follows, and senses nothing of the rest: on air (2026-12-17, PU2UIT-7
 * -> PU2UIT-4, the floor at -8 dB) the first of two MFSK frames decoded, no
 * decoder held sync on the second, and the blind bound keyed the ABORT's
 * DISCONNECT 5.9 s into it -- wholly over the caller, which sat out its
 * watchdog (440 s).  The keydown's end, anchored from the frame
 * (car_peer_keydown_until), holds the key, and the slot after it carries
 * the DISCONNECT.  Without it, these ABORT moments put a 13.5 s floor
 * DISCONNECT 12.55, 12.55 and 12.75 s over the caller (carrier sense off:
 * as on air, nothing senses a floor keydown; 20 % of frames lost, so slots
 * go unanswered and the out-of-turn key is what ends it). */
void test_car_callee_abort_waits_out_a_keydown_it_decoded_a_frame_of(void)
{
    static uint8_t blob[20000];
    fill(blob, sizeof blob, 3);
    static const int ks[] = { 36, 37, 38 };
    for (size_t i = 0; i < sizeof ks / sizeof ks[0]; i++) {
        int k = ks[i];
        sim_t *s = make_sim(500 + k, 0.0);
        sim_set_snr(s, -8.0);
        connect_ab(s);
        for (int j = 0; j < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                      state(sim_b(s)) == ARQ_CONN_CONNECTED); j++)
            sim_run_until_idle(s, 100);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
        sim_set_carrier_sense(s, false, 0);
        queue(s, sim_a(s), blob, sizeof blob);
        sim_set_per(s, 0.2);
        sim_run_until_idle(s, 30000 + 1300 * (uint64_t)k);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
        arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
        sim_inject(s, sim_b(s), &ab);
        abort_fate_t f = abort_fate(s, sim_b(s), sim_a(s), 90000);
        char msg[160];
        snprintf(msg, sizeof msg, "case %d: DISCONNECT %s at %llu ms, %llu ms over the caller, told at %llu ms",
                 k, f.keyed ? "keyed" : "never keyed", (unsigned long long)f.at,
                 (unsigned long long)f.both, (unsigned long long)f.told);
        printf("  %s\n", msg);
        sim_destroy(s);
        TEST_ASSERT_TRUE_MESSAGE(f.keyed, msg);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, f.both, msg);
    }
}

/* A keydown of the caller's whose sync is missed whole (sim_set_sense_miss):
 * MFSK can report sync while a burst is arriving, but detection isn't
 * guaranteed -- on air (2026-12-17) neither of two MFSK floor frames raised
 * sync at the callee, the first decoded (#815 review).  Data flowing at the
 * floor's edge, 20 % of frames lost from the ABORT on so that slots go
 * unanswered, 40 ABORT moments a draw.  What the rules promise holds: no
 * DISCONNECT over a keydown a decoder of the callee's held sync on, or one
 * it decoded a frame of (car_peer_keydown_until; without it, 1 and 3 cases
 * over such a keydown).  One it neither sensed nor decoded anything of,
 * nothing of the callee's could have seen: counted before the caller was
 * told, against tripwires at twice what this measures (3 and 5 of 40;
 * sensing every keydown, 0), so that a change that only moves the sim's
 * timing does not trip them (#828 review).  The two asserts above are the
 * guarantee; these only flag a residual that grows. */
#define MISSED_UNSEEN_MAX_HALF 6
#define MISSED_UNSEEN_MAX_ALL  10
void test_car_callee_abort_missed_bursts_never_over_a_seen_keydown(void)
{
    static uint8_t blob[20000];
    fill(blob, sizeof blob, 3);
    static const double miss[] = { 0.5, 1.0 };
    static const int max_unseen[] = { MISSED_UNSEEN_MAX_HALF, MISSED_UNSEEN_MAX_ALL };
    for (size_t m = 0; m < sizeof miss / sizeof miss[0]; m++) {
        int unseen = 0, cases = 0;
        char last[200] = "";
        for (int k = 0; k < 40; k++) {
            sim_t *s = make_sim(500 + k, 0.0);
            sim_set_snr(s, -8.0);
            connect_ab(s);
            for (int j = 0; j < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                          state(sim_b(s)) == ARQ_CONN_CONNECTED); j++)
                sim_run_until_idle(s, 100);
            TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
            sim_set_sense_miss(s, miss[m], 9001 + (uint64_t)k);
            queue(s, sim_a(s), blob, sizeof blob);
            sim_set_per(s, 0.2);
            sim_run_until_idle(s, 30000 + 1300 * (uint64_t)k);
            TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
            arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
            sim_inject(s, sim_b(s), &ab);
            abort_fate_t f = abort_fate(s, sim_b(s), sim_a(s), 90000);
            sim_destroy(s);
            char msg[200];
            snprintf(msg, sizeof msg, "miss %.1f case %d: %llu ms over the caller before it was told "
                     "(%llu sensed, %llu decoded from)", miss[m], k, (unsigned long long)f.both_untold,
                     (unsigned long long)f.both_sensed, (unsigned long long)f.both_decoded);
            TEST_ASSERT_TRUE_MESSAGE(f.keyed, msg);
            TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, f.both_sensed, msg);
            TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, f.both_decoded, msg);
            cases++;
            if (f.both_untold) { unseen++; snprintf(last, sizeof last, "%s", msg); }
        }
        char msg[300];
        snprintf(msg, sizeof msg, "miss %.1f: %d of %d DISCONNECTs over a keydown nothing saw (tripwire at %d; "
                 "the last: %s)", miss[m], unseen, cases, max_unseen[m], last);
        printf("  %s\n", msg);
        TEST_ASSERT_LESS_OR_EQUAL_INT_MESSAGE(max_unseen[m], unseen, msg);
    }
}

/* The ABORT moments' spacing; the ABORT_SWEEP harness sets it. */
static uint64_t g_sweep_step_ms = 1700;


/* The tripwire on what the rule cannot promise: how many of a sweep's cases
 * had the DISCONNECT on the air with a keydown of the peer's nothing of ours
 * sensed.  No rule of ours can keep that at 0 -- the caller polls blind on
 * its own timer, and an ABORT past the bound keys at a moment that says
 * nothing of where the caller is in its cycle (#700 review: Rafael's
 * probe-scoring change moved one such keydown under the DISCONNECT, case 42
 * at 0 dB) -- so this is not a guarantee.  It is the measured count, today
 * 0 in every sweep here, pinned so that a change of timing or of the rule
 * that puts a DISCONNECT over an unsensed keydown says so: #662's own rule
 * (the stale lock, Mut_stalesync) puts it at 1 at 0 dB (case 31, 3.55 s
 * over the caller).  A change that moves it re-measures it and raises this
 * on purpose, with the reason, in its own PR.  The fix for the class is
 * caller re-polls a decoder can sense, not a bound here. */
#define ABORT_UNSENSED_CASES_MAX 0

/* BPQ32 takes the radio as it sends ABORT, and its scan's first hop comes
 * 15 s later (abort_key_by).  Both directions busy, BPQ32's timing:
 * DISCONNECT, then ABORT 30 s on with the drain still running, swept over
 * the moment of the hang-up as the slots move.  Whoever ABORTs, its one
 * DISCONNECT is never keyed over the peer (a half-duplex peer can't hear it,
 * and it is not retried), and a callee's that no slot carried in time goes
 * out of turn on a clear channel.  Asserted as the peer sees it: told, its
 * session left, and ours not left before the DISCONNECT is off the air.
 * "Over the peer" is split by what we could know: a keydown of the peer's a
 * decoder of ours had held sync on before we keyed -- which the rule must
 * never key over -- and one it had not, which no rule of ours can see coming:
 * the cases with any of that are counted, against ABORT_UNSENSED_CASES_MAX
 * (a measured tripwire, not a guarantee; #700 review).
 * Returns the worst time the peer was told in, from the ABORT, where no
 * keydown of ours was on the air at it (a keydown goes to the modem whole,
 * and the peer answers it before anything else can go); *untold counts the
 * peers never told within 60 s. */
static uint64_t abort_sweep(bool callee, int n, double snr_db, int *untold, int *cases)
{
    static uint8_t blob[6000];
    fill(blob, sizeof(blob), 5);
    uint64_t worst = 0;
    int unsensed = 0;
    char unsensed_msg[300] = "";
    *untold = *cases = 0;
    for (int k = 0; k < n; k++) {
        sim_t *s = idle_session(31 + k, snr_db);
        sim_endpoint_t *me = callee ? sim_b(s) : sim_a(s);
        sim_endpoint_t *peer = callee ? sim_a(s) : sim_b(s);
        sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
        sim_endpoint_queue_tx(sim_b(s), blob, sizeof(blob));
        sim_run_until_idle(s, 8000 + g_sweep_step_ms * (uint64_t)k);
        if (state(me) != ARQ_CONN_CONNECTED) { sim_destroy(s); continue; }
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, me, &disc);
        sim_run_until_idle(s, 30000);        /* BPQ32: 30 s with no DISCONNECTED */
        if ((state(me) != ARQ_CONN_CONNECTED && state(me) != ARQ_CONN_DISCONNECTING) ||
            arq_td_sent(sim_endpoint_session(me))) {
            sim_destroy(s);                  /* done, or its DISCONNECT already out */
            continue;
        }
        arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
        sim_inject(s, me, &ab);
        abort_fate_t f = abort_fate(s, me, peer, 60000);
        (*cases)++;
        char msg[300];
        snprintf(msg, sizeof msg, "%s case %d: DISCONNECT %s at %llu ms%s, %llu ms over the peer "
                 "(%llu sensed, %llu not, %llu decoded from), peer told at %llu ms (our keydown ran %llu ms on)",
                 callee ? "callee" : "caller", k,
                 f.keyed ? "off the air" : "never keyed", (unsigned long long)f.off,
                 f.cut ? " (session left before it)" : "", (unsigned long long)f.both,
                 (unsigned long long)f.both_sensed, (unsigned long long)f.both_unsensed,
                 (unsigned long long)f.both_decoded, (unsigned long long)f.told, (unsigned long long)f.own);
        sim_destroy(s);
        if (getenv("ABORT_SWEEP")) {         /* the harness: report, don't assert */
            printf("SW %.0f dB %s\n", snr_db, msg);
            if (!f.told) (*untold)++;
            continue;
        }
        /* What the rule promises: never over a keydown of the peer's we
         * sensed.  One we did not -- the peer polling blind on its own timer,
         * an ABORT that comes after the bound has expired -- nothing of ours
         * could have seen coming: counted apart, against the measured
         * tripwire below. */
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, f.both_sensed, msg);
        /* ...nor over one it decoded a frame of: the frame said what more
         * of it follows, sensed or not (#815). */
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, f.both_decoded, msg);
        if (f.both_unsensed) {
            unsensed++;
            printf("  unsensed overlap: %s\n", msg);
            snprintf(unsensed_msg, sizeof unsensed_msg, "%s", msg);
        }
        TEST_ASSERT_FALSE_MESSAGE(f.cut, msg);
        if (!f.told) { (*untold)++; printf("  %s\n", msg); continue; }
        if (!f.own && f.told > worst) worst = f.told;
    }
    if (!getenv("ABORT_SWEEP")) {
        char msg[320];
        snprintf(msg, sizeof msg, "%s sweep at %.1f dB: %d cases over an unsensed keydown "
                 "(tripwire at %d; the last: %s)", callee ? "callee" : "caller", snr_db,
                 unsensed, ABORT_UNSENSED_CASES_MAX, unsensed_msg);
        TEST_ASSERT_LESS_OR_EQUAL_INT_MESSAGE(ABORT_UNSENSED_CASES_MAX, unsensed, msg);
    }
    return worst;
}

/* The caller's DISCONNECT keeps clear of the callee's slots, ABORT or not:
 * keyed before them, it landed on the callee's keydown and told nobody (#531
 * review: 7 of 12 never told, 6 of them told at 21-28 s on mercuryv2).  Nor
 * does the channel deferral's cap key it over a keydown we hear: on
 * mercuryv2 it did, 10 s into a 19.5 s round (case 11), and that peer was
 * never told.  Every peer is told, none of it over the peer. */
void test_car_abort_disconnect_before_the_hop(void)
{
    int untold, cases;
    abort_sweep(false, 12, 6.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
}

/* The callee: its DISCONNECT goes in its next slot, or out of turn on a
 * clear channel by the key-by time, so the caller is told before the hop.
 * On mercuryv2 two callees (cases 8, 9) never keyed it, their slot wait over
 * first, and case 1 was told at 15.3 s. */
void test_car_callee_abort_disconnect_before_the_hop(void)
{
    int untold, cases;
    uint64_t worst = abort_sweep(true, 12, 6.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
    TEST_ASSERT_TRUE(worst <= 15000);
}

/* The callee, over the full sweep (60 ABORT moments): every caller is told.
 * Where the caller's round holds the channel past the scan's first hop, the
 * DISCONNECT goes out once it ends, up to the caller's longest keydown (30 s)
 * after the holds start.  Bounded at 30 s from the ABORT, 9 callees gave up
 * while a round begun after their own keydown was still on the air. */
void test_car_callee_abort_tells_the_caller_whole_sweep(void)
{
    int untold, cases;
    abort_sweep(true, 60, 6.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
}

/* ...and at -1 dB, where the caller's rounds go on PSK3: its decoder finds a
 * frame only once it has ended and reports no sync, so nothing senses the
 * round.  The callee took the channel for clear once its reply window was
 * over, and keyed its DISCONNECT 2.8 s into the caller's round (case 20,
 * #628 review); it waits out the round its last poll asked for. */
void test_car_callee_abort_keeps_off_a_psk_round(void)
{
    int untold, cases;
    abort_sweep(true, 60, -1.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
}

/* The give-up, pinned: after the callee's ABORT, the channel never comes
 * clear and the caller is gone -- the callee senses a carrier from the ABORT
 * on (a third station, or the busy detector's verdict) and no poll of the
 * caller's ever comes.  The out-of-turn DISCONNECT then waits for a clear
 * channel that never arrives, and the hold's give-up must bound the wait:
 * two keydowns of the peer's counted in defers (132 steps of
 * ARQ_CHANNEL_DEFER_MS), then it ends the session without keying (the
 * DISCONNECT never goes over a channel that is not clear; the caller is not
 * told and its watchdog ends it).  The step was once
 * lost (`defer_count >=` without the `++`), and a caller that still polls
 * hides it -- the slot after the poll carries the DISCONNECT -- so this
 * runs with the caller gone.  Without the step the callee sat in
 * DISCONNECTING past 600 s; with it, the worst of the held cases left at 94 s.
 *
 * Over several ABORT moments, not one (#700 review): a slot of the caller's
 * can still carry the DISCONNECT soon after the ABORT -- a keydown of its on
 * the air then, whose end the callee knows -- and with another round size
 * that is what one moment did.  A case that keyed before 20 s is that slot's,
 * and is skipped.  A case still held 20 s after the ABORT is the give-up's:
 * the bound counts from the callee's own keydown's end and cannot have
 * cleared by then, and the forced carrier keeps the out-of-turn key out, so
 * nothing but the give-up ends it -- and it must end it without keying: a
 * held case that keys later keyed over the carrier, and fails (#700
 * review: it was skipped). */
void test_car_abort_gives_up_on_a_busy_channel_with_the_caller_gone(void)
{
    static uint8_t blob[6000];
    fill(blob, sizeof(blob), 5);
    /* The horizon: the callee is counted as never leaving at its end, and
     * the message then says the horizon, not a 0 ms it never reached. */
    const uint64_t horizon = 300000;
    int held = 0;
    for (int k = 0; k < 12; k++) {
        sim_t *s = idle_session(31 + (uint64_t)k, 6.0);
        sim_endpoint_t *me = sim_b(s);
        sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
        sim_endpoint_queue_tx(sim_b(s), blob, sizeof(blob));
        sim_run_until_idle(s, 8000 + 1700 * (uint64_t)k);
        if (state(me) != ARQ_CONN_CONNECTED) { sim_destroy(s); continue; }
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, me, &disc);
        sim_run_until_idle(s, 30000);        /* BPQ32: 30 s with no DISCONNECTED */
        const arq_session_t *ss = sim_endpoint_session(me);
        if ((state(me) != ARQ_CONN_CONNECTED && state(me) != ARQ_CONN_DISCONNECTING) ||
            arq_td_sent(ss)) {
            sim_destroy(s);                  /* gone, or its DISCONNECT already out */
            continue;
        }
        arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
        sim_inject(s, me, &ab);

        /* The caller is gone (every frame lost: PER 1 at an SNR every mode
         * is above -- below a mode's cliff the sim still delivers one frame
         * in ten, SIM_CLIFF_PER, and at -40 dB a re-ask of the caller's got
         * through at +87 s and the slot after it carried the DISCONNECT)
         * and the channel never comes clear: a carrier the callee senses,
         * from the ABORT on, in the test's own field -- a keydown of the
         * caller's cannot overwrite it (#700 review: tx_sense_from/tx_end_ms
         * could). */
        sim_set_snr(s, 60.0);
        sim_set_per(s, 1.0);
        sim_force_carrier(s, 1, sim_clock_now());    /* the callee is index 1 */

        uint64_t t0 = sim_clock_now();
        int left = 0, held_20 = 0;
        uint64_t left_at = 0, keyed_at = 0;
        for (uint64_t t = 0; t < horizon && !left; t += 50) {
            sim_run_until_idle(s, 50);
            /* Keyed = the held DISCONNECT itself went on the air (abort_fate's
             * sense): the callee's own keydown may still be up at the ABORT,
             * and that is not the DISCONNECT. */
            if (!keyed_at && arq_td_sent(ss) && sim_keyed(s, me))
                keyed_at = sim_clock_now() - t0;
            if (state(me) != ARQ_CONN_DISCONNECTING) { left = 1; left_at = sim_clock_now() - t0; }
            else if (!keyed_at && sim_clock_now() - t0 >= 20000) held_20 = 1;
        }
        /* Keyed before 20 s: a slot owed from a caller keydown that was on
         * the air at the ABORT carried it; that case is not the give-up's. */
        if (!held_20) { sim_destroy(s); continue; }
        held++;
        int defer = ss->defer_count;
        char msg[200];
        snprintf(msg, sizeof msg, "case %d: the callee %s within %llu ms of the ABORT "
                 "on a busy channel", k, left ? "left DISCONNECTING" : "never left DISCONNECTING",
                 (unsigned long long)(left ? left_at : horizon));
        printf("  give-up, case %d: %s at +%llu ms, defer_count %d\n", k,
               left ? "left" : "never left", (unsigned long long)(left ? left_at : horizon), defer);
        sim_destroy(s);
        TEST_ASSERT_TRUE_MESSAGE(left, msg);
        /* Held at 20 s with nothing to carry it but the out-of-turn key, on a
         * channel never clear: a DISCONNECT keyed after that went over the
         * carrier. */
        snprintf(msg, sizeof msg, "case %d: held 20 s, then keyed the DISCONNECT at +%llu ms "
                 "over a busy channel", k, (unsigned long long)keyed_at);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0, keyed_at, msg);
        /* The give-up bound: 132 steps of 500 ms is 66 s of defers; the steps
         * are scheduled events, and the measured leave is 76-94 s (cases 2-11).  A bound
         * at 150 s fails the missing step (600 s and starved) and does not
         * flake. */
        TEST_ASSERT_LESS_OR_EQUAL_UINT64_MESSAGE(150000, left_at, msg);
    }
    char msg[96];
    snprintf(msg, sizeof msg, "no ABORT moment left the callee held 20 s after it "
             "(%d of 12 were)", held);
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(0, held, msg);
}

/* ...and the caller the same: its poll asked the callee for a PSK3 round,
 * which nothing senses, and its DISCONNECT keyed 2350 and 650 ms into it
 * (cases 12 and 13, -1 dB, #628 review). */
void test_car_caller_abort_keeps_off_a_psk_round(void)
{
    int untold, cases;
    abort_sweep(false, 60, -1.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
}

/* ...and the floor, where the caller keys on its own timer, unasked, and
 * nothing senses it: the callee's decoder locked the caller's round before
 * the ABORT, the lock went stale (ARQ_CHANNEL_SYNC_HOLD_MS), and the
 * DISCONNECT keyed 3.55 s into the caller's next round (case 31 of 60,
 * #662).  The out-of-turn key now waits the blind bound out: one keydown
 * of the peer's past the last activity, and nothing sensed or scheduled
 * in between. */
void test_car_callee_abort_keeps_off_an_unsensed_round(void)
{
    int untold, cases;
    abort_sweep(true, 60, 0.0, &untold, &cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
    TEST_ASSERT_EQUAL_INT(0, untold);
}

/* 11 SNRs, -2 to +15 dB, BPQ32 timing.
 * Not a pin on a single worst tell-time (the caller's polls at some of
 * these SNRs ride PSK3 and raise no sync, so the blind bound decides and
 * the worst moves with the seed): a pin that every caller is told and none
 * is keyed over, at every SNR. */
void test_car_callee_abort_sweep_clean_at_every_snr(void)
{
    static const double db[] = { -2.0, -1.0, 0.0, 1.0, 2.0, 3.0, 6.0, 9.0, 10.0, 12.0, 15.0 };
    for (size_t i = 0; i < sizeof db / sizeof db[0]; i++) {
        int untold, cases;
        uint64_t worst = abort_sweep(true, 60, db[i], &untold, &cases);
        TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, untold, "a caller was never told");
        printf("  sweep %+5.1f dB: %d cases, worst tell %llu ms\n",
               db[i], cases, (unsigned long long)worst);
    }
}

/* ...and over the short control frame's SNRs: a caller that hears the
 * callee well opens its keydown with it, and it raises no sync either, so
 * nothing senses the keydown until its round.  The callee keyed its
 * DISCONNECT over the caller in 4, 12 and 7 of 60 ABORT moments at 3, 6
 * and 12 dB (#629 review); it waits out a short control frame too. */
void test_car_callee_abort_keeps_off_a_short_control_frame(void)
{
    static const double db[] = { 3.0, 9.0, 12.0, 15.0 };
    for (size_t i = 0; i < sizeof db / sizeof db[0]; i++) {
        int untold, cases;
        abort_sweep(true, 60, db[i], &untold, &cases);
        TEST_ASSERT_TRUE_MESSAGE(cases > 0, "no case reached the ABORT with the DISCONNECT still held");
        TEST_ASSERT_EQUAL_INT(0, untold);
    }
}

/* The shortest gap between the caller's last sync and our out-of-turn
 * DISCONNECT, over the sweep.  The reply guard (ARQ_CHANNEL_GUARD_MS) is
 * what keeps a single unretried frame out of the caller's PTT tail and
 * relay switch, and the sim does not model the peer's TX->RX turnaround,
 * so a DISCONNECT 500 ms past that sync counts as clean here -- nothing
 * but this pins the guard (#700 review). */
static uint64_t g_min_sync_gap;

/* The ABORT lands just as a keydown of the callee's begins -- its own
 * keydown then runs past the key-by time, and the out-of-turn bound
 * (one keydown of the peer's past its end) clears from that keydown's
 * end.  From the ABORT on the caller is gone: -40 dB, and with carrier
 * sense off no slot of its ever comes to carry the DISCONNECT.  The
 * DISCONNECT is keyed in every case: the channel comes clear inside the
 * bound, so the hold's give-up is not exercised here (the review's case
 * 14: bound +62.0 s, the defers +61.8 s, base keyed 40 of 40).  The
 * give-up itself is pinned by
 * test_car_abort_gives_up_on_a_busy_channel_with_the_caller_gone. */
static void abort_at_my_keydown(int n, bool sense, int *keyed, int *cases, int *both)
{
    static uint8_t blob[6000];
    fill(blob, sizeof(blob), 5);
    *keyed = *cases = *both = 0;
    g_min_sync_gap = UINT64_MAX;
    for (int k = 0; k < n; k++) {
        sim_t *s = idle_session(31 + k, 6.0);
        sim_endpoint_t *me = sim_b(s), *peer = sim_a(s);
        sim_endpoint_queue_tx(sim_a(s), blob, sizeof blob);
        sim_endpoint_queue_tx(sim_b(s), blob, sizeof blob);
        sim_run_until_idle(s, 8000 + 1700 * k);
        int g = 0;
        while (g++ < 2000 && sim_keyed(s, me)) sim_run_until_idle(s, 50);
        g = 0;
        while (g++ < 2000 && !sim_keyed(s, me)) sim_run_until_idle(s, 50);
        const arq_session_t *ss = sim_endpoint_session(me);
        if (!sim_keyed(s, me) || state(me) != ARQ_CONN_CONNECTED) { sim_destroy(s); continue; }
        arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
        sim_inject(s, me, &ab);
        sim_set_snr(s, -40.0);
        if (!sense) sim_set_carrier_sense(s, false, 0);
        bool was_keyed = false;
        int over_ms = 0;
        for (uint64_t t = 0; t < 90000; t += 50) {
            if (!was_keyed && arq_td_sent(ss)) {
                was_keyed = true;
                if (ss->last_rx_sync_ms && sim_clock_now() - ss->last_rx_sync_ms < g_min_sync_gap)
                    g_min_sync_gap = sim_clock_now() - ss->last_rx_sync_ms;
            }
            /* Overlap only while our DISCONNECT is on the air: our own
             * keydown runs past the ABORT and is not the thing to bound. */
            if (was_keyed && sim_keyed(s, me) && sim_keyed(s, peer)) over_ms += 50;
            if (state(me) != ARQ_CONN_CONNECTED && state(me) != ARQ_CONN_DISCONNECTING) break;
            sim_run_until_idle(s, 50);
        }
        (*cases)++;
        if (was_keyed) (*keyed)++;
        *both += over_ms;
        sim_destroy(s);
    }
}

void test_car_callee_abort_keys_after_its_own_keydown(void)
{
    int keyed, cases, both;
    abort_at_my_keydown(40, false, &keyed, &cases, &both);
    TEST_ASSERT_TRUE_MESSAGE(cases > 20, "too few cases reached the ABORT on a keydown of the callee's");
    char msg[64];
    snprintf(msg, sizeof msg, "DISCONNECT keyed in %d of %d", keyed, cases);
    TEST_ASSERT_EQUAL_INT_MESSAGE(cases, keyed, msg);
}

/* ...and with the caller still on the air and sensed but not decoded
 * (-40 dB, carrier sense on: "a decoder syncs on the caller's keydowns
 * but cannot decode them" -- a real state near the floor and in a fade,
 * and where this path matters).  The caller does not hear us, so it keeps
 * polling on its own timer.  The blind bound keys the DISCONNECT in every
 * case: a keydown of the caller's that a decoder holds keeps the key
 * down, and the rule keys a reply guard or more past a heard keydown's
 * end, never during it.  (An earlier draft waited a whole rung cap past
 * every unsync: each sensed keydown pushed the bound out again, past the
 * caller's polling cycle, and 22 of 40 were never keyed.)
 * The caller's polls at this SNR ride the PSK3 rung (#628) and raise no
 * sync at either end, so nothing holds the key for them: a caller that
 * keeps polling blind can meet our one DISCONNECT.  That residual is one
 * the blind bound shares with the rule it replaced, not a regression of
 * this one, and the bounds below hold it where it measures today. */
void test_car_callee_abort_keys_off_a_sensed_poller(void)
{
    int keyed, cases, both;
    abort_at_my_keydown(40, true, &keyed, &cases, &both);
    printf("  sensed-poller sweep, the give-up live: DISCONNECT keyed in %d of %d\n", keyed, cases);
    TEST_ASSERT_TRUE_MESSAGE(cases > 20, "too few cases reached the ABORT on a keydown of the callee's");
    char msg[96];
    snprintf(msg, sizeof msg, "DISCONNECT keyed in %d of %d", keyed, cases);
    TEST_ASSERT_EQUAL_INT_MESSAGE(cases, keyed, msg);
    /* The caller's polls at this SNR ride PSK3 and raise no sync, so a
     * caller that keeps polling blind can meet our one DISCONNECT.  An
     * upper bound, not zero: today it is 2 cases, 2.5 s in total (measured
     * on 205f04c5).  A regression past it fails here. */
    snprintf(msg, sizeof msg, "keyed over a sensed keydown of the caller's for %d ms", both);
    TEST_ASSERT_LESS_OR_EQUAL_INT_MESSAGE(2500, both, msg);
    /* The reply guard: the out-of-turn DISCONNECT keys no earlier than
     * ARQ_CHANNEL_GUARD_MS past the caller's last sync.  1040 ms with the
     * guard in channel_provably_clear, 540 ms without it (#700 review). */
    snprintf(msg, sizeof msg, "shortest gap past the caller's last sync: %llu ms",
             (unsigned long long)g_min_sync_gap);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT64_MESSAGE(ARQ_CHANNEL_GUARD_MS, g_min_sync_gap, msg);
}

/* Request and reply, as UUCP talks: A's request arrives, B's application
 * answers while B's last poll (nothing left either way) is on the air.  The
 * reply came too late for that poll and B was not idle yet, so it waited for
 * a turn that never came: both ends sat connected and silent (on air,
 * 2026-09-28, until uucico's 120 s timeout). */
void test_car_reply_during_final_poll(void)
{
    static uint8_t req[17], rep[20];
    fill(req, sizeof(req), 3);
    fill(rep, sizeof(rep), 9);
    sim_t *s = make_sim(11, 0.0);
    connect_ab(s);
    sim_run_until_idle(s, 120000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    queue(s, sim_a(s), req, sizeof(req));

    bool replied = false;
    for (int step = 0; step < 20000 && !replied; step++) {
        if (sim_run_until_idle(s, 10) == 0) break;          /* nothing left to happen */
        size_t got;
        if (intact_prefix(sim_b(s), req, sizeof(req), &got) && got == sizeof(req) &&
            sim_keyed(s, sim_b(s))) {
            queue(s, sim_b(s), rep, sizeof(rep));
            replied = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(replied, "B never keyed after the request");
    sim_run_until_idle(s, 600000);
    size_t got_a;
    TEST_ASSERT_TRUE(intact_prefix(sim_a(s), rep, sizeof(rep), &got_a));
    TEST_ASSERT_EQUAL_size_t(sizeof(rep), got_a);
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
}

/* Across channels and seeds: never corrupt, never stuck.  A run either
 * delivers everything or the session ends; it never sits connected with data
 * undelivered and nothing scheduled. */
void test_car_fuzz(void)
{
    static uint8_t ab[3000], ba[3000];
    fill(ab, sizeof(ab), 13);
    fill(ba, sizeof(ba), 29);
    static const struct { const char *name; double per; double snr; int nvis; double fade; } CH[] = {
        { "clean", 0.0, 0, 0, 0 }, { "10%", 0.10, 0, 0, 0 }, { "25%", 0.25, 0, 0, 0 },
        { "cliff 3", 0.02, 3, 0, 0 }, { "cliff 10", 0.02, 10, 0, 0 }, { "nvis", 0.02, 0, 1, 0 },
        { "fade 8", 0.02, 0, 0, 8 }, { "fade 15", 0.02, 0, 0, 15 },
    };
    for (size_t c = 0; c < sizeof(CH) / sizeof(CH[0]); c++)
        for (uint64_t seed = 1; seed <= 8; seed++)
        {
            char what[64];
            snprintf(what, sizeof(what), "%s seed %llu", CH[c].name, (unsigned long long)seed);
            sim_t *s = make_sim(seed, CH[c].per);
            if (CH[c].snr) sim_set_snr(s, CH[c].snr);
            if (CH[c].nvis) sim_set_mode_per(s, NVIS, NVIS_N, 10.0f);
            if (CH[c].fade) sim_set_fading(s, CH[c].fade, 1.0);
            sim_endpoint_queue_tx(sim_a(s), ab, sizeof(ab));
            sim_endpoint_queue_tx(sim_b(s), ba, sizeof(ba));
            connect_ab(s);
            sim_run_until_idle(s, 4 * 3600000ULL);
            size_t got_b, got_a;
            TEST_ASSERT_TRUE_MESSAGE(intact_prefix(sim_b(s), ab, sizeof(ab), &got_b), what);
            TEST_ASSERT_TRUE_MESSAGE(intact_prefix(sim_a(s), ba, sizeof(ba), &got_a), what);
            bool complete = got_b == sizeof(ab) && got_a == sizeof(ba);
            bool ended = state(sim_a(s)) != ARQ_CONN_CONNECTED || state(sim_b(s)) != ARQ_CONN_CONNECTED;
            TEST_ASSERT_TRUE_MESSAGE(complete || ended, what);
            sim_destroy(s);
        }
}

/* The session bandwidth caps the rungs.  On a clean 20 dB channel a full
 * band session climbs onto the wideband modes; a BW500 one must stay at or
 * below DATAC3 both ways -- MFSK..DATAC3 -- and still deliver, and BW2750
 * has BW2300's ladder (no wider rung yet).  The full-band run shows the
 * channel lets the climb happen, so a pass at 500 is the cap, not the
 * channel. */
/* Frames on the BW2300 modes above DATAC3 (1.7 to 2.25 kHz), on BW2750's
 * 44-carrier ones, and on BW500's 9-carrier ones. */
static int wideband_frames(sim_t *s)
{
    return sim_mode_frames(s, FREEDV_MODE_DATAC1) + sim_mode_frames(s, FREEDV_MODE_DATAC17) +
           sim_mode_frames(s, FREEDV_MODE_QAM16C2) + sim_mode_frames(s, FREEDV_MODE_QAM64C2);
}
static int wide_frames(sim_t *s)
{
    return sim_mode_frames(s, FREEDV_MODE_DATAC17W) + sim_mode_frames(s, FREEDV_MODE_QAM16C2W) +
           sim_mode_frames(s, FREEDV_MODE_QAM64C2W);
}
static int narrow_frames(sim_t *s)
{
    return sim_mode_frames(s, FREEDV_MODE_DATAN1) + sim_mode_frames(s, FREEDV_MODE_QAM16N1) +
           sim_mode_frames(s, FREEDV_MODE_QAM16N2);
}

static sim_t *bw_transfer(int bw_hz, const uint8_t *blob, size_t len)
{
    arq_test_session_bw_hz = bw_hz;
    sim_t *s = make_sim(7, 0.0);
    sim_set_snr(s, 20.0);
    connect_ab(s);
    sim_run_until_idle(s, 120000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    queue(s, sim_a(s), blob, len);
    queue(s, sim_b(s), blob, len);
    sim_run_until_idle(s, 3600000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, len, &got));
    TEST_ASSERT_EQUAL_size_t(len, got);
    TEST_ASSERT_TRUE(intact_prefix(sim_a(s), blob, len, &got));
    TEST_ASSERT_EQUAL_size_t(len, got);
    return s;
}

void test_car_bandwidth_caps_the_rungs(void)
{
    static uint8_t blob[8192];
    fill(blob, sizeof(blob), 29);

    sim_t *s = bw_transfer(ARQ_BANDWIDTH_FULL_HZ, blob, sizeof(blob));
    TEST_ASSERT_TRUE_MESSAGE(wideband_frames(s) > 0, "BW2300 never climbed past DATAC3");
    TEST_ASSERT_TRUE_MESSAGE(sim_mode_frames(s, MERCURY_MODE_PSKC) > 0, "BW2300 never used short control");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, wide_frames(s) + narrow_frames(s), "BW2300 keyed another ladder's mode");
    sim_destroy(s);

    s = bw_transfer(ARQ_BANDWIDTH_TACTICAL_HZ, blob, sizeof(blob));
    TEST_ASSERT_TRUE_MESSAGE(wide_frames(s) > 0, "BW2750 never reached its 44-carrier rungs");
    TEST_ASSERT_TRUE_MESSAGE(sim_mode_frames(s, MERCURY_MODE_PSKC) > 0, "BW2750 never used short control");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sim_mode_frames(s, FREEDV_MODE_DATAC17) + sim_mode_frames(s, FREEDV_MODE_QAM16C2) +
                                      narrow_frames(s), "BW2750 keyed another ladder's mode");
    sim_destroy(s);

    s = bw_transfer(ARQ_BANDWIDTH_NARROW_HZ, blob, sizeof(blob));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, wideband_frames(s) + wide_frames(s), "BW500 keyed a wideband mode");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sim_mode_frames(s, MERCURY_MODE_PSKC), "BW500 keyed short control");
    TEST_ASSERT_TRUE_MESSAGE(narrow_frames(s) > 0, "BW500 never climbed past DATAC3 onto its 9-carrier rungs");
    sim_destroy(s);
}

/* A BW500 session's floor is the 500 Hz MFSK.  At -5 dB the CALL connects
 * on DATAC16 and both directions start on the floor (below DATAC15's start
 * at -3): both ends take the narrow floor from the negotiated bandwidth, and
 * nothing at all goes out on the 1 kHz one. */
void test_car_bw500_runs_on_the_narrow_floor(void)
{
    static uint8_t blob[400];
    fill(blob, sizeof(blob), 31);
    int bw = arq_conn.bw;
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;        /* both ends' own (arq_get_bw) */
    arq_test_session_bw_hz = ARQ_BANDWIDTH_NARROW_HZ;
    sim_t *s = make_sim(3, 0.0);
    sim_set_snr(s, -5.0);
    connect_ab(s);
    sim_run_until_idle(s, 120000);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, sim_endpoint_session(sim_a(s))->floor_mode);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, sim_endpoint_session(sim_b(s))->floor_mode);
    queue(s, sim_a(s), blob, sizeof(blob));
    queue(s, sim_b(s), blob, sizeof(blob));
    sim_run_until_idle(s, 4 * 3600000);
    size_t got;
    TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
    TEST_ASSERT_TRUE(intact_prefix(sim_a(s), blob, sizeof(blob), &got));
    TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
    TEST_ASSERT_TRUE(sim_mode_frames(s, MERCURY_MODE_MFSK_N32) > 0);
    TEST_ASSERT_EQUAL_INT(0, sim_mode_frames(s, MERCURY_MODE_MFSK));
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    arq_conn.bw = bw;
}

/* A station that transmits only MFSK keys nothing else -- CALL/ACCEPT,
 * control, payload -- as caller, as callee, or both ends; on a clean 20 dB
 * channel a normal session would climb to the wideband modes.  Its peer
 * still keys the faster modes to it, and both directions deliver, 2 KB each
 * way. */
void test_car_mfsk_tx_only(void)
{
    static uint8_t blob[2048];
    fill(blob, sizeof(blob), 31);
    for (int who = 1; who <= 3; who++) {          /* bit 0: A, the caller; bit 1: B */
        sim_t *s = make_sim(7, 0.0);
        sim_set_snr(s, 20.0);
        sim_endpoint_set_mfsk_tx(sim_a(s), who & 1);
        sim_endpoint_set_mfsk_tx(sim_b(s), who & 2);
        connect_ab(s);
        sim_run_until_idle(s, 120000);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
        queue(s, sim_a(s), blob, sizeof(blob));
        queue(s, sim_b(s), blob, sizeof(blob));
        uint64_t t0 = sim_clock_now();
        static uint8_t rx[sizeof(blob)];
        while (sim_clock_now() - t0 < 7200000 &&
               (sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(blob) ||
                sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(blob)))
            if (sim_run_until_idle(s, 1000) == 0) break;
        /* 546, 529 and 882 s; with its peer deaf to it only as to any MFSK
         * connect (CAR_DEAF_HARD: OFDM probes it cannot answer) 694, 1137
         * and 1234 s */
        static const uint64_t BOUND_S[4] = { 0, 650, 650, 1050 };
        TEST_ASSERT_LESS_THAN_UINT64(BOUND_S[who] * 1000, sim_clock_now() - t0);
        size_t got;
        TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
        TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
        TEST_ASSERT_TRUE(intact_prefix(sim_a(s), blob, sizeof(blob), &got));
        TEST_ASSERT_EQUAL_size_t(sizeof(blob), got);
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_endpoint_t *ep[2] = { sim_a(s), sim_b(s) };
        for (int i = 0; i < 2; i++)
            if (who & (1 << i))
                TEST_ASSERT_EQUAL_INT_MESSAGE(0, sim_non_mfsk_frames(s, ep[i]),
                                              "a TX-MFSK-only station keyed another mode than MFSK");
            else
                TEST_ASSERT_GREATER_THAN_INT(0, sim_non_mfsk_frames(s, ep[i]));
        sim_destroy(s);
    }
}


/* A step drop mid-transfer, BW500: 5 KB from the caller at 5 dB, then the
 * channel falls to -11 dB both ways, below DATAC16 and the OFDM rungs, where
 * only the MFSK floor still decodes.  The caller hears nothing until the
 * session reaches the floor, and its lost-peer watchdog's 240 s may fall
 * inside the callee's floor answer, a 27 s keydown already on the air.  It
 * waits that answer out (car_answer_due_ms): every transfer completes, and
 * no session ends with the callee keyed.  Ended at the 240 s mark, 10 of
 * these 108 transfers were lost, each with the callee keyed (as NW8L's IONOS
 * MPD at -10 dB, 1.9.23: 6 s short), and counting the idle sessions after a
 * transfer, still at -11 dB, 53 of the 108 ended with the callee keyed. */
void test_car_step_drop_watchdog_waits_for_the_floor_answer(void)
{
    static uint8_t blob[5000];
    fill(blob, sizeof(blob), 41);
    int bw = arq_conn.bw;
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    arq_test_session_bw_hz = ARQ_BANDWIDTH_NARROW_HZ;
    int runs = 0, done = 0, cut = 0;
    for (uint64_t seed = 1; seed <= 12; seed++)
        for (int at = 30; at <= 150; at += 15) {
            sim_t *s = make_sim(seed, 0.0);
            sim_set_snr(s, 5.0);
            sim_endpoint_queue_tx(sim_a(s), blob, sizeof(blob));
            connect_ab(s);
            sim_run_until_idle(s, (uint64_t)at * 1000);
            sim_set_snr(s, -11.0);
            for (int t = 0; t < 3 * 3600 * 10; t++) {
                sim_run_until_idle(s, 100);
                if (state(sim_a(s)) != ARQ_CONN_CONNECTED) {
                    cut += sim_keyed(s, sim_b(s));
                    break;
                }
            }
            size_t got = 0;
            TEST_ASSERT_TRUE(intact_prefix(sim_b(s), blob, sizeof(blob), &got));
            runs++;
            done += got == sizeof(blob);
            sim_destroy(s);
        }
    arq_conn.bw = bw;
    char what[96];
    snprintf(what, sizeof(what), "%d of %d transfers complete, %d ended with the callee keyed", done, runs, cut);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, cut, what);
    TEST_ASSERT_EQUAL_INT_MESSAGE(runs, done, what);
}

/* #623: the caller's silence moves its control to the floor, while the
 * callee, bound to a rung above, heard the caller's last DATAC16 frame before
 * the move and listens at the floor only S_FALLBACK_MS (90 s) after it.  The
 * lost-peer watchdog counted 240 s from the last frame heard, which left the
 * caller those same 90 s: it ended the session with its MFSK polls unheard,
 * as the callee was about to listen for them.  B2F-shaped exchanges (the
 * callee speaks first), seeds that failed so: 13 of 3000 sessions on nvis
 * and 6 of 3000 at fade:-5 with the shorter script, none with
 * car_recover_by_ms. */
static bool script_completes(uint64_t seed, int chan, const char *script)
{
    sim_channel_cfg_t chan_cfg = { .seed = seed, .per = 0.0, .guard_ms = 150 };
    sim_t *s = sim_create(&chan_cfg, "A0AAA", "B0BBB");
    TEST_ASSERT_NOT_NULL(s);
    if (chan == 0) {
        sim_set_mode_per(s, NVIS, NVIS_N, 10.0f);
    } else {
        sim_set_rx_snr(s, -5.0f);
        sim_set_fading(s, -5.0, 0.5);
    }
    sim_set_half_duplex(s, true);
    sim_set_carrier_sense(s, true, 400);
    connect_ab(s);
    for (int i = 0; i < 36000 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                   state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    bool ok = state(sim_a(s)) == ARQ_CONN_CONNECTED && state(sim_b(s)) == ARQ_CONN_CONNECTED;
    static uint8_t buf[1024], rx[16 * 1024];
    size_t want[2] = { 0, 0 };                          /* bytes to A, to B */
    for (const char *p = script; ok && *p; ) {
        bool from_a = *p == 'A';
        int n = atoi(p + 1);
        sim_endpoint_t *from = from_a ? sim_a(s) : sim_b(s), *to = from_a ? sim_b(s) : sim_a(s);
        memset(buf, *p, (size_t)n);
        queue(s, from, buf, (size_t)n);
        want[from_a] += (size_t)n;
        for (int i = 0; i < 36000 && sim_endpoint_delivered(to, rx, sizeof(rx)) < want[from_a]; i++) {
            if (state(sim_a(s)) != ARQ_CONN_CONNECTED || state(sim_b(s)) != ARQ_CONN_CONNECTED) break;
            sim_run_until_idle(s, 100);
        }
        ok = sim_endpoint_delivered(to, rx, sizeof(rx)) >= want[from_a];
        p = strchr(p, '/');
        p = p ? p + 1 : "";
    }
    sim_destroy(s);
    return ok;
}

void test_car_watchdog_waits_for_the_callee_at_the_floor(void)
{
    static const struct { uint64_t seed; int chan; const char *script; } RUN[] = {
        { 125,  0, "B90/A120/B6/A600/B45/A5/B400/A3/B3" },
        { 153,  0, "B90/A120/B6/A600/B45/A5/B400/A3/B3" },
        { 746,  0, "B90/A120/B6/A600/B45/A5/B400/A3/B3" },
        { 504,  1, "B90/A85/B5/A300/B3/A3" },
        { 1121, 1, "B90/A85/B5/A300/B3/A3" },
        { 1147, 1, "B90/A85/B5/A300/B3/A3" },
    };
    for (size_t r = 0; r < sizeof(RUN) / sizeof(RUN[0]); r++) {
        char what[64];
        snprintf(what, sizeof(what), "%s seed %llu", RUN[r].chan ? "fade:-5" : "nvis",
                 (unsigned long long)RUN[r].seed);
        TEST_ASSERT_TRUE_MESSAGE(script_completes(RUN[r].seed, RUN[r].chan, RUN[r].script), what);
    }
}

/* The same race from the callee's side (#623 follow-up): its watchdog counts
 * from the last frame it decoded, the caller's silence from the callee's
 * answer to it -- at BW500 an MFSK keydown of 27 s more -- and the callee
 * ended the session 1.2-7.4 s into the caller's first floor poll.  BW500,
 * fade:-5, the shorter B2F-shaped script: 3 of 3000 sessions so (18 with the
 * longer one), none with car_recover_by_ms's callee bound. */
void test_car_callee_watchdog_waits_for_the_floor_poll(void)
{
    static const uint64_t SEED[] = { 2211, 2473, 2763 };
    int bw = arq_conn.bw;
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;         /* both ends' own (arq_get_bw) */
    arq_test_session_bw_hz = ARQ_BANDWIDTH_NARROW_HZ;
    for (size_t r = 0; r < sizeof(SEED) / sizeof(SEED[0]); r++) {
        char what[64];
        snprintf(what, sizeof(what), "BW500 fade:-5 seed %llu", (unsigned long long)SEED[r]);
        bool ok = script_completes(SEED[r], 1, "B90/A85/B5/A300/B3/A3");
        if (!ok) arq_conn.bw = bw;
        TEST_ASSERT_TRUE_MESSAGE(ok, what);
    }
    arq_conn.bw = bw;
}

/* silence_fallback_s at 230: the caller's silence moves its control at the
 * first keydown end at or after 230 s, which may be past its 240 s
 * watchdog, and car_recover_by_ms counted only once the move had come.  The
 * caller ended the session with the floor never tried: at 2300 Hz, the last
 * frame heard at 225.46 s, the last keydown before the mark ended 0.2 s
 * short of the rule (seed 1173); at BW500 seed 2473.  14 of 3000 sessions
 * over the cells measured, none with the bound held before the move. */
void test_car_watchdog_waits_for_a_late_silence(void)
{
    int bw = arq_conn.bw;
    atomic_store(&arq_silence_fallback_s, 230);
    TEST_ASSERT_TRUE_MESSAGE(script_completes(1173, 1, "B90/A120/B6/A600/B45/A5/B400/A3/B3"),
                             "silence 230 fade:-5 seed 1173");
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    arq_test_session_bw_hz = ARQ_BANDWIDTH_NARROW_HZ;
    bool ok = script_completes(2473, 1, "B90/A85/B5/A300/B3/A3");
    arq_conn.bw = bw;
    TEST_ASSERT_TRUE_MESSAGE(ok, "silence 230 BW500 fade:-5 seed 2473");
}

/* On air, 2026-11-16 18:32 (KG9NI calling K7EK, 1.9.24): K7EK sent its BBS's
 * last 3 bytes, KG9NI's BPQ32 hung up as they arrived, and KG9NI's one
 * DISCONNECT went unheard.  Its retry waited for K7EK's answer slot until
 * 34 s after the host's DISCONNECT, BPQ32 ABORTed at 30.8 s ("no more
 * retries"), and K7EK sat out its 240 s watchdog.  Returns, for one seed, the
 * ms from the host's DISCONNECT to the caller's second DISCONNECT keydown (0:
 * none within 60 s); with abort_at_ms, the caller's host ABORTs then, and
 * *told says whether the callee left CONNECTED within 60 s of it. */
static uint64_t lost_disconnect_retry_ms(uint64_t seed, int bw_hz, uint64_t abort_at_ms, bool *told)
{
    int bw = arq_conn.bw, sbw = arq_test_session_bw_hz;
    arq_conn.bw = bw_hz;
    arq_test_session_bw_hz = bw_hz;
    sim_t *s = make_sim(seed, 0.0);
    sim_set_snr_asym(s, 7.0, -3.0);         /* B hears A at +7, A hears B at -3 */
    connect_ab(s);
    for (int i = 0; i < 1200 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    sim_run_until_idle(s, 20000);
    static uint8_t rx[64];
    uint8_t fq[3] = { 'F', 'Q', '\r' };
    sim_endpoint_queue_tx(sim_b(s), fq, sizeof(fq));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(fq); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_size_t(sizeof(fq), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_a(s), &disc);
    /* everything of A's lost until its first DISCONNECT is off the air */
    sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 1.0);
    const arq_session_t *sa = sim_endpoint_session(sim_a(s));
    uint64_t t = 0, retry = 0;
    for (; t < 30000 && !(sa->teardown == ARQ_TD_SENT && !sa->tx_active); t += 100)
        sim_run_until_idle(s, 100);
    sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 0.0);
    bool was = sim_keyed(s, sim_a(s));
    for (; t < 60000; t += 100) {
        if (abort_at_ms && t == abort_at_ms) {
            arq_event_t ab = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
            sim_inject(s, sim_a(s), &ab);
        }
        sim_run_until_idle(s, 100);
        bool k = sim_keyed(s, sim_a(s));
        if (k && !was && !retry) retry = t + 100;
        was = k;
    }
    if (told) {
        for (int i = 0; i < 600 && state(sim_b(s)) == ARQ_CONN_CONNECTED; i++)
            sim_run_until_idle(s, 100);
        *told = state(sim_b(s)) != ARQ_CONN_CONNECTED;
    }
    sim_destroy(s);
    arq_conn.bw = bw;
    arq_test_session_bw_hz = sbw;
    return retry;
}

/* A connect on MFSK where the path is good both ways: the callee's scanner
 * was away for the fast CALLs.  Each end is deaf to the other's control by
 * evidence (CAR_DEAF_HARD) until an OFDM frame decodes, and the receiver's
 * polls go on MFSK.  The callee's banner, then the caller's first line, as a
 * BPQ32 BBS logon: BPQ32 drops a new user silent ~110 s (K7EK, 4003 sessions,
 * 19 Nov - 4 Dec 2026, no first line later than 114 s).  On air (N3JXB ->
 * K7EK, 2026-12-04 20:49Z, the receiver reading 14-20 dB) the 321-byte banner
 * took 82 s, one rung an exchange, and the BBS hung up before the line.
 * Returns the ms from the connect to the line delivered (UINT64_MAX: not in
 * 300 s); *banner_ms the banner's. */
static uint64_t mfsk_logon_ms(uint64_t seed, uint64_t *banner_ms, bool doppler)
{
    static uint8_t banner[321], line[8], rx[512];
    fill(banner, sizeof(banner), 5);
    fill(line, sizeof(line), 11);
    sim_t *s = make_sim(seed, 0.03);
    sim_set_snr_asym(s, 8.0, 15.0);           /* B hears A at 8, A hears B at 15 */
    sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 1.0);   /* A's fast CALLs unheard */
    connect_ab(s);
    for (int i = 0; i < 3000 && !(state(sim_a(s)) == ARQ_CONN_CONNECTED &&
                                  state(sim_b(s)) == ARQ_CONN_CONNECTED); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_a(s)));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(sim_b(s)));
    sim_set_dir_mode_per(s, 0, FREEDV_MODE_DATAC16, 0.0);
    if (doppler) {
        /* A Doppler spread: a good reading both ways (11 dB, as the Go
         * harness's ccir-flutter and itur-ld at 10 dB), and no OFDM frame
         * decodes; MFSK, MFSK2K and PSK3 do. */
        static const sim_mode_per_t OFDM_LOST[] = {
            { FREEDV_MODE_DATAC16, 1.0 }, { FREEDV_MODE_DATAC13, 1.0 }, { FREEDV_MODE_DATAC14, 1.0 },
            { FREEDV_MODE_DATAC15, 1.0 }, { FREEDV_MODE_DATAC4, 1.0 },  { FREEDV_MODE_DATAC3, 1.0 },
            { FREEDV_MODE_DATAC1, 1.0 },  { FREEDV_MODE_DATAC17, 1.0 }, { FREEDV_MODE_QAM16C2, 1.0 },
        };
        sim_set_mode_per(s, OFDM_LOST, (int)(sizeof OFDM_LOST / sizeof OFDM_LOST[0]), 11.0f);
    }
    const car_t *cb = sim_endpoint_session(sim_b(s))->car;
    TEST_ASSERT_EQUAL_INT_MESSAGE(CAR_DEAF_HARD, cb->ctl_deaf, "the callee deaf by evidence: an MFSK connect");
    uint64_t t0 = sim_clock_now();
    queue(s, sim_b(s), banner, sizeof(banner));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)) < sizeof(banner); i++)
        sim_run_until_idle(s, 100);
    TEST_ASSERT_EQUAL_size_t(sizeof(banner), sim_endpoint_delivered(sim_a(s), rx, sizeof(rx)));
    TEST_ASSERT_EQUAL_MEMORY(banner, rx, sizeof(banner));
    *banner_ms = sim_clock_now() - t0;
    queue(s, sim_a(s), line, sizeof(line));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) < sizeof(line); i++)
        sim_run_until_idle(s, 100);
    uint64_t took = sim_endpoint_delivered(sim_b(s), rx, sizeof(rx)) >= sizeof(line) ? sim_clock_now() - t0 : UINT64_MAX;
    if (took != UINT64_MAX) TEST_ASSERT_EQUAL_MEMORY(line, rx, sizeof(line));
    TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
    sim_destroy(s);
    return took;
}

/* The line in well inside BPQ32's ~110 s.  Climbing one rung an exchange
 * from the floor, the banner reached its first OFDM rung on the third MFSK
 * poll; with the probe straight to the rung the reading starts a session on,
 * on the second (climb_direct). */
void test_car_mfsk_connect_logon_inside_bpq_idle(void)
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        uint64_t banner = 0, took = mfsk_logon_ms(seed, &banner, false);
        char msg[96];
        snprintf(msg, sizeof msg, "seed %llu: banner %llu ms, line %llu ms", (unsigned long long)seed,
                 (unsigned long long)banner, (unsigned long long)took);
        printf("%s\n", msg);
        TEST_ASSERT_TRUE_MESSAGE(took <= 75000, msg);
    }
}

/* ...and under a Doppler spread, where the reading is good and no OFDM
 * frame decodes, not much slower than the climb a rung an exchange: one
 * lost probe straight up, then the climb (climb_direct, floor_barred).
 * Probing up again at every re-probe, and asking the lost rung again on its
 * prior, the Go harness's logon took 401-437 s against mercuryv2's 228-256 s
 * (ccir-flutter, itur-ld).  Here: 147.7 s climbing a rung an exchange,
 * 349.9-359.8 s probing up again, 181.4 s with one probe. */
#define DOPPLER_LOGON_MS 200000
void test_car_mfsk_connect_doppler_one_probe_up(void)
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        uint64_t banner = 0, took = mfsk_logon_ms(seed, &banner, true);
        char msg[96];
        snprintf(msg, sizeof msg, "seed %llu: banner %llu ms, line %llu ms", (unsigned long long)seed,
                 (unsigned long long)banner, (unsigned long long)took);
        printf("doppler %s\n", msg);
        TEST_ASSERT_TRUE_MESSAGE(took <= DOPPLER_LOGON_MS, msg);
    }
}

/* Its retry goes before BPQ32's ABORT, 30.8 s after the host's DISCONNECT
 * as on air, at both bandwidths, and the callee is told.  The retry waited
 * for the callee's answer slot sized for the floor frame, which it answers a
 * DISCONNECT on only to a caller deaf to the control mode: at 500 Hz, 26.6 s
 * of MFSK, and no retry before the ABORT in 12 of 12 seeds (2300 Hz: at
 * 21 s).  Sized for the control mode, as a poll's (s_ctl_for), at 11.2 s. */
void test_car_lost_disconnect_retried_before_the_hosts_abort(void)
{
    const int bws[] = { ARQ_BANDWIDTH_NARROW_HZ, ARQ_BANDWIDTH_FULL_HZ };
    for (size_t b = 0; b < sizeof(bws) / sizeof(bws[0]); b++)
        for (uint64_t seed = 1; seed <= 6; seed++) {
            bool told = false;
            uint64_t r = lost_disconnect_retry_ms(seed, bws[b], 30800, &told);
            char msg[96];
            snprintf(msg, sizeof msg, "%d Hz seed %llu: retry at %llu ms, callee told %d",
                     bws[b], (unsigned long long)seed, (unsigned long long)r, told);
            TEST_ASSERT_TRUE_MESSAGE(r > 0 && r < 30800, msg);
            TEST_ASSERT_TRUE_MESSAGE(told, msg);
        }
}

/* Finish one block, stopping before the receiver has answered it. With
 * either piece size its check spans the piece boundary. */
static void last_block(sim_t *s, sim_endpoint_t *src, sim_endpoint_t *dst)
{
    uint8_t msg[22] = { 1, 2, 3 }, rx[sizeof(msg)];
    queue(s, src, msg, sizeof(msg));
    for (int i = 0; i < 6000 && sim_endpoint_delivered(dst, rx, sizeof(rx)) < sizeof(msg); i++)
        sim_run_until_idle(s, 10);
    TEST_ASSERT_EQUAL_size_t(sizeof(msg), sim_endpoint_delivered(dst, rx, sizeof(rx)));
    TEST_ASSERT_EQUAL_MEMORY(msg, rx, sizeof(msg));
    TEST_ASSERT_EQUAL_size_t(sizeof(msg), car_tx_inflight(sim_endpoint_session(src)->car));
}

void test_car_disconnect_recovers_lost_final_ack(void)
{
    for (int scenario = 0; scenario < 6; scenario++) {
        bool caller = scenario & 1;
        bool legacy = scenario / 2 == 1;
        bool repeat = scenario / 2 == 2;
        sim_t *s = idle_session(1, 10.0);
        sim_endpoint_t *src = caller ? sim_b(s) : sim_a(s);
        sim_endpoint_t *dst = caller ? sim_a(s) : sim_b(s);
        last_block(s, src, dst);
        car_t *tx = sim_endpoint_session(src)->car;
        /* Erase the acknowledging keydown but let DISCONNECT through. */
        sim_set_per(s, 1.0);
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, dst, &disc);
        for (int i = 0; i < 6000 && !sim_keyed(s, dst); i++) sim_run_until_idle(s, 10);
        TEST_ASSERT_TRUE(sim_keyed(s, dst));
        /* A host can close its control socket after DISCONNECT while
         * that ACK is on the air. This must not erase the snapshot. */
        if (repeat)
            sim_inject(s, dst, &disc);
        for (int i = 0; i < 6000 && sim_keyed(s, dst); i++) sim_run_until_idle(s, 10);
        TEST_ASSERT_FALSE(sim_keyed(s, dst));
        sim_set_per(s, 0.0);
        if (legacy)
            memset(sim_endpoint_session(dst)->disc_receipt, 0, CAR_RECEIPT_BYTES);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, state(src));
        TEST_ASSERT_EQUAL_size_t(22, car_tx_inflight(tx));
        for (int i = 0; i < 6000 && state(src) == ARQ_CONN_CONNECTED; i++)
            sim_run_until_idle(s, 10);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, state(src));
        TEST_ASSERT_EQUAL_size_t(legacy ? 22 : 0, car_tx_inflight(tx));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

void test_car_receipt_only_confirms_the_matching_block(void)
{
    sim_t *s = idle_session(1, 10.0);
    car_t *tx = sim_endpoint_session(sim_a(s))->car;
    car_t *rx = sim_endpoint_session(sim_b(s))->car;
    uint8_t buf[CAR_RECEIPT_BYTES] = {0};
    TEST_ASSERT_FALSE(car_write_receipt(rx, buf));
    last_block(s, sim_a(s), sim_b(s));
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));  /* legacy padding */
    TEST_ASSERT_TRUE(car_write_receipt(rx, buf));
    for (int i = 0; i < CAR_RECEIPT_BYTES; i++) {
        buf[i] ^= 1;
        TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
        buf[i] ^= 1;
    }
    buf[0] ^= 0x10;   /* reflected */
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
    buf[0] ^= 0x10;
    tx->tx_blocks += 256;   /* same id and bytes, different ordinal */
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
    tx->tx_blocks -= 256;
    tx->nsb++;
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
    tx->nsb--;
    int sent = tx->sb[0].sent;
    tx->sb[0].sent = tx->sb[0].K - 1;
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
    tx->sb[0].sent = sent;
    rx->rx_blocks = 4096;
    TEST_ASSERT_FALSE(car_write_receipt(rx, buf));
    TEST_ASSERT_EQUAL_size_t(22, car_tx_inflight(tx));
    TEST_ASSERT_TRUE(car_accept_receipt(tx, buf));
    TEST_ASSERT_FALSE(car_accept_receipt(tx, buf));
    sim_destroy(s);
}

void test_car_repeated_disconnect_before_ack(void)
{
    for (int caller = 0; caller <= 1; caller++) {
        sim_t *s = idle_session(1, 10.0);
        sim_endpoint_t *src = caller ? sim_b(s) : sim_a(s);
        sim_endpoint_t *dst = caller ? sim_a(s) : sim_b(s);
        last_block(s, src, dst);
        car_t *tx = sim_endpoint_session(src)->car;
        arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
        sim_inject(s, dst, &disc);
        sim_run_until_idle(s, 20);
        TEST_ASSERT_FALSE(sim_keyed(s, dst));
        sim_inject(s, dst, &disc);
        for (int i = 0; i < 6000 && state(src) == ARQ_CONN_CONNECTED; i++)
            sim_run_until_idle(s, 10);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, state(src));
        TEST_ASSERT_EQUAL_size_t(0, car_tx_inflight(tx));
        TEST_ASSERT_EQUAL_INT(0, sim_collisions(s));
        sim_destroy(s);
    }
}

void test_car_abort_omits_receipt(void)
{
    sim_t *s = idle_session(1, 10.0);
    last_block(s, sim_a(s), sim_b(s));
    arq_event_t abort_ev = { .id = ARQ_EV_APP_DISCONNECT, .abort = true };
    sim_inject(s, sim_b(s), &abort_ev);
    TEST_ASSERT_EQUAL_UINT8(0, sim_endpoint_session(sim_b(s))->disc_receipt[0]);
    sim_destroy(s);

    s = idle_session(1, 10.0);
    last_block(s, sim_a(s), sim_b(s));
    arq_event_t disc = { .id = ARQ_EV_APP_DISCONNECT };
    sim_inject(s, sim_b(s), &disc);
    TEST_ASSERT_NOT_EQUAL(0, sim_endpoint_session(sim_b(s))->disc_receipt[0]);
    sim_inject(s, sim_b(s), &abort_ev);
    sim_inject(s, sim_b(s), &disc);
    TEST_ASSERT_EQUAL_UINT8(0, sim_endpoint_session(sim_b(s))->disc_receipt[0]);
    sim_destroy(s);
}

int main(void)
{
    /* ABORT_SWEEP=<moments>[,<spacing ms>]: the callee sweep at 0/3/6/10 dB,
     * a line per case, no asserts (#700 review). */
    if (getenv("ABORT_SWEEP")) {
        int n = atoi(getenv("ABORT_SWEEP")), u, c;
        const char *sp = strchr(getenv("ABORT_SWEEP"), ',');
        g_sweep_step_ms = sp ? (uint64_t)atoi(sp + 1) : 1700;
        static const double db[] = { 0, 3, 6, 10 };
        for (int i = 0; i < 4; i++) abort_sweep(true, n > 0 ? n : 60, db[i], &u, &c);
        return 0;
    }
    UNITY_BEGIN();
    RUN_TEST(test_car_connect_seeds_both_ends);
    RUN_TEST(test_car_first_keydown_guards_unsensed_accept);
    RUN_TEST(test_car_transfer_after_connect);
    RUN_TEST(test_car_bidirectional);
    RUN_TEST(test_car_lossy);
    RUN_TEST(test_car_peer_loss_disconnects);
    RUN_TEST(test_car_recovers_lost_opening_on_floor);
    RUN_TEST(test_car_recovers_lost_opening_after_short_accept);
    RUN_TEST(test_car_keeps_opening_after_hold_with_datac16_lost);
    RUN_TEST(test_car_keeps_round_in_flight_at_hold_release);
    RUN_TEST(test_car_delivers_the_connecting_floor_round);
    RUN_TEST(test_car_accept_fallback_seed_expires);
    RUN_TEST(test_car_idle_peer_loss_disconnects);
    RUN_TEST(test_car_idle_lossy_link_stays_connected);
    RUN_TEST(test_car_step_drop_watchdog_waits_for_the_floor_answer);
    RUN_TEST(test_car_watchdog_waits_for_the_callee_at_the_floor);
    RUN_TEST(test_car_callee_watchdog_waits_for_the_floor_poll);
    RUN_TEST(test_car_watchdog_waits_for_a_late_silence);
    RUN_TEST(test_car_disconnect_quiet_peer_one_try);
    RUN_TEST(test_car_disconnect_after_reply_is_prompt);
    RUN_TEST(test_car_winlink_tail_ends_cleanly);
    RUN_TEST(test_car_callee_hangup_acks_last_bytes);
    RUN_TEST(test_car_late_answer_goes_in_place_of_the_ack);
    RUN_TEST(test_car_late_answer_then_hangup_ends_soon);
    RUN_TEST(test_car_caller_hangup_acks_last_bytes);
    RUN_TEST(test_car_disconnect_recovers_lost_final_ack);
    RUN_TEST(test_car_receipt_only_confirms_the_matching_block);
    RUN_TEST(test_car_repeated_disconnect_before_ack);
    RUN_TEST(test_car_abort_omits_receipt);
    RUN_TEST(test_car_caller_hangup_at_floor_survives_second_disconnect);
    RUN_TEST(test_car_caller_hangup_mid_stream_ends_soon);
    RUN_TEST(test_car_caller_hangup_both_ways_delivers_its_own);
    RUN_TEST(test_car_hangup_acknowledges_nothing_unread);
    RUN_TEST(test_car_callee_hangup_mid_stream_ends_soon);
    RUN_TEST(test_car_callee_ends_when_the_callers_disconnect_is_lost);
    RUN_TEST(test_car_deaf_ack_then_reply_at_the_floor);
    RUN_TEST(test_car_deaf_ack_then_next_message_at_the_floor);
    RUN_TEST(test_car_deaf_ack_with_followup_loss);
    RUN_TEST(test_car_callee_hangup_is_ended_by_the_caller);
    RUN_TEST(test_car_callee_last_word_then_hangup);
    RUN_TEST(test_car_callee_hangup_then_silence_ends_early);
    RUN_TEST(test_car_callee_teardown_ends_on_a_quiet_caller);
    RUN_TEST(test_car_disconnect_after_transfer);
    RUN_TEST(test_car_abort_skips_the_drain);
    RUN_TEST(test_car_abort_quiet_peer_one_disconnect);
    RUN_TEST(test_car_abort_during_teardown_ends_it);
    RUN_TEST(test_car_abort_then_redial_keeps_clear_of_the_reply);
    RUN_TEST(test_car_callee_abort_caps_the_slot_wait);
    RUN_TEST(test_car_callee_abort_held_past_key_by_sends_one_copy);
    RUN_TEST(test_car_callee_abort_waits_out_a_keydown_it_decoded_a_frame_of);
    RUN_TEST(test_car_callee_abort_missed_bursts_never_over_a_seen_keydown);
    RUN_TEST(test_car_callee_abort_one_disconnect);
    RUN_TEST(test_car_ctl_loss_callee_abort_tells_the_caller);
    RUN_TEST(test_car_ctl_loss_caller_abort_tells_the_callee);
    RUN_TEST(test_car_lost_disconnect_retried_before_the_hosts_abort);
    RUN_TEST(test_car_mfsk_connect_logon_inside_bpq_idle);
    RUN_TEST(test_car_mfsk_connect_doppler_one_probe_up);
    RUN_TEST(test_car_abort_disconnect_before_the_hop);
    RUN_TEST(test_car_callee_abort_disconnect_before_the_hop);
    RUN_TEST(test_car_callee_abort_tells_the_caller_whole_sweep);
    RUN_TEST(test_car_callee_abort_keeps_off_a_psk_round);
    RUN_TEST(test_car_caller_abort_keeps_off_a_psk_round);
    RUN_TEST(test_car_abort_gives_up_on_a_busy_channel_with_the_caller_gone);
    RUN_TEST(test_car_callee_abort_keeps_off_a_short_control_frame);
    RUN_TEST(test_car_callee_abort_keeps_off_an_unsensed_round);
    RUN_TEST(test_car_callee_abort_keys_after_its_own_keydown);
    RUN_TEST(test_car_callee_abort_keys_off_a_sensed_poller);
    RUN_TEST(test_car_callee_abort_sweep_clean_at_every_snr);
    RUN_TEST(test_car_reply_during_final_poll);
    RUN_TEST(test_car_fuzz);
    RUN_TEST(test_car_bandwidth_caps_the_rungs);
    RUN_TEST(test_car_bw500_runs_on_the_narrow_floor);
    RUN_TEST(test_car_mfsk_tx_only);
    return UNITY_END();
}
