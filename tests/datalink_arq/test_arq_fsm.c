/*
 * ARQ FSM Unit Tests
 *
 * Tests for datalink_arq/arq_fsm.c — state transitions, callback
 * invocations and timeout handling.
 *
 * All 9 arq_fsm_callbacks_t function pointers are faked via FFF.
 * arq_protocol_build_* and arq_timing_* are mocked to isolate FSM logic.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
/* mingw's CRT has no setenv/unsetenv (the Windows unit tests under Wine):
 * _putenv_s sets the variable getenv() reads, and an empty value removes it. */
static int setenv(const char *name, const char *value, int overwrite)
{
    (void)overwrite;
    return _putenv_s(name, value);
}
static int unsetenv(const char *name) { return _putenv_s(name, ""); }
#endif

#include "unity.h"
#include "fff.h"

DEFINE_FFF_GLOBALS;

#include "arq_fsm.h"
#include "arq_protocol.h"
#include "virtual_clock.h"   /* time_now_ms(), to stage a busy channel */
#include "freedv/freedv_api.h"
#include "modem_mfsk.h"        /* MERCURY_MODE_MFSK */
#include "carousel.h"          /* car_drain_budget_ms */
#include "framer.h"            /* PACKET_TYPE_ARQ_CONTROL */

/* Fail just the selected PPMd model allocation, not the FSM, the other
 * model, or the test runner. Other translation units keep their malloc. */
static int fail_model_at;
static void *model_malloc(size_t n)
{
    if (fail_model_at > 0 && --fail_model_at == 0) return NULL;
    return malloc(n);
}
#define malloc model_malloc
#include "../../datalink_arq/car_comp.c"
#undef malloc

/* Provided by arq_test_stubs.c */
extern void mock_set_uptime_ms(uint64_t ms);

/* ---- FFF Fakes for arq_fsm_callbacks_t ---- */

FAKE_VOID_FUNC(fake_send_tx_frame, int, int, size_t, const uint8_t *, int);
FAKE_VOID_FUNC(fake_notify_connected, const char *, const char *, bool);
FAKE_VOID_FUNC(fake_notify_pending, const char *, const char *);
FAKE_VOID_FUNC(fake_notify_pending_again, const char *);
FAKE_VOID_FUNC(fake_notify_cancelpending);
FAKE_VOID_FUNC(fake_notify_disconnected, bool);
FAKE_VOID_FUNC(fake_deliver_rx_data, const uint8_t *, size_t);
FAKE_VALUE_FUNC(int, fake_tx_backlog);
FAKE_VALUE_FUNC(bool, fake_channel_busy);
FAKE_VALUE_FUNC(int, fake_tx_read, uint8_t *, size_t);
FAKE_VOID_FUNC(fake_send_buffer_status, int);
FAKE_VALUE_FUNC(bool, fake_crypto_negotiate, arq_neg_step_t, const char *, uint8_t, bool);
FAKE_VALUE_FUNC(bool, fake_compression_negotiate, arq_neg_step_t, const char *, uint8_t, bool);
FAKE_VOID_FUNC(fake_cut_tx, const char *);

static arq_fsm_callbacks_t test_callbacks = {
    .send_tx_frame       = fake_send_tx_frame,
    .notify_connected    = fake_notify_connected,
    .notify_pending      = fake_notify_pending,
    .notify_pending_again = fake_notify_pending_again,
    .notify_cancelpending = fake_notify_cancelpending,
    .notify_disconnected = fake_notify_disconnected,
    .deliver_rx_data     = fake_deliver_rx_data,
    .tx_backlog          = fake_tx_backlog,
    .channel_busy        = fake_channel_busy,
    .tx_read             = fake_tx_read,
    .send_buffer_status  = fake_send_buffer_status,
    .cut_tx              = fake_cut_tx,
};

static arq_session_t sess;
static arq_timing_ctx_t timing;
extern int arq_test_session_bw_clears;   /* arq_test_stubs.c */
extern int arq_test_session_bw_hz;

/* ---- Helper: create a minimal event ---- */
static arq_event_t make_event(arq_event_id_t id)
{
    arq_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = id;
    return ev;
}

/* An ACCEPT a test builds by hand comes from the station it called: the
 * FSM takes an ACCEPT only with that station's CRC (protocol version 2). */
static void test_dispatch(arq_session_t *s, arq_event_t *e)
{
    /* The caller's first frame is seeded, so it can only follow our ACCEPT:
     * a test that answers with it at once sends the ACCEPT first. */
    if (e->id == ARQ_EV_RX_CAROUSEL)
    {
        if (s->conn_state == ARQ_CONN_ACCEPTING && s->crc_seed == 0)
        {
            arq_event_t t;
            memset(&t, 0, sizeof(t));
            t.id = ARQ_EV_TIMER_RETRY;
            arq_fsm_dispatch(s, &t);
        }
        if (!e->rx_frame_seed)
            e->rx_frame_seed = s->crc_seed;
    }
    if (e->id == ARQ_EV_RX_ACCEPT && e->car_called_crc == 0)
        e->car_called_crc = arq_protocol_callsign_crc16(s->remote_call);
    bool calling = s->conn_state == ARQ_CONN_CALLING;
    arq_fsm_dispatch(s, e);
    /* The caller keys its first round at connect: take it as sent. */
    if (calling && e->id == ARQ_EV_RX_ACCEPT && s->conn_state == ARQ_CONN_CONNECTED)
    {
        arq_event_t done;
        memset(&done, 0, sizeof(done));
        done.id = ARQ_EV_TX_COMPLETE;
        arq_fsm_dispatch(s, &done);
    }
}
#define arq_fsm_dispatch(s, e) test_dispatch((s), (e))

/* ---- setUp / tearDown ---- */

void setUp(void)
{
    /* Reset all FFF fakes */
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_connected);
    RESET_FAKE(fake_notify_pending);
    RESET_FAKE(fake_notify_pending_again);
    RESET_FAKE(fake_notify_cancelpending);
    RESET_FAKE(fake_notify_disconnected);
    RESET_FAKE(fake_deliver_rx_data);
    RESET_FAKE(fake_tx_backlog);
    RESET_FAKE(fake_cut_tx);
    RESET_FAKE(fake_channel_busy);
    RESET_FAKE(fake_tx_read);
    RESET_FAKE(fake_send_buffer_status);
    FFF_RESET_HISTORY();
    arq_test_session_bw_clears = 0;

    /* Init session and register callbacks */
    mock_set_uptime_ms(1000);
    arq_conn.my_call_sign[0] = '\0';
    arq_timing_init(&timing);
    arq_fsm_set_timing(&timing);
    arq_fsm_set_callbacks(&test_callbacks);
    arq_fsm_init(&sess);
}

/* Tests that set these put them back here: a failed assertion leaves at once. */
void tearDown(void)
{
    fail_model_at = 0;
    arq_test_session_bw_hz = ARQ_BANDWIDTH_FULL_HZ;
    if (sess.car) car_set_comp(sess.car, false);   /* a fake negotiation can turn it on (#506) */
    atomic_store(&arq_call_retry_slots, ARQ_CALL_RETRY_SLOTS_DEFAULT);
    arq_protocol_set_call_max_s(ARQ_CALL_MAX_S_DEFAULT);
    arq_protocol_set_call_mfsk500(ARQ_CALL_MFSK500_DEFAULT);
    arq_protocol_set_call_scanning(ARQ_CALL_SCANNING_DEFAULT);
    unsetenv("MERCURY_CONNECT_DEAF_DB");
    arq_protocol_set_short_connect(false);
    arq_protocol_set_answer_bw500(ARQ_ANSWER_BW500_DEFAULT);
}

/* ---- Connection lifecycle tests ---- */

/* Initial state shall be DISCONNECTED */
void test_init_state_disconnected(void)
{
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* Initial modes: DATAC16 control plane, DATAC15 payload floor */
void test_init_mode_defaults(void)
{
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, sess.control_mode);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, sess.payload_mode);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, sess.peer_tx_mode);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, sess.initial_payload_mode);
}

/* APP_LISTEN transitions to LISTENING */
void test_listen_transitions_to_listening(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* APP_CONNECT transitions to CALLING */
void test_connect_transitions_to_calling(void)
{
    /* First go to LISTENING */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    /* Then CONNECT */
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    /* Remote callsign should be stored */
    TEST_ASSERT_EQUAL_STRING("TEST1", sess.remote_call);
}

/* A CONNECT that offers encryption carries the offer in its session id's
 * low bit, decided once: every CALL of the session offers the same. */
void test_connect_offer_is_the_session_ids_low_bit(void)
{
    RESET_FAKE(fake_crypto_negotiate);
    fake_crypto_negotiate_fake.return_val = true;
    test_callbacks.crypto_negotiate = fake_crypto_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);

    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL(ARQ_CALL_CRYPTO_OFFER, sess.session_id & ARQ_CALL_CRYPTO_OFFER);
    TEST_ASSERT_EQUAL_INT(1, fake_crypto_negotiate_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_NEG_CALL_OUT, fake_crypto_negotiate_fake.arg0_val);
    TEST_ASSERT_EQUAL_HEX8(sess.session_id & ~ARQ_CALL_CRYPTO_OFFER, fake_crypto_negotiate_fake.arg2_val);

    test_callbacks.crypto_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

/* A CONNECT's session id is never 0, its low bit (the encryption offer) is
 * clear without an offer, and bits 1-6 are random: every value from 1 to 63
 * comes up, compression offered or not (#506).  A DISCONNECT names its session
 * by the id alone, so an id every compressed call shared would let one end
 * another's. */
static void session_ids_are_random(void)
{
    bool seen[64] = { false };
    for (uint64_t t = 1000; t < 1000 + 2 * 63; t++)
    {
        mock_set_uptime_ms(t);
        arq_fsm_init(&sess);
        arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_NOT_EQUAL(0, sess.session_id);
        TEST_ASSERT_EQUAL(0, sess.session_id & ARQ_CALL_CRYPTO_OFFER);
        TEST_ASSERT_EQUAL(0, sess.session_id & ~ARQ_CONNECT_SESSION_MASK);
        unsigned r = sess.session_id >> 1;
        TEST_ASSERT_TRUE(r >= 1 && r <= 63);
        seen[r] = true;
    }
    for (unsigned r = 1; r <= 63; r++)
        TEST_ASSERT_TRUE_MESSAGE(seen[r], "a random part never came up");
}

void test_connect_session_id_offers_nothing(void)
{
    session_ids_are_random();
    RESET_FAKE(fake_compression_negotiate);
    fake_compression_negotiate_fake.return_val = true;
    test_callbacks.compression_negotiate = fake_compression_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);
    session_ids_are_random();
    test_callbacks.compression_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

static bool offers_compression;
static bool compression_offer(arq_neg_step_t step, const char *peer, uint8_t id, bool bit)
{
    (void)peer; (void)id; (void)bit;
    return (step == ARQ_NEG_CALL_OUT || step == ARQ_NEG_CALL_TX) && offers_compression;
}

static uint8_t sent_call[ARQ_CONTROL_FRAME_SIZE];
static void keep_sent_call(int mode, int ptype, size_t len, const uint8_t *frame, int rounds)
{
    (void)mode; (void)ptype; (void)rounds;
    memcpy(sent_call, frame, len < sizeof(sent_call) ? len : sizeof(sent_call));
}

/* The compression offer is decided once per CONNECT, under its final id (the
 * encryption offer in), and every CALL asks what was decided and carries it
 * (#506). */
void test_connect_carries_the_compression_offer_in_the_call(void)
{
    for (int on = 0; on <= 1; on++)
    {
        offers_compression = on;
        RESET_FAKE(fake_compression_negotiate);
        RESET_FAKE(fake_crypto_negotiate);
        fake_compression_negotiate_fake.custom_fake = compression_offer;
        fake_crypto_negotiate_fake.return_val = true;
        test_callbacks.compression_negotiate = fake_compression_negotiate;
        test_callbacks.crypto_negotiate = fake_crypto_negotiate;
        arq_fsm_set_callbacks(&test_callbacks);
        arq_fsm_init(&sess);

        snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
        arq_conn.bw = 2300;
        memset(sent_call, 0, sizeof(sent_call));
        fake_send_tx_frame_fake.custom_fake = keep_sent_call;
        arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
        TEST_ASSERT_EQUAL(ARQ_CALL_CRYPTO_OFFER, sess.session_id & ARQ_CALL_CRYPTO_OFFER);

        TEST_ASSERT_EQUAL_HEX8(PACKET_TYPE_ARQ_CALL2, frame_header_packet_type(sent_call[0]));
        TEST_ASSERT_EQUAL(on, arq_protocol_connect_compress(sent_call));
        TEST_ASSERT_EQUAL_INT(2, fake_compression_negotiate_fake.call_count);
        for (unsigned i = 0; i < fake_compression_negotiate_fake.call_count; i++)
        {
            TEST_ASSERT_EQUAL_INT(i ? ARQ_NEG_CALL_TX : ARQ_NEG_CALL_OUT,
                                  fake_compression_negotiate_fake.arg0_history[i]);
            TEST_ASSERT_EQUAL_HEX8(sess.session_id, fake_compression_negotiate_fake.arg2_history[i]);
        }
    }
    fake_compression_negotiate_fake.custom_fake = NULL;
    arq_conn.bw = 0;
    test_callbacks.compression_negotiate = NULL;
    test_callbacks.crypto_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

static void accept_until_fallback(void);

/* #803 review: a caller whose compression models do not allocate, the peer
 * having taken the offer, must end the session at connect -- before it keys a
 * first round of plain blocks at a peer that reads them as compressed (the
 * peer drops the first byte of a block that starts with 0x00: silent
 * corruption). Exercise both partial-allocation cleanup paths. */
static void check_model_failure(int which)
{
    RESET_FAKE(fake_compression_negotiate);
    fake_compression_negotiate_fake.return_val = true;
    test_callbacks.compression_negotiate = fake_compression_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.compress = true;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    fail_model_at = which;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fail_model_at, "the selected allocation was not reached");
    TEST_ASSERT_NOT_NULL_MESSAGE(car_failed(sess.car), "the car did not fail on a missing model");
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_DISCONNECTING, sess.conn_state, "the session was not ended at connect");
}

void test_caller_without_tx_model_closes_at_connect(void) { check_model_failure(1); }
void test_caller_without_rx_model_closes_at_connect(void) { check_model_failure(2); }

/* The callee takes the CALL's compression bit to the negotiation once per
 * session, as it does the encryption bit: a repeat of the CALL is not asked
 * again, so the answer to the first stands (#506, specs/connect). */
void test_compression_offer_of_a_call_is_asked_once(void)
{
    RESET_FAKE(fake_compression_negotiate);
    fake_compression_negotiate_fake.return_val = true;
    test_callbacks.compression_negotiate = fake_compression_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x2C;
    ev.compress = true;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    int ins = 0;
    for (unsigned i = 0; i < fake_compression_negotiate_fake.call_count; i++)
        if (fake_compression_negotiate_fake.arg0_history[i] == ARQ_NEG_CALL_IN)
        {
            ins++;
            TEST_ASSERT_TRUE(fake_compression_negotiate_fake.arg3_history[i]);
        }
    TEST_ASSERT_EQUAL_INT(1, ins);

    accept_until_fallback();
    unsigned asked = fake_compression_negotiate_fake.call_count;
    arq_fsm_dispatch(&sess, &ev);                      /* the same CALL again */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    for (unsigned i = asked; i < fake_compression_negotiate_fake.call_count; i++)
        TEST_ASSERT_NOT_EQUAL(ARQ_NEG_CALL_IN, fake_compression_negotiate_fake.arg0_history[i]);

    test_callbacks.compression_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

/* The caller hears the answer in the ACCEPT, and once the car is up the
 * negotiation is asked whether the session compresses (#506). */
void test_accept_takes_the_compression_answer_and_the_session_asks_once_up(void)
{
    RESET_FAKE(fake_compression_negotiate);
    fake_compression_negotiate_fake.return_val = false;
    test_callbacks.compression_negotiate = fake_compression_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.compress = true;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    bool in = false, up = false;
    for (unsigned i = 0; i < fake_compression_negotiate_fake.call_count; i++)
    {
        if (fake_compression_negotiate_fake.arg0_history[i] == ARQ_NEG_ACCEPT_IN)
        {
            in = true;
            TEST_ASSERT_TRUE(fake_compression_negotiate_fake.arg3_history[i]);
        }
        if (fake_compression_negotiate_fake.arg0_history[i] == ARQ_NEG_SESSION_UP)
            up = true;
    }
    TEST_ASSERT_TRUE(in);
    TEST_ASSERT_TRUE(up);

    test_callbacks.compression_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

/* Incoming CALL from LISTENING transitions to ACCEPTING */
void test_incoming_call_transitions_to_accepting(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
    /* notify_pending should have been called */
    TEST_ASSERT_GREATER_THAN(0, fake_notify_pending_fake.call_count);
}

/* A station listening on a secondary SSID must attribute an incoming CALL that
 * dialed that secondary to the *dialed* callsign, not the primary — so a
 * multi-SSID station reports the SSID the caller actually reached.  The DST is
 * not carried on the wire (only its CRC16), so arq.c resolves which of our
 * callsigns matched and passes it as ev.local_call; this asserts the FSM stores
 * it and surfaces it to the host on both pending and connected.
 * Regression guard for the "-2 SSID dropped" field report. */
void test_incoming_call_records_dialed_secondary(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "W1ABC", CALLSIGN_MAX_SIZE);
    strncpy(ev.local_call,  "KO0OOO-2", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    /* Dialed SSID stored on the session and reported on the pending notice. */
    TEST_ASSERT_EQUAL_STRING("KO0OOO-2", sess.local_call);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("KO0OOO-2", fake_notify_pending_fake.arg1_val);

    /* On the caller's first ACK the callee connects and reports the same SSID. */
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("KO0OOO-2", fake_notify_connected_fake.arg1_val);
    TEST_ASSERT_FALSE(fake_notify_connected_fake.arg2_val);   /* we answered */
}

/* Helper: drive LISTENING -> ACCEPTING via an incoming CALL. */
static void enter_accepting(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* An IRS in ACCEPTING must give up (return to LISTENING) after the ACCEPT
 * retry budget is spent, so it does NOT linger long after the caller stops.
 * Regression guard for the field report where the IRS sat in ACCEPTING ~90 s
 * after the ISS gave up — caused by CALL/ACCEPT slots being inflated to the
 * DATA default (10) at startup; connection-setup slots stay short (4). */
void test_accepting_gives_up_after_budget(void)
{
    enter_accepting();

    /* No further RX_CALL: exhaust the ACCEPT retries. */
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS + 2; i++) {
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
        if (sess.conn_state == ARQ_CONN_LISTENING)
            break;
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* Exhaust our ACCEPT retries: back to LISTENING through the fallback. */
static void accept_until_fallback(void)
{
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS + 2; i++) {
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
        if (sess.conn_state == ARQ_CONN_LISTENING)
            break;
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* The safety net this guards: our ACCEPT retries ran out, but the caller did
 * hear an ACCEPT and is already sending -- its first frame completes the
 * session. */
void test_accept_fallback_completes_on_first_frame(void)
{
    enter_accepting();
    accept_until_fallback();

    RESET_FAKE(fake_notify_connected);
    arq_event_t ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
}

/* The callee answers a session's encryption offer once: a repeat of its CALL,
 * back in the ACCEPT fallback, gets the same answer, like the same nonce --
 * its key or its client's ENCRYPT may have changed since, and the caller may
 * decode an ACCEPT of the first answer still in the air (specs/connect,
 * Agree, Mut_reanswer). */
void test_repeat_call_keeps_the_encryption_answer(void)
{
    RESET_FAKE(fake_crypto_negotiate);
    fake_crypto_negotiate_fake.return_val = true;
    test_callbacks.crypto_negotiate = fake_crypto_negotiate;
    arq_fsm_set_callbacks(&test_callbacks);

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42 | ARQ_CALL_CRYPTO_OFFER;
    ev.crypto = true;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_crypto_negotiate_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_NEG_CALL_IN, fake_crypto_negotiate_fake.arg0_val);
    TEST_ASSERT_TRUE(fake_crypto_negotiate_fake.arg3_val);

    accept_until_fallback();
    unsigned asked = fake_crypto_negotiate_fake.call_count;
    uint16_t nonce = sess.car_nonce;

    arq_fsm_dispatch(&sess, &ev);                      /* the same CALL again */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_HEX16(nonce, sess.car_nonce);    /* the same session */
    for (unsigned i = asked; i < fake_crypto_negotiate_fake.call_count; i++)
        TEST_ASSERT_NOT_EQUAL(ARQ_NEG_CALL_IN, fake_crypto_negotiate_fake.arg0_history[i]);

    test_callbacks.crypto_negotiate = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

/* The caller gave up while we were answering it: its host hung up while it
 * was CALLING, our ACCEPT reached it afterwards, and it answered that stale
 * ACCEPT with a DISCONNECT.  We release the channel at once, as a host
 * DISCONNECT would (K7EK, 2026-11-08 10:43: ignored, a scanning host held
 * 104 s more). */
void test_accepting_releases_on_the_callers_disconnect(void)
{
    enter_accepting();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
}

/* ...but only the caller's DISCONNECT for this call: another session's says
 * nothing about it. */
void test_accepting_keeps_answering_past_another_sessions_disconnect(void)
{
    enter_accepting();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x43;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
}

/* Back in LISTENING after our ACCEPTs ran out, still keyed to the caller: its
 * DISCONNECT ends that wait, so the session's seed stops dropping every
 * other station's frames, and a late frame of it no longer connects. */
void test_accept_fallback_ends_on_the_callers_disconnect(void)
{
    enter_accepting();
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);

    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x43;   /* not this session's: nothing changes */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(sess.accept_fallback);

    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);

    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
}

/* Answer the CALL once (its ACCEPT on the air, ending at t = 1 s), then let
 * the ACCEPT retries run out with no frame of the caller heard: the fallback
 * starts well inside ARQ_ACCEPT_FALLBACK_HOLD_MS of that ACCEPT.  Defined
 * further down; declared here for the hold tests. */
static int accepts_after_guard(void);

static void accept_once_then_fall_back(void)
{
    enter_accepting();
    mock_set_uptime_ms(1000);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    TEST_ASSERT_EQUAL_UINT64(1000, sess.last_tx_end_ms);   /* our ACCEPT's end */
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
}

/* Our ACCEPTs ran out 40-odd s after the last one went out, but a caller that
 * decoded it may be polling us already: the host stays held on PENDING
 * (no CANCELPENDING), so a scanning host does not hop before the connect.
 * On air (VE4KLM <- K7EK, 30 m, 2026-11-23 08:24 and 15:37): CANCELPENDING,
 * then CONNECTED 31 s and 12 s later. */
void test_accept_fallback_holds_the_host_until_the_late_connect(void)
{
    accept_once_then_fall_back();
    TEST_ASSERT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_UINT64(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS, sess.deadline_ms);

    RESET_FAKE(fake_notify_connected);
    arq_event_t ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
}

/* No caller by the hold's end: CANCELPENDING then, once, and the seed stays
 * for the rest of the fallback (a host that does not hop still gets the
 * connect), until the fallback's own end drops it. */
void test_accept_fallback_hold_ends_with_one_cancelpending(void)
{
    accept_once_then_fall_back();

    mock_set_uptime_ms(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    /* The fallback runs on to the caller's watchdog, counted, as the hold
     * is, from our last ACCEPT (t = 1 s): ARQ_CAR_PEER_LOST_MS, 240 s. */
    uint64_t fallback_end = sess.deadline_ms;
    TEST_ASSERT_EQUAL_UINT64(1000 + 240000, fallback_end);

    mock_set_uptime_ms(fallback_end);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
}

/* The event loop clears deadline_ms before dispatch. A delayed pass
 * must not restart the rest of the fallback from the dispatch time.
 * Nor can last_tx_end_ms still be assumed to name the ACCEPT: a stale
 * ACCEPT can have had a DISCONNECT from us in the meantime. */
void test_accept_fallback_late_hold_timer_keeps_original_expiry(void)
{
    accept_once_then_fall_back();
    int opening = sess.peer_tx_mode;
    mock_set_uptime_ms(80000);
    arq_event_t tx = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &tx);

    mock_set_uptime_ms(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS + 5000);
    sess.deadline_ms = UINT64_MAX;
    arq_event_t timer = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &timer);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(opening, sess.peer_tx_mode);
    TEST_ASSERT_EQUAL_INT(sess.floor_mode, arq_fsm_accept_floor(&sess));
    TEST_ASSERT_EQUAL_UINT64(1000 + 240000, sess.deadline_ms);
}

void test_accept_fallback_overdue_hold_expires_in_same_dispatch(void)
{
    accept_once_then_fall_back();
    mock_set_uptime_ms(1000 + 240000);
    sess.deadline_ms = UINT64_MAX;
    arq_event_t timer = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &timer);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(sess.initial_payload_mode, sess.peer_tx_mode);
}

/* ACCEPT retries that outlast the hold (a host's RETRIES 20) end as before:
 * CANCELPENDING at once, nothing held. */
void test_accept_fallback_no_hold_past_the_last_accept(void)
{
    enter_accepting();
    mock_set_uptime_ms(1000);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    int opening = sess.peer_tx_mode;
    mock_set_uptime_ms(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS + 1);
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS + 2 && sess.conn_state != ARQ_CONN_LISTENING; i++) {
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    /* The fallback, too, counts from that ACCEPT (the caller's watchdog,
     * 240 s), not from the retries' end. */
    TEST_ASSERT_EQUAL_INT(opening, sess.peer_tx_mode);
    TEST_ASSERT_EQUAL_INT(sess.floor_mode, arq_fsm_accept_floor(&sess));
    TEST_ASSERT_EQUAL_UINT64(1000 + 240000, sess.deadline_ms);
}

/* No ACCEPT keyed (nothing transmitted): nothing for a caller to have taken,
 * so no hold -- CANCELPENDING at once, as before. */
void test_accept_fallback_no_hold_without_a_keyed_accept(void)
{
    enter_accepting();
    accept_until_fallback();          /* ACCEPTs queued, never TX_COMPLETE */
    TEST_ASSERT_EQUAL_UINT64(0, sess.last_tx_end_ms);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
}

/* The caller's DISCONNECT during the hold: CANCELPENDING, the seed dropped. */
void test_accept_fallback_hold_released_by_the_callers_disconnect(void)
{
    accept_once_then_fall_back();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

/* The host's DISCONNECT (or ABORT) during the hold ends the call it was held
 * for, as in ACCEPTING: CANCELPENDING, and no connect after it. */
void test_accept_fallback_hold_released_by_the_hosts_disconnect(void)
{
    accept_once_then_fall_back();
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);

    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
}

/* LISTEN OFF and a host CONNECT during the hold release it too. */
void test_accept_fallback_hold_released_by_listen_off_and_connect(void)
{
    accept_once_then_fall_back();
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);

    setUp();
    accept_once_then_fall_back();
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "OTHER1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
}

/* A CALL during the hold is answered (PENDING again), the hold handed over to
 * ACCEPTING without a CANCELPENDING in between. */
void test_accept_fallback_hold_hands_over_to_a_new_call(void)
{
    accept_once_then_fall_back();
    int pendings = fake_notify_pending_fake.call_count;
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x51;
    strncpy(ev.remote_call, "OTHER1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(pendings + 1, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
}

/* The session's bandwidth (min(ours, the CALL's), named in our ACCEPT) stays
 * through the fallback, past the hold's CANCELPENDING, for the session a late
 * connect starts: given up there, that session ran at our own bandwidth, on
 * other rungs and another floor than a narrower caller's. */
void test_accept_fallback_keeps_the_session_bandwidth_for_a_late_connect(void)
{
    accept_once_then_fall_back();
    TEST_ASSERT_EQUAL_INT(0, arq_test_session_bw_clears);

    mock_set_uptime_ms(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);   /* the hold ends */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, arq_test_session_bw_clears);

    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, arq_test_session_bw_clears);
}

/* ...and goes once the fallback ends without a session: at its end, on the
 * caller's DISCONNECT, the host's DISCONNECT, or LISTEN OFF. */
void test_accept_fallback_end_gives_the_session_bandwidth_up(void)
{
    accept_once_then_fall_back();
    mock_set_uptime_ms(1000 + ARQ_ACCEPT_FALLBACK_HOLD_MS);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);                       /* hold over */
    mock_set_uptime_ms(sess.deadline_ms);               /* the fallback's end */
    arq_fsm_dispatch(&sess, &ev);                       /* fallback over */
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_INT(1, arq_test_session_bw_clears);

    setUp();
    accept_once_then_fall_back();
    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, arq_test_session_bw_clears);

    setUp();
    accept_once_then_fall_back();
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, arq_test_session_bw_clears);

    setUp();
    accept_once_then_fall_back();
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, arq_test_session_bw_clears);
}

/* A session that has ENDED is not resurrected by a late frame from its peer.
 *
 * The session id survives a teardown, and the rejoin used to key on it alone:
 * a station that gave up on retries and went back to listening, while its peer
 * never noticed and kept sending, rejoined on the peer's next DATA.  The peer
 * then treated it as one unbroken session while this side had been torn down
 * and reconnected -- its in-flight frame gone, its next bytes spliced onto the
 * peer's stream.  Measured on the two-FSM sim (bidirectional, 10 % loss /
 * NVIS): 90 bytes silently missing from a delivered stream. */
void test_ended_session_is_not_resurrected_by_a_late_frame(void)
{
    enter_accepting();
    arq_event_t ev = make_event(ARQ_EV_RX_CAROUSEL);   /* caller's first frame */
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    /* The session ends (the reply out, then its TX_COMPLETE); we are back to
     * listening. */
    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);

    /* A late frame from that session's peer. */
    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id  = 0x42;
    ev.payload_len = 8;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_LISTENING, sess.conn_state,
        "an ended session was resurrected by a late DATA frame");
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
}

/* A fresh RX_CALL while ACCEPTING re-arms the retry budget (so the window
 * stays open while the caller is still calling); the give-up is bounded by
 * the ACCEPT budget measured from the LAST heard CALL. */
void test_accepting_rx_call_rearms_budget(void)
{
    enter_accepting();

    /* Spend the budget down to (but not past) exhaustion. */
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS; i++) {
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    /* Caller still calling -> budget re-armed. */
    arq_event_t call = make_event(ARQ_EV_RX_CALL);
    call.session_id = 0x42;
    strncpy(call.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &call);

    /* Survives another near-full round of retries because of the re-arm. */
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS - 1; i++) {
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(ARQ_ACCEPT_RETRY_SLOTS + i + 2) * 10000);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* A scanning host holds its channel a fixed time per PENDING (BPQ32: six scan
 * intervals), so each repeat of the CALL we answer sends PENDING again; a CALL
 * from another station, which we do not answer, does not.  The repeat goes
 * through notify_pending_again, never notify_pending: the latter resets the
 * connection's addresses, which a host CONNECT may have just written. */
void test_accepting_repeat_call_sends_pending_again(void)
{
    enter_accepting();
    int first = fake_notify_pending_fake.call_count;
    TEST_ASSERT_GREATER_THAN(0, first);

    arq_event_t call = make_event(ARQ_EV_RX_CALL);
    call.session_id = 0x42;
    strncpy(call.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    mock_set_uptime_ms(15000);
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_pending_again_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("REMOTE1", fake_notify_pending_again_fake.arg0_val);
    TEST_ASSERT_EQUAL_INT(first, fake_notify_pending_fake.call_count);

    arq_event_t other = make_event(ARQ_EV_RX_CALL);
    other.session_id = 0x43;
    strncpy(other.remote_call, "OTHER1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &other);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_pending_again_fake.call_count);
    TEST_ASSERT_EQUAL_INT(first, fake_notify_pending_fake.call_count);
}

/* A CALL whose gap has gone is not answered (arq_fsm.c, call_too_late).  On
 * air (K7EK <- N3MEL-7, BW500, 2026-11-13 14:55): an MFSK500 CALL decoded
 * 3.9 s late, while K7EK's ACCEPT to the caller's newer DATAC16 CALL was on
 * the air, drew a second, 26 s ACCEPT straight after the first. */
static arq_event_t call_ev(int mode, uint32_t age_ms)
{
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    ev.rx_snr = 5.0f;
    ev.bw_hz = 2300;
    ev.mode = mode;
    ev.rx_age_ms = age_ms;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    return ev;
}

/* One channel guard on, and the ACCEPT to its end: how many frames went out. */
static int accepts_after_guard(void)
{
    RESET_FAKE(fake_send_tx_frame);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    int sent = fake_send_tx_frame_fake.call_count;
    if (sent) {
        ev = make_event(ARQ_EV_TX_STARTED);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
    }
    return sent;
}

/* Our caller CALLing in another session (its application CONNECTed again:
 * a session id is picked per CONNECT) has left the one we answer.  That CALL
 * is answered, fresh -- its id, a PENDING -- and an ACCEPT goes one guard on,
 * instead of the dead session's ACCEPTs running out first (on air: K7EK <-
 * N3JXB, 2026-11-18 06:06, three CALLs ignored for 3 min).  Another
 * station's CALL is still ignored.  After our ACCEPT's answer window has
 * closed (its TIMER_RETRY fired), not inside it: there the caller's first
 * frames could be on their way
 * (test_accepting_new_session_call_in_accept_window_is_ignored). */
void test_accepting_same_caller_new_session_is_answered(void)
{
    enter_accepting();
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());      /* the old session's ACCEPT */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    int pendings = fake_notify_pending_fake.call_count;

    arq_event_t other = make_event(ARQ_EV_RX_CALL);
    other.session_id = 0x45;
    strncpy(other.remote_call, "OTHER1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &other);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);       /* another station: ignored */
    TEST_ASSERT_EQUAL_INT(pendings, fake_notify_pending_fake.call_count);

    /* The ACCEPT's answer window closes (its TIMER_RETRY): the caller did
     * not take it.  A new session's CALL now is the caller CONNECTing again,
     * not a stale frame, and is answered. */
    arq_event_t window = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &window);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    arq_event_t again = make_event(ARQ_EV_RX_CALL);
    again.session_id = 0x44;
    strncpy(again.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &again);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x44, sess.session_id);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);               /* the old seed dropped */
    TEST_ASSERT_EQUAL_INT(pendings + 1, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());      /* the new session's ACCEPT */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
}

/* A CALL of another session while our ACCEPT's answer window is open is a
 * stale frame, not a redial: the caller may have taken that ACCEPT and its
 * first frames could be on their way, which a switch would drop (the seed).
 * Ignored; the caller's next CALL, outside the window, is answered. */
void test_accepting_new_session_call_in_accept_window_is_ignored(void)
{
    enter_accepting();
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());      /* ACCEPT out, window open */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    int pendings = fake_notify_pending_fake.call_count;

    arq_event_t again = make_event(ARQ_EV_RX_CALL);
    again.session_id = 0x44;
    strncpy(again.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &again);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);       /* not taken for a redial */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);              /* the seed survives */
    TEST_ASSERT_EQUAL_INT(pendings, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);

    /* The window closes; the next CALL of the new session is answered. */
    arq_event_t window = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &window);
    arq_fsm_dispatch(&sess, &again);
    TEST_ASSERT_EQUAL_UINT8(0x44, sess.session_id);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());      /* the new session's ACCEPT */
}

/* The same, decoded late: the age check runs before the switch, so a CALL
 * past its decode bound is never taken as "the caller CONNECTed again". */
void test_accepting_new_session_call_decoded_too_late_is_ignored(void)
{
    enter_accepting();
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    int again = fake_notify_pending_again_fake.call_count;

    arq_event_t stale = call_ev(FREEDV_MODE_DATAC16, 4000);   /* past DATAC16's 1 s */
    stale.session_id = 0x44;
    arq_fsm_dispatch(&sess, &stale);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);       /* the live session kept */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(again + 1, fake_notify_pending_again_fake.call_count);

    /* The caller's next CALL, decoded on time, gets the switch. */
    arq_event_t fresh = call_ev(FREEDV_MODE_DATAC16, 0);
    fresh.session_id = 0x44;
    arq_fsm_dispatch(&sess, &fresh);
    TEST_ASSERT_EQUAL_UINT8(0x44, sess.session_id);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* ...but not while the host's LISTEN OFF waits out the grace period: the host
 * wants the radio back, and the CALL is left for the next listener. */
void test_accepting_new_session_waits_for_deferred_listen_off(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(1010);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);
    int pendings = fake_notify_pending_fake.call_count;

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x44;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);
    TEST_ASSERT_EQUAL_INT(pendings, fake_notify_pending_fake.call_count);
}


void test_accepting_call_decoded_while_keyed_is_not_answered(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = call_ev(FREEDV_MODE_DATAC16, 0);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());          /* the first CALL answered */

    ev = call_ev(FREEDV_MODE_DATAC16, 0);                      /* a repeat: answered */
    arq_fsm_dispatch(&sess, &ev);
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_STARTED);                        /* that ACCEPT on the air */
    arq_fsm_dispatch(&sess, &ev);

    int again = fake_notify_pending_again_fake.call_count;
    ev = call_ev(MERCURY_MODE_MFSK, 3920);                     /* the stale CALL, decoded now */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(again + 1, fake_notify_pending_again_fake.call_count);

    /* One guard on, ours still on the air (as on air: the second ACCEPT was
     * queued at 14:55:44.1 and keyed when the first ended, 14:55:46.8). */
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);   /* no second ACCEPT */
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, accepts_after_guard());
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

void test_accepting_call_decoded_too_late_is_not_answered(void)
{
    enter_accepting();
    (void)accepts_after_guard();
    int again = fake_notify_pending_again_fake.call_count;
    arq_event_t ev = call_ev(MERCURY_MODE_MFSK, 5000);         /* past MFSK's 4.5 s */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(again + 1, fake_notify_pending_again_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, accepts_after_guard());
    ev = call_ev(MERCURY_MODE_MFSK, 0);                        /* the next, on time */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* Late, but within the mode's decode bound: answered as before. */
void test_accepting_call_within_the_decode_bound_is_answered(void)
{
    enter_accepting();
    (void)accepts_after_guard();
    arq_event_t ev = call_ev(MERCURY_MODE_MFSK, 3900);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    ev = call_ev(FREEDV_MODE_DATAC16, 900);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* A first CALL too late to answer: pending (a scanner holds), but the
 * ACCEPT waits for the caller's next CALL. */
void test_listening_late_first_call_waits_for_the_next(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    int pend = fake_notify_pending_fake.call_count;
    ev = call_ev(FREEDV_MODE_DATAC16, 2000);                   /* past OFDM's 1 s */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(pend + 1, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, accepts_after_guard());
    ev = call_ev(FREEDV_MODE_DATAC16, 0);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* A decoded frame from the old caller can be queued behind the new
 * CALL. A carousel event carries no station ID: before the new ACCEPT,
 * there cannot be a frame that completes the new session. Use the
 * reactor's dispatch: test_dispatch would send an ACCEPT for us. */
static void replace_accept_fallback(arq_event_t ev)
{
    accept_once_then_fall_back();
    uint16_t old = sess.crc_seed;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(ev.session_id, sess.session_id);
    TEST_ASSERT_EQUAL_STRING(ev.remote_call, sess.remote_call);
    TEST_ASSERT_EQUAL_STRING(ev.local_call, sess.local_call);
    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.rx_frame_seed = old;
    ev.payload_len = 8;
    arq_fsm_dispatch_ends_listening(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT16(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_NOT_EQUAL(old, sess.crc_seed);
    /* Another old frame can surface after the new ACCEPT, too. */
    uint64_t deadline = sess.deadline_ms;
    uint64_t last = sess.last_rx_ms;
    mock_set_uptime_ms(80000);
    arq_fsm_dispatch_ends_listening(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT64(last, sess.last_rx_ms);
    ev.rx_frame_seed = sess.crc_seed;
    arq_fsm_dispatch_ends_listening(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_STRING(sess.remote_call, fake_notify_connected_fake.arg0_val);
}

void test_fallback_new_caller_waits_for_its_own_accept(void)
{
    arq_event_t ev = call_ev(FREEDV_MODE_DATAC16, 0);
    strncpy(ev.remote_call, "OTHER1", CALLSIGN_MAX_SIZE);
    replace_accept_fallback(ev);
}

void test_fallback_redial_waits_for_its_own_accept(void)
{
    arq_event_t ev = call_ev(FREEDV_MODE_DATAC16, 0);
    ev.session_id++;
    replace_accept_fallback(ev);
}

void test_fallback_new_local_call_waits_for_its_own_accept(void)
{
    arq_event_t ev = call_ev(FREEDV_MODE_DATAC16, 0);
    strncpy(ev.local_call, "KO0OOO-2", CALLSIGN_MAX_SIZE);
    replace_accept_fallback(ev);
}

void test_accepting_redial_on_a_different_local_call_is_not_a_repeat(void)
{
    enter_accepting();
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    arq_event_t ev = call_ev(FREEDV_MODE_DATAC16, 0);
    strncpy(ev.local_call, "KO0OOO-2", CALLSIGN_MAX_SIZE);
    /* While the original ACCEPT can be answered, keep it. */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, accepts_after_guard());
    /* Outside that window, answer the station it actually called. */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_STRING(ev.local_call, sess.local_call);
    TEST_ASSERT_EQUAL_UINT16(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* A repeat of the very same call is different: that caller can have
 * heard the first ACCEPT and its first round can complete the session. */
void test_fallback_repeat_keeps_the_first_accept(void)
{
    accept_once_then_fall_back();
    uint16_t seed = sess.crc_seed;
    arq_event_t ev = call_ev(FREEDV_MODE_DATAC16, 0);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.rx_frame_seed = seed;
    ev.payload_len = 8;
    arq_fsm_dispatch_ends_listening(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* A CALL decoded too late earns no ACCEPT. It must not move the
 * fallback to a carrier or caller we never answered. */
void test_fallback_keeps_the_answer_across_a_late_call(void)
{
    accept_once_then_fall_back();
    int carrier = sess.call_rx_mode;
    int rx = sess.peer_tx_mode;
    uint16_t seed = sess.crc_seed;
    uint64_t deadline = sess.deadline_ms;
    unsigned pending = fake_notify_pending_fake.call_count;
    arq_event_t ev = call_ev(MERCURY_MODE_MFSK_N32, UINT32_MAX);
    for (int i = 0; i < 2; i++) {
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(carrier, sess.call_rx_mode);
        TEST_ASSERT_EQUAL_INT(rx, sess.peer_tx_mode);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
        TEST_ASSERT_TRUE(sess.accept_fallback);
        TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
        TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
        TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
        TEST_ASSERT_EQUAL_INT(pending, fake_notify_pending_fake.call_count);
        ev.session_id++;
    }
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.rx_frame_seed = seed;
    ev.payload_len = 8;
    arq_fsm_dispatch_ends_listening(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* Connection-setup slots must stay short by default so a failed connect and
 * its mirror ACCEPT window give up quickly. */
void test_default_call_accept_slots_are_short(void)
{
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_RETRY_SLOTS_DEFAULT,   ARQ_CALL_RETRY_SLOTS);
    TEST_ASSERT_EQUAL_INT(ARQ_ACCEPT_RETRY_SLOTS_DEFAULT, ARQ_ACCEPT_RETRY_SLOTS);
    TEST_ASSERT_TRUE(ARQ_ACCEPT_RETRY_SLOTS <= 4);
}

/* RETRIES N raises the fast CALL count to N/2 (#442); 0 restores defaults. */
void test_retries_scale_fast_call_slots(void)
{
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_FAST_SLOTS_DEFAULT, ARQ_CALL_FAST_SLOTS);
    arq_protocol_set_call_fast_slots(8);
    TEST_ASSERT_EQUAL_INT(4, ARQ_CALL_FAST_SLOTS);
    arq_protocol_set_call_fast_slots(20);   /* capped: the floor CALL comes no later */
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_FAST_SLOTS_MAX, ARQ_CALL_FAST_SLOTS);
    TEST_ASSERT_EQUAL_INT(4, ARQ_CALL_FAST_SLOTS);
    arq_protocol_set_call_fast_slots(3);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_FAST_SLOTS_DEFAULT, ARQ_CALL_FAST_SLOTS);
    arq_protocol_set_call_fast_slots(0);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_FAST_SLOTS_DEFAULT, ARQ_CALL_FAST_SLOTS);
}

/* RX_ACCEPT from CALLING transitions to CONNECTED */
void test_accept_transitions_to_connected(void)
{
    /* LISTEN + CONNECT */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    /* Simulate ACCEPT received */
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_connected_fake.call_count);
    TEST_ASSERT_TRUE(fake_notify_connected_fake.arg2_val);    /* we called */
}

/* The station called answers from a protocol minor we do not connect to
 * (arq.c: RX_ACCEPT_OLD): the call ends at once, the host told, and no more
 * CALLs go -- each kept an old gateway answering and its scanner held (on
 * air, KG9NI -> K7EK 2026-11-29: 18 ACCEPTs ignored over three calls). */
void test_old_minor_accept_ends_the_call(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    ev = make_event(ARQ_EV_RX_ACCEPT_OLD);
    ev.session_id = sess.session_id;
    ev.car_called_crc = arq_protocol_callsign_crc16("DST1");
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    mock_set_uptime_ms(time_now_ms() + 60000);           /* no CALL comes due */
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

/* ...but only one that answers this call: another session's, or one from a
 * station we did not call, changes nothing. */
void test_old_minor_accept_of_another_call_is_ignored(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_ACCEPT_OLD);
    ev.session_id = (uint8_t)(sess.session_id ^ 0x02);
    ev.car_called_crc = arq_protocol_callsign_crc16("DST1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    ev = make_event(ARQ_EV_RX_ACCEPT_OLD);
    ev.session_id = sess.session_id;
    ev.car_called_crc = arq_protocol_callsign_crc16("OTHER1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
}

static void cancel_outgoing_call(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_GREATER_THAN(0, sess.call_sends_done);
    uint8_t sid = sess.session_id;
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(sid, sess.session_id);
}

/* A stale ACCEPT (the host gave up the call while the callee's ACCEPT was on
 * the air) is answered with a DISCONNECT one reply guard later, like every
 * other answer, not keyed over the callee's PTT-OFF.  On air (VE4KLM -> K7EK,
 * 2026-11-25 10:36:59Z) the DISCONNECT went 10 ms after the decode and K7EK
 * never heard it. */
void test_stale_accept_disconnect_waits_the_reply_guard(void)
{
    cancel_outgoing_call();
    unsigned sent = fake_send_tx_frame_fake.call_count;
    uint64_t now = time_now_ms();
    arq_event_t ev = make_event(ARQ_EV_RX_ACCEPT);               /* the callee's ACCEPT, late */
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);   /* nothing keyed yet */
    TEST_ASSERT_EQUAL_UINT64(now + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);

    mock_set_uptime_ms(now + ARQ_CHANNEL_GUARD_MS);
    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(sent + 1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(PACKET_TYPE_ARQ_CONTROL, fake_send_tx_frame_fake.arg0_val);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + car_keydown_ms(sess.control_mode) + ARQ_CHANNEL_GUARD_MS,
                             sess.deadline_ms);
}

void test_stale_accept_must_name_the_station_called(void)
{
    cancel_outgoing_call();
    unsigned sent = fake_send_tx_frame_fake.call_count;
    arq_event_t ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.car_called_crc = arq_protocol_callsign_crc16("OTHER");
    TEST_ASSERT_NOT_EQUAL(arq_protocol_callsign_crc16(sess.remote_call), ev.car_called_crc);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

void test_stale_accept_twice_still_waits_for_one_guard(void)
{
    cancel_outgoing_call();
    unsigned sent = fake_send_tx_frame_fake.call_count;
    arq_event_t ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    uint64_t slot = sess.deadline_ms;
    mock_set_uptime_ms(slot - 1);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(slot, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
    mock_set_uptime_ms(slot);
    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(sent + 1, fake_send_tx_frame_fake.call_count);
}

static void queue_late_reply(void)
{
    cancel_outgoing_call();
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
}

void test_stale_accept_waits_for_queued_reply_to_air(void)
{
    queue_late_reply();
    uint64_t aired = sess.deadline_ms;
    TEST_ASSERT_TRUE(aired != UINT64_MAX);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(aired, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_finished(&sess), "station ID waits for the queued reply");

    /* Completion alone suffices. Another ACCEPT after that may mean
     * the callee missed our answer: it is owed another one. */
    arq_event_t done = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &done);
    TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

void test_listen_toggle_does_not_unqueue_the_late_reply(void)
{
    queue_late_reply();
    uint64_t aired = sess.deadline_ms;
    TEST_ASSERT_TRUE(aired != UINT64_MAX);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    mock_set_uptime_ms(time_now_ms() + 1);
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(aired, sess.deadline_ms);
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(aired, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
}

void test_stale_accept_queue_hold_has_a_backstop(void)
{
    queue_late_reply();
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
    mock_set_uptime_ms(time_now_ms() + car_keydown_ms(sess.control_mode) + ARQ_CHANNEL_GUARD_MS);
    TEST_ASSERT_TRUE_MESSAGE(arq_fsm_finished(&sess), "no TX events must not hold the station forever");
}

void test_stale_accept_cannot_rearm_under_a_keyed_reply(void)
{
    queue_late_reply();
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

void test_stale_accept_does_not_interrupt_accept_fallback(void)
{
    enter_accepting();
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    uint64_t end = sess.deadline_ms;
    arq_event_t ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_UINT64(end, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

void test_taking_an_incoming_call_retires_the_outgoing_call(void)
{
    cancel_outgoing_call();
    enter_accepting();
    accept_until_fallback();
    arq_event_t end = make_event(ARQ_EV_RX_DISCONNECT);
    end.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &end);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(sent, fake_send_tx_frame_fake.call_count);
}

/* An ACCEPT of another session in LISTENING is not ours: no DISCONNECT. */
void test_foreign_accept_in_listening_is_ignored(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = (uint8_t)(sess.session_id + 1);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
}

/* The connect is logged on the carrier the ACCEPT came on, not the control
 * mode: N3JXB's log said DATAC16 for an ACCEPT decoded on MFSK. */
void test_caller_records_the_accept_carrier(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.mode = MERCURY_MODE_MFSK;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, timing.connect_mode);
}

/* ...and on the callee, the carrier its ACCEPT went on. */
void test_callee_records_the_accept_carrier(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    ev.mode = MERCURY_MODE_MFSK;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, timing.connect_mode);
}

/* An outgoing call does not inherit the callsign the last incoming CALL
 * dialed: it fed the next outgoing call's retry rank, while the CALL itself
 * goes out from the primary. */
void test_connect_clears_the_dialed_callsign(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "W1ABC", CALLSIGN_MAX_SIZE);
    strncpy(ev.local_call,  "KO0OOO-2", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_STRING("KO0OOO-2", sess.local_call);

    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("", sess.local_call);
}

/* The busy detector is muted while the link has a peer (modem.c), and that
 * includes the teardown: in DISCONNECTING the energy is still the peer, and a
 * BUSY there held our DISCONNECT frame up to the deferral cap.  Before the
 * link exists (CALLING, ACCEPTING) BUSY still counts: it is the listen before
 * a call. */
void test_peer_states_are_connected_and_disconnecting(void)
{
    TEST_ASSERT_TRUE(arq_conn_state_has_peer(ARQ_CONN_CONNECTED));
    TEST_ASSERT_TRUE(arq_conn_state_has_peer(ARQ_CONN_DISCONNECTING));
    TEST_ASSERT_FALSE(arq_conn_state_has_peer(ARQ_CONN_DISCONNECTED));
    TEST_ASSERT_FALSE(arq_conn_state_has_peer(ARQ_CONN_LISTENING));
    TEST_ASSERT_FALSE(arq_conn_state_has_peer(ARQ_CONN_CALLING));
    TEST_ASSERT_FALSE(arq_conn_state_has_peer(ARQ_CONN_ACCEPTING));
}

/* The host's CONNECT queued behind an incoming CALL: the CALL is answered
 * first (PENDING, which resets arq.c's addresses), then the CONNECT aborts it
 * and places our call.  That call's CONNECTED must say we called; arq.c used
 * to infer the side from the addresses the PENDING had just cleared, and
 * reported the session backwards. */
void test_connect_behind_incoming_call_connects_as_caller(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "W1ABC", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_pending_fake.call_count);

    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("DST1", fake_notify_connected_fake.arg0_val);
    TEST_ASSERT_TRUE(fake_notify_connected_fake.arg2_val);
}

/* A connect that got through only on MFSK starts the session deaf to the
 * control mode, on the floor, whatever its SNR says: under a Doppler spread
 * no OFDM mode decodes, and a session the SNR started on DATAC1 sent its
 * first round into a callee that never heard it (Go harness, ccir-flutter,
 * itur-ld/-hm/-hd: 0 bytes).  The same CALL on the control mode does not. */
void test_mfsk_only_connect_starts_deaf_on_the_floor(void)
{
    for (int mfsk = 0; mfsk <= 1; mfsk++) {
        arq_fsm_init(&sess);
        arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_RX_CALL);
        ev.session_id = 0x42;
        ev.rx_snr = 10.0f;
        ev.mode = mfsk ? MERCURY_MODE_MFSK : FREEDV_MODE_DATAC16;
        strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
        TEST_ASSERT_EQUAL(mfsk, sess.car_ctl_deaf);
        if (mfsk) TEST_ASSERT_EQUAL_INT(0, sess.car_rx_level);
        else      TEST_ASSERT_GREATER_THAN(0, sess.car_rx_level);

        arq_fsm_init(&sess);
        ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        if (mfsk) sess.call_carrier = MERCURY_MODE_MFSK;   /* the CALLs escalated */
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        ev.rx_snr = 10.0f;
        ev.mode = mfsk ? MERCURY_MODE_MFSK : FREEDV_MODE_DATAC16;
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL(mfsk, sess.car_ctl_deaf);
        if (mfsk) TEST_ASSERT_EQUAL_INT(0, sess.car_rx_level);
        else      TEST_ASSERT_GREATER_THAN(0, sess.car_rx_level);
    }
}

/* An MFSK ACCEPT to a CALL on the control mode is the callee's answer to a
 * repeat (accept_carrier): it decoded our control-mode CALLs, and one ACCEPT
 * of its was lost.  The SNR decides deafness, not the carrier. */
void test_floor_accept_to_a_control_mode_call_is_not_deafness(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(mercury_mode_is_mfsk(sess.call_carrier));
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.rx_snr = 10.0f;
    ev.mode = MERCURY_MODE_MFSK;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_FALSE(sess.car_ctl_deaf);
    TEST_ASSERT_GREATER_THAN(0, sess.car_rx_level);
}

/* A connect frame decoded on the control mode puts control on MFSK below
 * the carousel's own line, ARQ_SNR_CTL_DEAF_ON_DB (-7.5 dB), not DATAC15's
 * cliff (-7): it has just shown the control mode gets through, and the
 * carousel's first reading then agrees with it (#711).  A frame on any other
 * mode keeps DATAC15's line.  Both ends, the callee at the CALL and the
 * caller at the ACCEPT. */
static bool connect_deaf_at(bool callee, float snr, int mode, const char *env)
{
    arq_fsm_init(&sess);
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    if (callee) {
        ev = make_event(ARQ_EV_RX_CALL);
        ev.session_id = 0x42;
        strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    } else {
        ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    }
    ev.rx_snr = snr;
    ev.mode = mode;
    if (env) setenv("MERCURY_CONNECT_DEAF_DB", env, 1);
    arq_fsm_dispatch(&sess, &ev);
    unsetenv("MERCURY_CONNECT_DEAF_DB");   /* before any assertion can jump out */
    TEST_ASSERT_EQUAL_INT(callee ? ARQ_CONN_ACCEPTING : ARQ_CONN_CONNECTED, sess.conn_state);
    return sess.car_ctl_deaf;
}

void test_accept_reports_a_call_at_zero_db(void)
{
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
    arq_conn.bw = 2300;
    connect_deaf_at(true, 0.0f, FREEDV_MODE_DATAC16, NULL);
    RESET_FAKE(fake_send_tx_frame);
    fake_send_tx_frame_fake.custom_fake = keep_sent_call;
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    arq_accept_t acc;
    TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(sent_call, sizeof(sent_call), &acc));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, acc.call_snr_db);
}

void test_control_mode_connect_goes_deaf_at_the_carousels_line(void)
{
    TEST_ASSERT_EQUAL_FLOAT(-7.0f, ARQ_SNR_MIN_DATAC15_DB);   /* the lines below follow it */
    TEST_ASSERT_EQUAL_FLOAT(-7.5f, ARQ_SNR_CTL_DEAF_ON_DB);
    for (int callee = 0; callee <= 1; callee++) {
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, NULL));
        TEST_ASSERT_TRUE(connect_deaf_at(callee, -7.7f, FREEDV_MODE_DATAC16, NULL));
        /* the A/B line, and values it ignores */
        TEST_ASSERT_TRUE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, "-7"));
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.7f, FREEDV_MODE_DATAC16, "-8"));
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, "-5"));     /* >= OFF */
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, "-12"));    /* < -10 */
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, "-7x"));
        TEST_ASSERT_FALSE(connect_deaf_at(callee, -7.3f, FREEDV_MODE_DATAC16, "x"));
    }
}

/* A frame on another mode keeps DATAC15's line: an MFSK ACCEPT to a CALL on
 * the control mode (the callee's answer to a repeat, fsm_calling) at -7.3 dB
 * puts control on MFSK, as before. */
void test_non_control_mode_connect_keeps_datac15s_line(void)
{
    arq_fsm_init(&sess);
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(mercury_mode_is_mfsk(sess.call_carrier));
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.rx_snr = -7.3f;
    ev.mode = MERCURY_MODE_MFSK;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_TRUE(sess.car_ctl_deaf);
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, arq_protocol_connect_deaf_db(MERCURY_MODE_MFSK, NULL));
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_CTL_DEAF_ON_DB, arq_protocol_connect_deaf_db(ARQ_CONTROL_MODE_FAST, NULL));
}

/* The callee's carrier for each ACCEPT: the first on the CALL's; a repeat on
 * the control mode on the floor (the caller heard none of ours there: on air
 * 2026-10-21, 0 of 3 DATAC16 ACCEPTs, every MFSK one); the next such repeat
 * on the control mode again, so that a floor ACCEPT the caller keyed over
 * costs one round, not the connect; an MFSK CALL on MFSK. */
static int answer_mode(int call_mode)
{
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    ev.rx_snr = 5.0f;
    ev.bw_hz = 2300;
    ev.mode = call_mode;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_TIMER_RETRY);          /* one channel guard later */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    return fake_send_tx_frame_fake.arg1_val;
}

void test_narrow_listener_answers_short_control_on_datac16(void)
{
    extern int arq_test_session_bw_hz;
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    arq_test_session_bw_hz = ARQ_BANDWIDTH_NARROW_HZ;
    int mode = answer_mode(ARQ_CONTROL_MODE_FAST);
    arq_test_session_bw_hz = ARQ_BANDWIDTH_FULL_HZ;
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, mode);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, sess.call_rx_mode);   /* what the connect log names */
}

void test_repeat_on_control_mode_is_answered_on_the_floor(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, answer_mode(FREEDV_MODE_DATAC16));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK,   answer_mode(FREEDV_MODE_DATAC16));
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, answer_mode(FREEDV_MODE_DATAC16));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK,   answer_mode(MERCURY_MODE_MFSK));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* Wider than 500 Hz, the caller adds the 500 Hz MFSK after its floor CALL:
 * the floor, then the 500 Hz MFSK twice.  At 500 Hz its floor is that MFSK
 * already, and the rotation is the floor and the control mode. */
void test_wide_caller_also_calls_on_the_500_hz_mfsk(void)
{
    static const int wide[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK,
                                MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK,
                                MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK_N32 };
    static const int narrow[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK_N32,
                                  FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK_N32, FREEDV_MODE_DATAC16 };
    sess.control_mode = FREEDV_MODE_DATAC16;
    int bws[] = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_TACTICAL_HZ };
    for (size_t b = 0; b < 2; b++) {
        arq_conn.bw = bws[b];
        for (int i = 0; i < (int)(sizeof(wide) / sizeof(wide[0])); i++) {
            sess.call_sends_done = i;
            TEST_ASSERT_EQUAL_INT(wide[i], arq_call_carrier(&sess));
        }
    }
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    for (int i = 0; i < (int)(sizeof(narrow) / sizeof(narrow[0])); i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(narrow[i], arq_call_carrier(&sess));
    }
    /* A station that transmits only MFSK has no control-mode CALLs: wide,
     * the floor and the 500 Hz MFSK twice from the first; narrow, its floor. */
    atomic_store(&arq_tx_mfsk_only, 1);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    for (int i = 0; i < 6; i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(wide[i + ARQ_CALL_FAST_SLOTS], arq_call_carrier(&sess));
    }
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    for (int i = 0; i < 4; i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, arq_call_carrier(&sess));
    }
    atomic_store(&arq_tx_mfsk_only, 0);
    arq_conn.bw = 0;
}

/* arq:call_mfsk500 off: wider than 500 Hz, the CALLs after the fast ones are
 * the floor and the control mode in turn, as in 1.9.24 -- none on the 500 Hz
 * MFSK, which a scanning callee never catches.  At 500 Hz nothing changes. */
void test_call_mfsk500_off_alternates_floor_and_control_mode(void)
{
    static const int wide[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK,
                                FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK, FREEDV_MODE_DATAC16,
                                MERCURY_MODE_MFSK, FREEDV_MODE_DATAC16 };
    static const int narrow[] = { FREEDV_MODE_DATAC16, FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK_N32,
                                  FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK_N32, FREEDV_MODE_DATAC16 };
    arq_protocol_set_call_mfsk500(false);
    sess.control_mode = FREEDV_MODE_DATAC16;
    int bws[] = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_TACTICAL_HZ };
    for (size_t b = 0; b < 2; b++) {
        arq_conn.bw = bws[b];
        for (int i = 0; i < (int)(sizeof(wide) / sizeof(wide[0])); i++) {
            sess.call_sends_done = i;
            TEST_ASSERT_EQUAL_INT(wide[i], arq_call_carrier(&sess));
        }
    }
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    for (int i = 0; i < (int)(sizeof(narrow) / sizeof(narrow[0])); i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(narrow[i], arq_call_carrier(&sess));
    }
    /* A station that transmits only MFSK: wide, its floor every time. */
    atomic_store(&arq_tx_mfsk_only, 1);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    for (int i = 0; i < 6; i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, arq_call_carrier(&sess));
    }
    atomic_store(&arq_tx_mfsk_only, 0);
    arq_conn.bw = 0;
}

/* arq:call_scanning (#807): the control mode, every 8th CALL on the
 * bandwidth's floor, none of a wider caller's on the 500 Hz MFSK. */
void test_call_scanning_carriers(void)
{
    arq_protocol_set_call_scanning(true);
    sess.control_mode = FREEDV_MODE_DATAC16;
    static const int bws[]    = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_TACTICAL_HZ, ARQ_BANDWIDTH_NARROW_HZ };
    static const int floors[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    for (size_t b = 0; b < 3; b++) {
        arq_conn.bw = bws[b];
        for (int i = 0; i < 24; i++) {
            sess.call_sends_done = i;
            TEST_ASSERT_EQUAL_INT(i % 8 == 7 ? floors[b] : FREEDV_MODE_DATAC16, arq_call_carrier(&sess));
        }
        /* A station that transmits only MFSK: its floor every time. */
        atomic_store(&arq_tx_mfsk_only, 1);
        for (int i = 0; i < 24; i++) {
            sess.call_sends_done = i;
            TEST_ASSERT_EQUAL_INT(floors[b], arq_call_carrier(&sess));
        }
        atomic_store(&arq_tx_mfsk_only, 0);
    }
    arq_conn.bw = 0;
}

/* Runs an unanswered call to its end: the wait set after each CALL's end, in
 * ms, into waits.  Returns the CALLs keyed. */
static int run_unanswered_call(uint64_t *waits, int max)
{
    arq_protocol_set_call_max_s(0);
    atomic_store(&arq_retry_stagger_ms, 0);
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    int n = 0;
    while (sess.conn_state == ARQ_CONN_CALLING && n < max) {
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
        waits[n++] = sess.deadline_ms - time_now_ms();
        ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
    }
    atomic_store(&arq_retry_stagger_ms, ARQ_RETRY_STAGGER_MS_DEFAULT);
    arq_protocol_set_call_max_s(ARQ_CALL_MAX_S_DEFAULT);
    return n;
}

/* ...5 and 7 s apart in turn, but the floor CALL has the floor's wait before
 * it as well as after it, or it meets a floor ACCEPT the caller did not
 * catch (conn_bench asym:-4:-9, 24 of 40 calls lost).  And 16 CALLs at the
 * default RETRIES, where 5 at this rate would be over in 45 s. */
void test_call_scanning_cadence_and_count(void)
{
    uint64_t w[40];
    arq_protocol_set_call_scanning(true);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    TEST_ASSERT_EQUAL_INT(16, run_unanswered_call(w, 40));
    for (int i = 0; i < 16; i++)
        TEST_ASSERT_UINT64_WITHIN(50, i % 8 >= 6 ? 24000 : i % 2 ? 7000 : 5000, w[i]);
    arq_conn.bw = 0;
}

/* A station that transmits only MFSK has no control-mode CALL to follow
 * quickly: the floor's wait after every one, from the first (specs/connect,
 * ConnectCarrier_scan_cmfsk). */
void test_call_scanning_mfsk_only_cadence(void)
{
    uint64_t w[40];
    arq_protocol_set_call_scanning(true);
    atomic_store(&arq_tx_mfsk_only, 1);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    int n = run_unanswered_call(w, 40);
    atomic_store(&arq_tx_mfsk_only, 0);
    arq_conn.bw = 0;
    TEST_ASSERT_EQUAL_INT(16, n);
    for (int i = 0; i < n; i++)
        TEST_ASSERT_UINT64_WITHIN(50, 24000, w[i]);
}

/* The 16 CALLs are what a call may send; call_max_s (300 s) can end it first.
 * Unanswered calls on a clock that runs through every keydown and wait, with
 * the default cap and stagger: docs/TNC.md, "Calling a scanning gateway". */
static int calls_in_airtime(const char *me, int bw, bool mfsk_only)
{
    arq_fsm_init(&sess);
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", me);
    sess.control_mode = FREEDV_MODE_DATAC16;
    arq_conn.bw = bw;
    atomic_store(&arq_tx_mfsk_only, mfsk_only ? 1 : 0);
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    int n = 0;
    while (sess.conn_state == ARQ_CONN_CALLING && n < 40) {
        n++;
        const arq_mode_timing_t *tm = arq_protocol_mode_timing(sess.call_carrier);
        mock_set_uptime_ms(time_now_ms() + (uint64_t)(tm->frame_duration_s * 1000.0f));
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
    }
    atomic_store(&arq_tx_mfsk_only, 0);
    arq_conn.bw = 0;
    return n;
}

void test_call_scanning_count_under_call_max_s(void)
{
    arq_protocol_set_call_scanning(true);
    /* Either side of the retry stagger, which the callsigns' order decides. */
    static const char *const me[] = { "A0AAA", "Z9ZZZ" };
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL_INT(16, calls_in_airtime(me[i], ARQ_BANDWIDTH_FULL_HZ, false));
        TEST_ASSERT_EQUAL_INT(16, calls_in_airtime(me[i], ARQ_BANDWIDTH_NARROW_HZ, false));
        TEST_ASSERT_EQUAL_INT(8, calls_in_airtime(me[i], ARQ_BANDWIDTH_FULL_HZ, true));
        TEST_ASSERT_EQUAL_INT(5, calls_in_airtime(me[i], ARQ_BANDWIDTH_NARROW_HZ, true));
    }
}

void test_call_scanning_yields_to_callint_and_longer_retries(void)
{
    uint64_t w[40];
    arq_protocol_set_call_scanning(true);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    atomic_store(&arq_callint_override_s, 10.0f);
    atomic_store(&arq_call_retry_slots, 20);
    int n = run_unanswered_call(w, 40);
    atomic_store(&arq_callint_override_s, 0.0f);
    atomic_store(&arq_call_retry_slots, ARQ_CALL_RETRY_SLOTS_DEFAULT);
    arq_conn.bw = 0;
    TEST_ASSERT_EQUAL_INT(21, n);
    for (int i = 0; i < n; i++)
        TEST_ASSERT_UINT64_WITHIN(50, 10000, w[i]);
}

/* A wider session connected on the 500 Hz MFSK keeps it as its floor, at
 * both ends: the caller from the ACCEPT's carrier, the callee from its own.
 * Connected on anything else, the floor is the bandwidth's. */
void test_connect_on_the_500_hz_mfsk_is_the_deep_floor(void)
{
    for (int deep = 0; deep <= 1; deep++) {
        arq_fsm_init(&sess);
        snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        sess.call_carrier = deep ? MERCURY_MODE_MFSK_N32 : MERCURY_MODE_MFSK;
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        ev.rx_snr = -14.0f;
        ev.bw_hz = ARQ_BANDWIDTH_FULL_HZ;
        ev.mode = sess.call_carrier;
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL_INT(deep ? MERCURY_MODE_MFSK_N32 : MERCURY_MODE_MFSK, sess.floor_mode);
        TEST_ASSERT_EQUAL_INT(deep ? MERCURY_MODE_MFSK_N32 : MERCURY_MODE_MFSK,
                              car_session_level_mode(sess.car, 0));
        TEST_ASSERT_EQUAL_INT(car_bw_level_mode(ARQ_BANDWIDTH_FULL_HZ, 1),
                              car_session_level_mode(sess.car, 1));
    }
    arq_fsm_init(&sess);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;     /* the callee's: answer_mode's CALLs say 2300 */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, answer_mode(MERCURY_MODE_MFSK_N32));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, sess.floor_mode);
    /* A repeat on the control mode after that answer goes on the bandwidth's
     * floor, and the floor follows the ACCEPT.  This pins accept_carrier's
     * code path; a wide caller does not send this sequence (its control-mode
     * CALLs come before any 500 Hz one). */
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, answer_mode(FREEDV_MODE_DATAC16));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, sess.floor_mode);
    arq_conn.bw = 0;
}

/* arq:short_connect: one CALL on the control mode, then the short connect
 * frames, then the normal ones for a callee that does not hear them, each once
 * so that 5 CALLs go through them all.  At 500 Hz (and wider with
 * arq:call_mfsk500 off): the floor's short frame twice, the floor, the control
 * mode.  Off (the other tests here), as before. */
void test_short_connect_calls_on_the_short_frames_first(void)
{
    const int SC = MERCURY_MODE_MFSK_SC, NSC = MERCURY_MODE_MFSK_N32_SC,
              FL = MERCURY_MODE_MFSK, N32 = MERCURY_MODE_MFSK_N32, CTL = FREEDV_MODE_DATAC16;
    const int one[] = { CTL, SC, NSC, FL, N32, SC, NSC };
    const int narrow[] = { CTL, NSC, NSC, N32, CTL, NSC, NSC };
    const int no500[] = { CTL, SC, SC, FL, CTL, SC };
    sess.control_mode = CTL;
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&arq_short_connect));   /* off unless asked */
    arq_protocol_set_short_connect(true);
    sess.tx_retries_left = 6;  /* enough slots to test the full rotation */
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    for (int i = 0; i < (int)(sizeof(one) / sizeof(one[0])); i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(one[i], arq_call_carrier(&sess));
    }
    arq_conn.bw = ARQ_BANDWIDTH_NARROW_HZ;
    for (int i = 0; i < (int)(sizeof(narrow) / sizeof(narrow[0])); i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(narrow[i], arq_call_carrier(&sess));
    }
    arq_protocol_set_call_mfsk500(false);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    for (int i = 0; i < (int)(sizeof(no500) / sizeof(no500[0])); i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(no500[i], arq_call_carrier(&sess));
    }
    arq_protocol_set_call_mfsk500(true);
    /* A station that transmits only MFSK: no control-mode CALLs. */
    atomic_store(&arq_tx_mfsk_only, 1);
    for (int i = 0; i < 6; i++) {
        sess.call_sends_done = i;
        TEST_ASSERT_EQUAL_INT(one[i + 1], arq_call_carrier(&sess));
    }
    atomic_store(&arq_tx_mfsk_only, 0);
    arq_conn.bw = 0;
}

/* A short CALL is answered once on its own short frame, and the session
 * runs on the floor of that frame's geometry: the 1 kHz floor after the 1 kHz short frame, the
 * 500 Hz one after the 500 Hz short frame -- at both ends. */
void test_short_connect_frames_answer_on_themselves_and_set_the_floor(void)
{
    const int sc[2] = { MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC };
    const int fl[2] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    for (int k = 0; k < 2; k++) {
        arq_fsm_init(&sess);
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(sc[k], answer_mode(sc[k]));
        TEST_ASSERT_EQUAL_INT(14, (int)fake_send_tx_frame_fake.arg2_val);   /* not padded */
        TEST_ASSERT_EQUAL_INT(fl[k], sess.floor_mode);
        /* the caller, from the ACCEPT's carrier */
        arq_fsm_init(&sess);
        snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
        arq_protocol_set_short_connect(true);
        ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        sess.call_carrier = sc[k];
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        ev.rx_snr = -12.0f;
        ev.bw_hz = ARQ_BANDWIDTH_FULL_HZ;
        ev.mode = sc[k];
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL_INT(fl[k], sess.floor_mode);
        TEST_ASSERT_EQUAL_INT(fl[k], car_session_level_mode(sess.car, 0));
        arq_protocol_set_short_connect(false);
    }
    arq_conn.bw = 0;
}

/* The 1 kHz short frame decodes where the 1 kHz floor does not: a CALL read at
 * ARQ_SC_DEEP_FLOOR_DB or below puts the session on the 500 Hz floor, at both
 * ends, by the whole-dB reading the ACCEPT carries.  Not at a callee that must
 * stay wide (arq:answer_bw500 off): its ACCEPT reports a reading above that. */
void test_short_connect_read_weak_takes_the_deep_floor(void)
{
    const struct { float snr; bool narrow_ok; int floor; } row[] = {
        { -9.0f,  true,  MERCURY_MODE_MFSK },
        { -10.4f, true,  MERCURY_MODE_MFSK },
        { -10.6f, true,  MERCURY_MODE_MFSK_N32 },
        { -13.0f, true,  MERCURY_MODE_MFSK_N32 },
        { NAN,    true,  MERCURY_MODE_MFSK },
        { -13.0f, false, MERCURY_MODE_MFSK },
    };
    for (size_t i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
        setUp();
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        arq_protocol_set_short_connect(true);
        arq_protocol_set_answer_bw500(row[i].narrow_ok);
        arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_RX_CALL);
        ev.session_id = 0x42;
        ev.mode = MERCURY_MODE_MFSK_SC;
        ev.bw_hz = ARQ_BANDWIDTH_FULL_HZ;
        ev.rx_snr = row[i].snr;
        strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        mock_set_uptime_ms(1000);
        TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_SC, sess.call_rx_mode);   /* the ACCEPT's own carrier */
        TEST_ASSERT_EQUAL_INT_MESSAGE(row[i].floor, sess.floor_mode, "callee");
        TEST_ASSERT_EQUAL_INT(row[i].floor, sess.peer_tx_mode);
        /* and it waits out that floor's first frame */
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
        uint64_t longer = row[i].floor == MERCURY_MODE_MFSK ? 0 :
            (uint64_t)((arq_protocol_mode_timing(MERCURY_MODE_MFSK_N32)->frame_duration_s -
                        arq_protocol_mode_timing(MERCURY_MODE_MFSK)->frame_duration_s) * 1000.0f + 0.5f);
        TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_ACCEPT_RX_WINDOW_FLOOR_MS + longer, sess.deadline_ms);

        /* the caller, from the reading as the ACCEPT carries it */
        float reported = isnan(sess.car_call_snr) ? NAN : (float)lrintf(sess.car_call_snr);
        setUp();
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
        arq_protocol_set_short_connect(true);
        ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        sess.call_carrier = MERCURY_MODE_MFSK_SC;
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        ev.rx_snr = -9.0f;
        ev.car_call_snr = reported;
        ev.bw_hz = ARQ_BANDWIDTH_FULL_HZ;
        ev.mode = MERCURY_MODE_MFSK_SC;
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL_INT_MESSAGE(row[i].floor, sess.floor_mode, "caller");
        TEST_ASSERT_EQUAL_INT(row[i].floor, car_session_level_mode(sess.car, 0));
    }
    arq_protocol_set_answer_bw500(ARQ_ANSWER_BW500_DEFAULT);
    arq_conn.bw = 0;
}

/* The host hears CONNECTED at the caller's first frame, not at our ACCEPT,
 * whatever carrier that went on: a short connect frame's too. */
void test_every_accept_waits_for_the_callers_first_frame(void)
{
    const int modes[] = { FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32,
                          MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        setUp();
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(modes[i], answer_mode(modes[i]));
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
        ev = make_event(ARQ_EV_RX_CAROUSEL);
        ev.session_id  = sess.session_id;
        ev.payload_len = 8;
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
    }
    arq_conn.bw = 0;
}

/* The caller listens on the floor from its first repeat on, where the callee
 * may answer it; and its next CALL waits while a frame it caught is arriving,
 * then until that frame could have decoded (ARQ_CALL_DECODE_WAIT_MS): keyed at
 * the ACCEPT's end, it went out from a caller connected a moment later, and the
 * callee took it for a redial (sim, asym:-4:-9).  Nothing arriving, it goes on
 * time. */
static void call_twice(void)
{
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;   /* arq_get_bw() stub reads this; 0 is not a bandwidth */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "B0BBB", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);                 /* CALL 1 */
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(time_now_ms() + 8000);
    ev = make_event(ARQ_EV_TIMER_RETRY);          /* CALL 2 */
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
}

/* The energy busy detector (off by default) holds no CALL: only our decoders
 * on a frame do. */
void test_busy_detector_does_not_hold_a_call(void)
{
    call_twice();
    mock_set_uptime_ms(time_now_ms() + 8000);
    fake_channel_busy_fake.return_val = true;
    RESET_FAKE(fake_send_tx_frame);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
}

void test_call_after_a_repeat_listens_on_the_floor_and_waits_for_a_frame(void)
{
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "A0AAA");
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;   /* arq_get_bw() stub reads this; 0 is not a bandwidth */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "B0BBB", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);                 /* CALL 1 */
    TEST_ASSERT_FALSE(mercury_mode_is_mfsk(sess.peer_tx_mode));
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);

    RESET_FAKE(fake_send_tx_frame);
    mock_set_uptime_ms(time_now_ms() + 8000);
    ev = make_event(ARQ_EV_TIMER_RETRY);          /* CALL 2: nothing arriving */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, fake_send_tx_frame_fake.arg1_val);
    TEST_ASSERT_EQUAL_INT(arq_floor_mode(arq_get_bw()), sess.peer_tx_mode);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);

    uint64_t t = time_now_ms() + 8000;            /* CALL 3 due: an ACCEPT arriving */
    mock_set_uptime_ms(t);
    sess.rx_frame_busy_until_ms = t + 6000;
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    mock_set_uptime_ms(t + 6000);                 /* it ended, not yet decoded */
    sess.last_rx_sync_ms = t + 6000 - 1;
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(t + 6000 + ARQ_CALL_DECODE_WAIT_MS - 100);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);

    mock_set_uptime_ms(t + 6000 + ARQ_CALL_DECODE_WAIT_MS);   /* nothing came of it */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, fake_send_tx_frame_fake.arg1_val);
}

/* The listen mode (initial_payload_mode) is an operator setting for the IDLE
 * decoder -- which broadcast frames the station can hear while no session is
 * up.  It must not leak into a session: an inbound CALL answered on a station
 * listening in QAM16C2 must still start its mode ladder at the safest rung,
 * or the first data burst of every inbound connection would be sent in a mode
 * the link may not support at all.  This pins the guarantee that makes the
 * MODE control-port command safe to accept while LISTENING. */
void test_listen_mode_does_not_leak_into_inbound_session(void)
{
    sess.initial_payload_mode = FREEDV_MODE_QAM16C2;

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    /* Entering LISTENING puts the idle decoder on the listen mode. */
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_QAM16C2, sess.peer_tx_mode);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    /* The caller's first data burst completes the inbound connect. */
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x42;
    ev.mode       = FREEDV_MODE_DATAC15;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, sess.payload_mode);
    /* The listen mode is remembered for the next idle period, not applied. */
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_QAM16C2, sess.initial_payload_mode);
}

/* ...and the converse: once the session ends, the idle decoder goes back to
 * the listen mode rather than being stranded on whatever rung the ladder
 * happened to finish on -- otherwise broadcast RX would silently stop working
 * after every ARQ call. */
void test_listen_mode_restored_after_session_ends(void)
{
    sess.initial_payload_mode = FREEDV_MODE_QAM16C2;

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    /* The session climbed away from the listen mode. */
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC15, sess.peer_tx_mode);

    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_QAM16C2, sess.peer_tx_mode);
}

/* ---- CONNECT while the previous session is still tearing down ----
 *
 * DISCONNECTING had no APP_CONNECT case, so a call placed during teardown was
 * silently dropped -- after the control port had already answered OK.  A
 * client that redials promptly waited for a CONNECTED that could never come.
 * The call is now deferred and placed when the teardown completes. */

/* The guard expires and our DISCONNECT goes out: a DISCONNECT from the peer
 * after this answers ours (before it, the two crossed -- see
 * test_crossed_disconnect_is_answered). */
static void goto_connected_callee(void);
static void no_pattern(int kind);
static void send_our_disconnect(void)
{
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    /* The caller's DISCONNECT waits out a reply slot it opened for the
     * callee (the turn rules): follow the FSM's own deadline to it. */
    for (int i = 0; i < 8 && sess.teardown != ARQ_TD_QUEUED && sess.deadline_ms != UINT64_MAX; i++)
    {
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_TRUE_MESSAGE(sess.teardown == ARQ_TD_QUEUED, "our DISCONNECT was not queued");
}

/* Caller with a live session, then DISCONNECT with nothing queued: the
 * DISCONNECT exchange is on the air and the FSM is in DISCONNECTING. */
static void goto_disconnecting_caller_held(void)
{
    /* setUp() clears our callsign, and a CALL with an empty SRC cannot be
     * encoded -- no frame would go out and the "CALL was sent" checks below
     * could not pass for any implementation. */
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "AAA");
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;   /* arq_get_bw() stub reads this; 0 is not a bandwidth */
    fake_tx_backlog_fake.return_val = 0;
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    /* The carousel holds a DISCONNECT until its first exchange is over;
     * ABORT skips that drain, and the teardown under test is the same. */
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
}

static void goto_disconnecting_caller(void)
{
    goto_disconnecting_caller_held();
    send_our_disconnect();
    RESET_FAKE(fake_send_tx_frame);
}

/* Both ends hung up, and the peer's DISCONNECT came while ours was still held
 * back: the peer has nothing from us.  Finalizing silently (on air, car24)
 * left it retrying for 21 s and deaf to our redial.  It is answered. */
void test_crossed_disconnect_is_answered(void)
{
    goto_disconnecting_caller_held();
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_QUEUED, sess.teardown);

    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);   /* not before the answer */

    ev = make_event(ARQ_EV_TIMER_ACK);            /* one reply guard later */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, fake_send_tx_frame_fake.call_count,
        "the peer's DISCONNECT, crossing ours before it went out, was not answered");

    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

static void check_disconnect_snr(uint8_t expected)
{
    memset(sent_call, 0xff, sizeof(sent_call));
    fake_send_tx_frame_fake.custom_fake = keep_sent_call;
    send_our_disconnect();
    TEST_ASSERT_NOT_EQUAL(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_HEX8(expected, sent_call[ARQ_HDR_SNR_IDX]);
}

void test_disconnect_sends_zero_in_reserved_bytes(void)
{
    goto_disconnecting_caller_held();
    memset(sent_call, 0xff, sizeof(sent_call));
    fake_send_tx_frame_fake.custom_fake = keep_sent_call;
    send_our_disconnect();
    TEST_ASSERT_NOT_EQUAL(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_HEX8(ARQ_SUBTYPE_DISCONNECT, sent_call[ARQ_HDR_SUBTYPE_IDX]);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(14, fake_send_tx_frame_fake.arg2_val);
    TEST_ASSERT_EACH_EQUAL_UINT8(0, sent_call + 8, 6);
}

void test_disconnect_reports_measured_zero_db(void)
{
    goto_disconnecting_caller_held();
    sess.local_snr_x10 = 0;
    check_disconnect_snr(128);
}

void test_disconnect_without_a_measurement_reports_unknown(void)
{
    goto_disconnecting_caller_held();
    TEST_ASSERT_EQUAL_INT(ARQ_SNR_X10_UNKNOWN, sess.local_snr_x10);
    check_disconnect_snr(0);
}

void test_disconnect_drops_the_estimate_on_return_to_idle(void)
{
    goto_disconnecting_caller_held();
    sess.local_snr_x10 = -60;
    check_disconnect_snr(122);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_SNR_X10_UNKNOWN, sess.local_snr_x10);
}

/* DISCONNECTs a caller keys when it hangs up at once and is never answered. */
static unsigned unanswered_disconnects(bool tell_twice, bool in_teardown, bool floor, float call_db)
{
    arq_fsm_init(&sess);
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "AAA");
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    fake_tx_backlog_fake.return_val = 0;
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.car_ctl_deaf = floor;                /* it hears us on the MFSK floor only */
    ev.car_call_snr = call_db;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    ev.tell_twice = tell_twice;
    arq_fsm_dispatch(&sess, &ev);
    if (in_teardown)
        arq_fsm_dispatch(&sess, &ev);       /* the same again, in DISCONNECTING */
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_DISCONNECTING, sess.conn_state, "it drained first");
    for (int i = 0; i < 300 && !fake_notify_disconnected_fake.call_count; i++)
    {
        unsigned before = fake_send_tx_frame_fake.call_count;
        TEST_ASSERT_TRUE(sess.deadline_ms != UINT64_MAX);
        if (sess.deadline_ms > time_now_ms())
            mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
        if (fake_send_tx_frame_fake.call_count == before)
            continue;
        ev = make_event(ARQ_EV_TX_STARTED);
        arq_fsm_dispatch(&sess, &ev);
        mock_set_uptime_ms(time_now_ms() + 3700);
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    return fake_send_tx_frame_fake.call_count;
}

/* A caller that ends over encryption sends its one DISCONNECT in two copies:
 * lost, the callee held its host on PENDING, or sat in the session to its
 * watchdog (#893 review).  One on the floor, where a copy is 13.5 s or more,
 * and one for the host's ABORT. */
void test_a_callers_refusal_over_encryption_goes_in_two_copies(void)
{
    test_callbacks.send_pattern = no_pattern;       /* the floor needs one */
    arq_fsm_set_callbacks(&test_callbacks);
    TEST_ASSERT_EQUAL_UINT(2, unanswered_disconnects(true, false, false, 10.0f));
    TEST_ASSERT_EQUAL_INT(sess.control_mode, fake_send_tx_frame_fake.arg1_val);
    TEST_ASSERT_EQUAL_UINT(2, unanswered_disconnects(true, true, false, 10.0f));
    TEST_ASSERT_EQUAL_UINT(1, unanswered_disconnects(true, false, true, -20.0f));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, fake_send_tx_frame_fake.arg1_val);
    TEST_ASSERT_EQUAL_UINT(1, unanswered_disconnects(false, false, false, 10.0f));
    test_callbacks.send_pattern = NULL;
    arq_fsm_set_callbacks(&test_callbacks);
}

/* The callee's goes once: its linger answers a caller that missed it. */
void test_a_callees_end_over_encryption_goes_once(void)
{
    goto_connected_callee();
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    ev.tell_twice = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, sess.tx_retries_left);
    RESET_FAKE(fake_send_tx_frame);
    uint64_t t = time_now_ms();
    for (int i = 0; i < 2000 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t < sess.deadline_ms)
            continue;
        ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
}

/* Once ours is out, the peer's DISCONNECT is the answer: nothing more is sent. */
void test_disconnect_after_ours_is_the_answer(void)
{
    goto_disconnecting_caller();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* The peer we are tearing down with calls again: it has left the old session.
 * Retrying on, the CALL was ignored (on air, car24: the gateway kept sending
 * DISCONNECT over the IC-7100's redial).  The teardown ends and the CALL is
 * answered.  A CALL from anyone else does not end it. */
void test_peer_calling_again_ends_teardown(void)
{
    goto_disconnecting_caller();
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x33;
    strncpy(ev.remote_call, "DST9", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_DISCONNECTING, sess.conn_state,
        "a stranger's CALL ended our teardown");

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x33;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x33, sess.session_id);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);   /* the old session's end */
}

/* A connected callee hearing its caller CALL again: the caller has left the
 * session (its lost-peer watchdog fired first), and its redial waited out
 * ours.  The session ends and the CALL is answered.  A CALL from anyone else
 * does not end it. */
void test_connected_callee_takes_its_callers_redial(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    RESET_FAKE(fake_notify_disconnected);

    arq_event_t call = make_event(ARQ_EV_RX_CALL);
    call.session_id = 0x22;
    strncpy(call.remote_call, "DST9", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_CONNECTED, sess.conn_state,
        "a stranger's CALL ended our session");

    strncpy(call.remote_call, "pu2uit", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x22, sess.session_id);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);   /* the old session's end */
}

/* A callee ending the session: its DISCONNECT went in its slot, and it waits
 * only for the answer.  On air that answer was lost, and the caller station's
 * next application called with another MYCALL (UUCP as PU2UIT, then NNCP as
 * PU2UIT-3): those CALLs were ignored for the 180 s end wait.  Before its
 * DISCONNECT is out, a CALL from another callsign still does not end it. */
void test_ending_callee_takes_a_call_from_any_callsign(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.car_active);      /* it ends in the carousel's slots */

    arq_event_t call = make_event(ARQ_EV_RX_CALL);
    call.session_id = 0x35;
    strncpy(call.remote_call, "PU2UIT-3", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_DISCONNECTING, sess.conn_state,
        "another callsign's CALL ended a teardown whose DISCONNECT had not gone out");

    sess.teardown = ARQ_TD_SENT;            /* car_io_end: the DISCONNECT in my slot */
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x35, sess.session_id);
}

static void connect_to(const char *call)
{
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, call, CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
}

void test_connect_during_teardown_is_deferred_not_dropped(void)
{
    goto_disconnecting_caller();
    uint8_t old_session = sess.session_id;

    connect_to("DST2");
    /* Not placed over the teardown, but not lost either. */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_TRUE_MESSAGE(sess.pending_connect_call[0] != 0,
        "CONNECT during DISCONNECTING was dropped: the client never gets an answer");

    /* Peer acks the DISCONNECT: teardown done, the deferred call goes out. */
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = old_session;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.remote_call);
    TEST_ASSERT_GREATER_THAN(0, fake_send_tx_frame_fake.call_count);   /* the CALL */
    TEST_ASSERT_EQUAL_CHAR(0, sess.pending_connect_call[0]);
    /* The old session's end is not reported after the new CONNECT: it would
     * read as "your call failed". */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_notify_disconnected_fake.call_count,
        "old teardown notified DISCONNECTED after the client's new CONNECT");
}

/* Same, when the teardown ends by DISCONNECT retry exhaustion instead. */
void test_deferred_connect_is_placed_after_teardown_timeout(void)
{
    goto_disconnecting_caller();
    connect_to("DST2");

    sess.tx_retries_left = 0;
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.remote_call);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
}

/* A DISCONNECT after the deferred CONNECT cancels it: the station goes idle,
 * and the client gets the ordinary DISCONNECTED. */
void test_disconnect_cancels_deferred_connect(void)
{
    goto_disconnecting_caller();
    uint8_t old_session = sess.session_id;
    connect_to("DST2");

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_CHAR(0, sess.pending_connect_call[0]);

    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = old_session;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
}

/* LISTEN OFF means "release the radio", which rules out the deferred call too.
 * The client must be told, or it waits for a CONNECTED that is not coming. */
void test_listen_off_cancels_deferred_connect(void)
{
    goto_disconnecting_caller();
    connect_to("DST2");

    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_CHAR(0, sess.pending_connect_call[0]);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, fake_notify_disconnected_fake.call_count,
        "LISTEN OFF dropped the deferred call without telling the client");
}

/* The redial that actually happens.  Right after DISCONNECT the station is
 * usually still CONNECTED, with the disconnect deferred while its last frame
 * waits for an ACK -- not yet in DISCONNECTING.  A fix covering only
 * DISCONNECTING passed the four tests above and still dropped a real redial on
 * the loopback; these pin the path it took. */
/* Defined further down with the other session helpers. */
static void goto_connected(void);





/* A CONNECT on a live session with no disconnect requested is a host error:
 * it must not be queued to fire when this session ends by itself. */
void test_connect_on_live_session_without_disconnect_is_not_queued(void)
{
    goto_connected();
    connect_to("DST2");
    TEST_ASSERT_EQUAL_CHAR(0, sess.pending_connect_call[0]);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* APP_DISCONNECT from CONNECTED */
void test_disconnect_from_connected(void)
{
    /* Get to CONNECTED state */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    /* Reset call counts to track disconnect-specific calls */
    RESET_FAKE(fake_send_tx_frame);

    /* Disconnect, right after connecting, with data of the caller's still
     * queued: the carousel holds the DISCONNECT to deliver it -- bounded by
     * a drain deadline.  (Nothing of its own, it no longer waits for the
     * callee's answer: its application is gone, peer_direction_unread.) */
    fake_tx_backlog_fake.return_val = 256;
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    TEST_ASSERT_NOT_EQUAL_UINT64(0, sess.teardown_deadline_ms);

    /* A CONNECT while it is held is queued, not dropped: it is placed once
     * the session has ended (arq_fsm_dispatch). */
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST2", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(sess.pending_connect_call[0] != 0);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.pending_connect_call);
}

/* RX_DISCONNECT transitions to DISCONNECTED */
void test_rx_disconnect_from_connected(void)
{
    /* Get to CONNECTED state */
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);

    /* RX disconnect */
    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* ---- Helper: drive the session to CONNECTED ---- */
static void goto_connected(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* A caller with a recent two-way report and a retry to spare. The
 * receiver listens for both control modes, even after the data stops. */
static void start_disconnect_test(float peer_db, uint64_t reported, int retries, bool peer_ending)
{
    mock_set_uptime_ms(60000);
    goto_connected();
    sess.car->snr_valid = true;
    sess.car->snr_last = sess.car->snr_ema = 12.0f;
    sess.car->snr_ms = 60000;
    sess.car->peer_snr_db = peer_db;
    sess.car->peer_snr_mine = 12.0f;
    sess.car->peer_snr_ms = reported;
    sess.car_last_rx_ms = 60000;
    sess.car->peer_hi_known = true;
    sess.car->peer_hi = (uint8_t)(sess.car->rbase - 1);
    sess.car->end_req = peer_ending ? CAR_END_WISH : CAR_END_NONE;
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    sess.tx_retries_left = retries;
    RESET_FAKE(fake_send_tx_frame);
    send_our_disconnect();
    TEST_ASSERT_EQUAL_UINT(1, fake_send_tx_frame_fake.call_count);
}

void test_short_disconnect_needs_current_readings_in_both_directions(void)
{
    goto_connected();
    car_t *c = sess.car;
    c->snr_valid = true;
    c->snr_last = c->snr_ema = c->peer_snr_mine = c->peer_snr_db = 6.0f;
    c->peer_hi_known = true;
    c->peer_hi = (uint8_t)(c->rbase - 1);
    c->end_req = CAR_END_WISH;
    c->peer_snr_ms = 1;   /* the connect's reading */
    c->snr_ms = 2000;
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->peer_snr_ms = 2000;
    c->snr_ms = 0;        /* only a connect reading locally, too */
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->snr_ms = 2000;
    TEST_ASSERT_TRUE(car_short_disconnect(c, 3000));
    c->peer_unopened = true;
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->peer_unopened = false;
    c->peer_hi = c->rbase;     /* the last block is still outstanding */
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->peer_hi = (uint8_t)(c->rbase - 1);
    car_set_bandwidth(c, ARQ_BANDWIDTH_NARROW_HZ, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    car_set_bandwidth(c, ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_TRUE(car_short_disconnect(c, 3000));   /* wide with a narrow floor */
    c->snr_last = 5.9f;   /* the latest frame, before the average moves */
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->snr_last = 6.0f;
    c->peer_snr_mine = 12.0f;
    c->snr_ms = 3000;     /* the return path has fallen by 6 dB */
    TEST_ASSERT_FALSE(car_short_disconnect(c, 3000));
    c->peer_snr_ms = 40000;
    TEST_ASSERT_FALSE(car_short_disconnect(c, 40000));  /* stale local reading */
    c->snr_ms = 40000;
    TEST_ASSERT_TRUE(car_short_disconnect(c, 40000));
    c->ctl_deaf = true;
    TEST_ASSERT_FALSE(car_short_disconnect(c, 40000));
}

void test_short_disconnect_retries_on_the_long_mode(void)
{
    start_disconnect_test(12.0f, 60000, 1, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE_FAST, fake_send_tx_frame_fake.arg1_val);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    uint64_t sent = time_now_ms();
    mock_set_uptime_ms(sent + 2200);
    arq_event_t ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    /* Earliest DATAC16 timer: an unsensed late reply can still be
     * on air. Deferral must preserve the one remaining retry. */
    mock_set_uptime_ms(sent + 8000);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, sess.tx_retries_left);
    TEST_ASSERT_GREATER_THAN_UINT64(sent + 8000, sess.deadline_ms);
    /* No answer. The report is still fresh, but the second try must
     * use the ordinary control mode. */
    mock_set_uptime_ms(sent + 12000);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(2, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
}

/* The short DISCONNECT can answer M_END, never announce the hang-up
 * on its own: a later ABORT or LISTEN OFF can cancel every retry. */
static void cut_after_first(bool peer_ending, bool off)
{
    start_disconnect_test(12.0f, 60000, 2, peer_ending);
    TEST_ASSERT_EQUAL_INT(peer_ending ? ARQ_CONTROL_MODE_FAST : ARQ_CONTROL_MODE,
                          fake_send_tx_frame_fake.arg1_val);
    uint64_t sent = time_now_ms();
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(sent + 2200);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(sent + 3000);
    ev = make_event(off ? ARQ_EV_APP_STOP_LISTEN : ARQ_EV_APP_DISCONNECT);
    ev.abort = !off;
    arq_fsm_dispatch(&sess, &ev);
    if (!off) {
        TEST_ASSERT_EQUAL_INT(0, sess.tx_retries_left);
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_NOT_EQUAL(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(1, fake_send_tx_frame_fake.call_count);
}

void test_abort_after_our_notice_keeps_one_long_try(void) { cut_after_first(false, false); }
void test_listen_off_after_our_notice_keeps_one_long_try(void) { cut_after_first(false, true); }
void test_abort_after_short_does_not_retry(void) { cut_after_first(true, false); }
void test_listen_off_after_short_releases_the_radio(void) { cut_after_first(true, true); }

void test_disconnect_keeps_the_long_mode_without_a_retry(void)
{
    start_disconnect_test(12.0f, 60000, 0, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
}

void test_disconnect_keeps_the_long_mode_after_a_weak_report(void)
{
    start_disconnect_test(0.0f, 60000, 1, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
}

void test_disconnect_keeps_the_long_mode_after_a_stale_report(void)
{
    start_disconnect_test(12.0f, 20000, 1, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
}

void test_disconnect_keeps_the_long_mode_without_a_report(void)
{
    start_disconnect_test(12.0f, 0, 1, true);
    TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
}

/* Session ID zero is invalid, not a wildcard.  A zero-ID DISCONNECT used to
 * bypass the mismatch check and tear down an unrelated active session. */
void test_connected_rejects_zero_session_id(void)
{
    goto_connected();
    uint64_t last_rx = sess.last_rx_ms;

    mock_set_uptime_ms(5000);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = 0;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT64(last_rx, sess.last_rx_ms);
}


/* ---- Disconnect teardown tests (K7EK field regressions) ---- */

/* APP_DISCONNECT with unsent TX backlog is deferred (stays CONNECTED) and
 * arms the absolute drain deadline rather than tearing down immediately. */
void test_app_disconnect_defers_with_backlog(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;  /* bytes still queued */

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    TEST_ASSERT_NOT_EQUAL_UINT64(0, sess.teardown_deadline_ms);
}



/* A second DISCONNECT while the first is held to drain ends the session now.
 * It used to re-arm the drain, pushing the end out by a whole budget each time
 * (N3JXB, 1.9.22, the MFSK floor: three DISCONNECTs over 69 s, still keyed). */
void test_repeat_disconnect_while_draining_ends_now(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    uint64_t first_req = sess.disc_req_ms;

    mock_set_uptime_ms(31000);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    /* The teardown is timed from the host's first DISCONNECT. */
    TEST_ASSERT_EQUAL_UINT64(first_req, sess.disc_req_ms);
}

/* A CONNECT while a DISCONNECT is held to drain ends the drain: a host that
 * redials has hung up on the old session.  The call
 * stays queued and is placed once the teardown completes. */
void test_redial_while_draining_ends_the_drain(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);

    mock_set_uptime_ms(9000);
    connect_to("DST2");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.pending_connect_call);
}

/* Bytes the application has queued, as tx_backlog says and tx_read hands
 * out: a backlog alone, with tx_read returning nothing, leaves the carousel
 * opening empty blocks once a timer lets it send (build_round overruns). */
static int g_queued;
static int queued_backlog(void) { return g_queued; }
static int queued_read(uint8_t *buf, size_t len)
{
    int n = (size_t)g_queued < len ? g_queued : (int)len;
    memset(buf, 'D', (size_t)n);
    g_queued -= n;
    return n;
}
static void queue_bytes(int n)
{
    g_queued = n;
    fake_tx_backlog_fake.custom_fake = queued_backlog;
    fake_tx_read_fake.custom_fake = queued_read;
}

/* A DISCONNECT held to drain ends once the peer has been silent 120 s, not
 * at the end of the budget (148 s at the floor): nothing held is going to be
 * delivered (N3JXB -> VE4KLM, 1.9.22: nothing heard after the ACCEPT). */
void test_drain_ends_when_the_peer_falls_silent(void)
{
    goto_connected();
    queue_bytes(256);   /* the caller's data, held to drain: with nothing of its
                         * own it no longer waits (peer_direction_unread) */

    mock_set_uptime_ms(sess.car_last_rx_ms + 86000);   /* as on air: 86 s in */
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms <= sess.car_last_rx_ms + 120000,
                             "the timer is armed for the silence, not the budget");

    mock_set_uptime_ms(sess.car_last_rx_ms + 119000);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);

    mock_set_uptime_ms(sess.car_last_rx_ms + 120000);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(0, sess.tx_retries_left);
}

/* The silence of a live exchange is not a dead link: under 120 s, a
 * DISCONNECT still waits to deliver (a lossy floor link can take over 160 s
 * to first hear the callee). */
void test_disconnect_during_a_slow_exchange_still_drains(void)
{
    goto_connected();
    queue_bytes(256);   /* the caller's data, held to drain */
    mock_set_uptime_ms(sess.car_last_rx_ms + 100000);

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
}

/* With the peer quiet, the caller's DISCONNECT waits out the answer slot of
 * its last keydown -- on a one-way path the peer still answers it (VE4KLM ->
 * K7EK, 2026-11-28 19:01Z) -- and nothing after it. */
void test_quiet_peer_disconnect_waits_only_for_the_answer_slot(void)
{
    goto_connected();
    /* The carousel has just keyed a round: its answer slot is still ahead. */
    mock_set_uptime_ms(sess.car_last_rx_ms + 130000);
    sess.car_last_rx_ms = 1000;
    uint64_t now = time_now_ms();
    car_log_ctl(sess.car, now, ARQ_CHANNEL_GUARD_MS);
    sess.last_tx_end_ms = now;
    uint64_t due = car_answer_due_ms(sess.car, now);
    TEST_ASSERT_TRUE_MESSAGE(due > now + 3000, "the answer slot runs past the guard");

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);

    /* Inside the answer slot, nothing is keyed. */
    RESET_FAKE(fake_send_tx_frame);
    /* disconnect_must_wait's own guard after our TX (the reply window, and a
     * short control frame the answer may open with: 4.1 s) and the answer
     * slot may each hold it; nothing past the slot does. */
    for (int i = 0; i < 4 && sess.teardown != ARQ_TD_QUEUED && sess.deadline_ms < due; i++)
    {
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_TRUE_MESSAGE(sess.teardown != ARQ_TD_QUEUED, "not over the peer's answer");
    TEST_ASSERT_EQUAL_UINT64(due, sess.deadline_ms);

    /* At its end the DISCONNECT goes. */
    mock_set_uptime_ms(due);
    ev = make_event(sess.deadline_event);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_QUEUED, sess.teardown);
    TEST_ASSERT_GREATER_THAN(0, fake_send_tx_frame_fake.call_count);
}

/* What the callee gives its last word when it hangs up: the drain timeout
 * or the carousel's budget, whichever is longer (fsm_connected_carousel). */
static uint64_t callee_drain_ms(void)
{
    uint64_t w = (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000;
    if (car_drain_budget_ms(sess.car) > w) w = car_drain_budget_ms(sess.car);
    return w;
}

/* The callee said its application hung up (M_END) and went silent: the
 * caller ends the session once the callee's own drain would have, at most
 * 120 s, with one DISCONNECT, not at the 240 s lost-peer watchdog (N3JXB ->
 * KG9NI-1). */
void test_silent_peer_after_hangup_is_ended_early(void)
{
    goto_connected();
    sess.car->end_req = CAR_END_WISH;      /* as a poll with M_END sets it on M */
    TEST_ASSERT_TRUE(car_peer_ending(sess.car));
    uint64_t wait = callee_drain_ms();
    if (wait > 120000) wait = 120000;

    mock_set_uptime_ms(sess.car_last_rx_ms + wait - 1000);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms <= sess.car_last_rx_ms + wait,
                             "the timer is armed for the end of the wait");

    mock_set_uptime_ms(sess.car_last_rx_ms + wait);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(0, sess.tx_retries_left);
}

/* The callee drains its last word for the drain timeout or the rung's
 * budget, whichever is longer: with the timeout configured past the budget
 * (disconnect_drain_timeout_s), the caller waits the timeout too, so a fade
 * shorter than it does not drop the word the callee is still delivering. */
void test_silent_peer_after_hangup_waits_the_callees_drain(void)
{
    int saved = atomic_load(&arq_disconnect_drain_timeout_s);
    goto_connected();
    sess.car->end_req = CAR_END_WISH;
    /* The rung with the shortest budget, and a drain timeout past it but
     * under the 120 s cap, so the timeout is what holds the caller. */
    uint64_t budget = UINT64_MAX;
    int at = 1;
    for (int lv = 1; lv < CAR_NLEVELS; lv++) {
        sess.car->tx_level = sess.car->poll_level = lv;
        uint64_t b = car_drain_budget_ms(sess.car);
        if (b < budget) { budget = b; at = lv; }
    }
    sess.car->tx_level = sess.car->poll_level = at;
    int timeout_s = (int)(budget / 1000) + 2;            /* rung 2: 116.9 s -> 118 */
    TEST_ASSERT_TRUE_MESSAGE(timeout_s <= 120, "a rung's budget leaves room under the 120 s cap");
    uint64_t timeout = (uint64_t)timeout_s * 1000;
    atomic_store(&arq_disconnect_drain_timeout_s, timeout_s);

    mock_set_uptime_ms(sess.car_last_rx_ms + budget + 1000);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    bool held = sess.conn_state == ARQ_CONN_CONNECTED;

    /* The silence may have taken the poll a rung down, whose budget can be
     * past the timeout: the wait is then that budget, at most the 120 s cap.
     * Either way it is at least the configured timeout.  (This mirrors
     * car_peer_end_wait_ms in arq_fsm.c: the timeout set above, and the
     * 120 s of ARQ_CAR_PEER_QUIET_MS; if either changes, change it here.) */
    uint64_t end = car_drain_budget_ms(sess.car);
    if (end < timeout) end = timeout;
    if (end > 120000) end = 120000;
    mock_set_uptime_ms(sess.car_last_rx_ms + timeout - 1000);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    bool held_to_timeout = sess.conn_state == ARQ_CONN_CONNECTED;

    mock_set_uptime_ms(sess.car_last_rx_ms + end);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    arq_conn_state_t after = sess.conn_state;
    atomic_store(&arq_disconnect_drain_timeout_s, saved);

    TEST_ASSERT_TRUE_MESSAGE(held, "past the budget, inside the callee's drain");
    TEST_ASSERT_TRUE_MESSAGE(held_to_timeout, "inside the configured drain timeout");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, after);
}

/* The same silence from a peer that has not hung up is a fade, not an end:
 * only the lost-peer watchdog ends it. */
void test_silent_peer_without_hangup_waits_for_the_watchdog(void)
{
    goto_connected();
    mock_set_uptime_ms(sess.car_last_rx_ms + 130000);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* The lost-peer watchdog waits out the answer to a keydown already on the
 * air at its 240 s mark: at the floor that answer is a 27 s keydown (NW8L's
 * IONOS MPD at -10 dB: the session ended 6 s before the callee's floor
 * answer was through).  A keydown after the mark is not waited for. */
void test_watchdog_waits_for_an_answer_on_the_air(void)
{
    goto_connected();
    uint64_t mark = sess.car_last_rx_ms + 240000;

    /* My poll ended 2 s before the mark: its answer slot runs past it. */
    car_log_ctl(sess.car, mark - 2000, ARQ_CHANNEL_GUARD_MS);
    uint64_t due = car_answer_due_ms(sess.car, mark);
    TEST_ASSERT_TRUE_MESSAGE(due > mark, "the answer's slot runs past the mark");

    mock_set_uptime_ms(mark);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms > mark && sess.deadline_ms <= due,
                             "the timer is armed for the end of the slot, not the past mark");

    mock_set_uptime_ms(due);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

void test_watchdog_does_not_wait_for_a_keydown_after_the_mark(void)
{
    goto_connected();
    uint64_t mark = sess.car_last_rx_ms + 240000;

    car_log_ctl(sess.car, mark + 1000, ARQ_CHANNEL_GUARD_MS);
    TEST_ASSERT_EQUAL_UINT64(0, car_answer_due_ms(sess.car, mark));

    mock_set_uptime_ms(mark + 1000);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* The watchdog ends the session with a keydown on the air: it is cut, and
 * before the host hears DISCONNECTED and goes back to scanning (KG9NI, 22
 * Nov 2026: PTT on for 10.8 s after it).  Before the mark nothing is cut. */
static unsigned disconnected_at_cut;
static void note_cut(const char *why) { (void)why; disconnected_at_cut = fake_notify_disconnected_fake.call_count; }

void test_watchdog_cuts_the_keydown_on_the_air(void)
{
    goto_connected();
    fake_notify_disconnected_fake.call_count = 0;
    disconnected_at_cut = 99;
    fake_cut_tx_fake.custom_fake = note_cut;
    uint64_t mark = sess.car_last_rx_ms + 240000;
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(sess.tx_active);

    mock_set_uptime_ms(mark - 1000);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(0, fake_cut_tx_fake.call_count);

    uint64_t lost = mark + 1000;
    mock_set_uptime_ms(lost);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(1, fake_cut_tx_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("link lost", fake_cut_tx_fake.arg0_val);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, disconnected_at_cut, "cut before the host is told");
}

/* The keydown the watchdog cuts can still reach the peer, and the peer
 * answers it.  On air, K7EK -> VE4KLM, 2026-12-02, both 1.9.26, control at
 * the MFSK floor: K7EK's watchdog cut a 13.4 s MFSK keydown 10.85 s in
 * (15:25:13.3Z); VE4KLM decoded it anyway at 15:25:15.6, when the whole
 * frame would have ended, and answered 15:25:16.7-30.2, 3.4-16.9 s after
 * the cut.  K7EK's one DISCONNECT went 2.0 s after the cut, over that
 * answer: VE4KLM never heard it and held the session 2 min more.  The cut
 * keydown is logged at its TX_COMPLETE (car_log_ctl) and the quiet peer's
 * DISCONNECT waits out its answer slot (#695): with the floor's patterns,
 * that slot is a floor frame's. */
static void floor_pattern(int kind) { (void)kind; }

void test_watchdog_disconnect_waits_out_the_answer_to_the_cut_keydown(void)
{
    arq_fsm_callbacks_t cbs = test_callbacks;
    cbs.send_pattern = floor_pattern;          /* the MFSK floor, as on air */
    arq_fsm_set_callbacks(&cbs);
    goto_connected();
    /* Nothing decoded for minutes: control at the floor (car_on_tx_done). */
    sess.car->ctl_deaf = CAR_DEAF_SNR;
    sess.car->peer_ctl_deaf = CAR_DEAF_SNR;

    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    /* The watchdog's mark: 240 s, or later at the floor (car_recover_by_ms). */
    uint64_t lost = sess.car_last_rx_ms + 240000;
    for (int i = 0; i < 3000 && sess.conn_state == ARQ_CONN_CONNECTED; i++)
    {
        mock_set_uptime_ms(lost);
        ev = make_event(ARQ_EV_TIMER_CAROUSEL);
        arq_fsm_dispatch(&sess, &ev);
        if (sess.conn_state == ARQ_CONN_CONNECTED) lost += 100;
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(1, fake_cut_tx_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("link lost", fake_cut_tx_fake.arg0_val);

    uint64_t cut = lost + 140;                 /* PTT off 143 ms after the watchdog, on air */
    mock_set_uptime_ms(cut);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    uint64_t due = car_answer_due_ms(sess.car, cut);
    TEST_ASSERT_TRUE_MESSAGE(due >= cut + 16900, "the slot holds the answer VE4KLM keyed");

    unsigned sent = fake_send_tx_frame_fake.call_count;
    uint64_t t = cut;
    for (int i = 0; i < 6000 && !arq_td_sent(&sess); i++)
    {
        t += 10;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(arq_td_sent(&sess), "the DISCONNECT goes");
    TEST_ASSERT_GREATER_THAN(sent, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_TRUE_MESSAGE(t >= cut + 16900, "not over the answer to the cut keydown");
    TEST_ASSERT_TRUE_MESSAGE(t <= due, "not held past its slot");
}

static void check_disconnect_copy(int ptype, int mode, size_t len, const uint8_t *frame, int left)
{
    (void)mode;
    TEST_ASSERT_EQUAL_INT(PACKET_TYPE_ARQ_CONTROL, ptype);
    TEST_ASSERT_TRUE(len >= ARQ_FRAME_HDR_SIZE);
    TEST_ASSERT_EQUAL_UINT8(ARQ_SUBTYPE_DISCONNECT, frame[ARQ_HDR_SUBTYPE_IDX]);
    TEST_ASSERT_EQUAL_UINT8(left ? ARQ_DISCONNECT_MORE : 0, frame[ARQ_HDR_FLAGS_IDX]);
}

/* The path can be one way: the watchdog's end sends one DISCONNECT, after the
 * cut keydown, and only then tells the host. */
void test_watchdog_sends_one_disconnect_then_tells_the_host(void)
{
    goto_connected();
    fake_send_tx_frame_fake.custom_fake = check_disconnect_copy;
    fake_notify_disconnected_fake.call_count = 0;
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    uint64_t lost = sess.car_last_rx_ms + 241000;
    mock_set_uptime_ms(lost);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, sess.tx_retries_left);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_TD_LOST, sess.teardown, "the watchdog's teardown");
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    for (int i = 0; i < 200 && !arq_td_sent(&sess); i++)
    {
        lost += 100;
        mock_set_uptime_ms(lost);
        if (lost >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST_QUEUED, sess.teardown);   /* queued, still the watchdog's */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(sent + 2, fake_send_tx_frame_fake.call_count, "two copies");
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.arg4_history[sent]);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.arg4_history[sent + 1]);
    TEST_ASSERT_EQUAL_INT_MESSAGE(sess.control_mode, fake_send_tx_frame_fake.arg1_val,
                                  "on the mode the peer's control decoder always hears");
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    sent = fake_send_tx_frame_fake.call_count;
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    for (int i = 0; i < 400 && sess.conn_state == ARQ_CONN_DISCONNECTING; i++)
    {
        lost += 100;
        mock_set_uptime_ms(lost);
        if (lost >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(sent, fake_send_tx_frame_fake.call_count, "never retried");
    TEST_ASSERT_EQUAL_UINT(1, fake_notify_disconnected_fake.call_count);
}

/* The callee's watchdog: no slot of the caller's is coming, so its one
 * DISCONNECT goes out of turn on a clear channel, on the control mode, and
 * the host hears DISCONNECTED as it goes off the air -- the teardown the
 * watchdog's from start to end (ARQ_TD_LOST, then ARQ_TD_LOST_QUEUED), never
 * retried. */
void test_callee_watchdog_sends_one_disconnect_out_of_turn(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    RESET_FAKE(fake_notify_disconnected);

    uint64_t t = sess.car_last_rx_ms + 241000;
    mock_set_uptime_ms(t);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST, sess.teardown);
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    unsigned sent = fake_send_tx_frame_fake.call_count;
    for (int i = 0; i < 400 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST_QUEUED, sess.teardown);
    TEST_ASSERT_TRUE_MESSAGE(fake_send_tx_frame_fake.call_count > sent, "no DISCONNECT keyed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(sess.control_mode, fake_send_tx_frame_fake.arg1_val,
                                  "on the mode the peer's control decoder always hears");
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    sent = fake_send_tx_frame_fake.call_count;
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(sent, fake_send_tx_frame_fake.call_count, "never retried");
    TEST_ASSERT_EQUAL_UINT(1, fake_notify_disconnected_fake.call_count);
}

/* The callee's watchdog fires with the channel held from then on: by a caught
 * preamble's reservation, renewed by a false one every 5 s (a sync too, as in
 * modem.c), after a decoder in sync for the first live_ms; my own last keydown ended tx_ago ms before.  Returns
 * how long after the watchdog the DISCONNECT was keyed, 0 if never. */
static uint64_t callee_teardown_held(uint64_t live_ms, uint64_t tx_ago)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);

    uint64_t t0 = sess.car_last_rx_ms + 241000, t = t0;
    sess.last_tx_end_ms = t0 - tx_ago;
    mock_set_uptime_ms(t);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST, sess.teardown);
    unsigned sent = fake_send_tx_frame_fake.call_count;
    while (sess.conn_state == ARQ_CONN_DISCONNECTING && !arq_td_sent(&sess) && t < t0 + 200000)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t - t0 < live_ms)
            sess.last_rx_sync_ms = t;
        else if ((t - t0 - live_ms) % 5000 == 0 || t - t0 == 100)
        {
            sess.last_rx_sync_ms = t;
            sess.rx_frame_busy_until_ms = t + 26600;
        }
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_TRUE(t < t0 + 200000);
    return fake_send_tx_frame_fake.call_count > sent ? t - t0 : 0;
}

/* A reservation alone holds the out-of-turn DISCONNECT for one keydown, not
 * for good.  On air (KG9NI, 2026-12-20 23:06:28Z) it was given up unsent
 * after 64 s, the caller gone. */
void test_callee_teardown_outlasts_a_false_preamble(void)
{
    uint64_t at = callee_teardown_held(0, 230000);
    uint64_t longest = car_peer_keydown_max_ms(sess.car) + ARQ_CHANNEL_GUARD_MS;
    TEST_ASSERT_TRUE_MESSAGE(at >= longest, "keyed inside a keydown's length, or never");
    TEST_ASSERT_TRUE(at <= longest + 2 * ARQ_CHANNEL_DEFER_MS);
}

/* ...counted from the end of the blind bound: my keydown just over, what
 * holds may be the caller's answer to it. */
void test_callee_teardown_counts_the_hold_from_the_blind_bound(void)
{
    uint64_t at = callee_teardown_held(0, 1000);
    uint64_t longest = car_peer_keydown_max_ms(sess.car) + ARQ_CHANNEL_GUARD_MS;
    TEST_ASSERT_TRUE_MESSAGE(at + 1000 >= 2 * longest, "keyed too early, or never");
}

/* A decoder in sync is a signal: never keyed over, and given up as before. */
void test_callee_teardown_never_keys_over_a_live_sync(void)
{
    TEST_ASSERT_EQUAL_UINT64(0, callee_teardown_held(UINT64_MAX, 230000));
}

/* The callee's host hangs up with the caller quiet ARQ_CAR_PEER_QUIET_MS: no
 * slot of the caller's is coming, but the path can be one way, so it is the
 * watchdog's teardown -- one DISCONNECT out of turn, on the control mode,
 * never retried, the host told as it goes off the air.  It used to end at
 * once without a word (on air, K7EK -> VE4KLM 2026-11-24: K7EK, still
 * hearing VE4KLM, sent on for 128 s). */
void test_callee_hangup_on_a_quiet_caller_tells_it_once(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    RESET_FAKE(fake_notify_disconnected);

    uint64_t t = sess.car_last_rx_ms + 130000;
    mock_set_uptime_ms(t);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_DISCONNECTING, sess.conn_state, "not ended without a word");
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST, sess.teardown);
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    unsigned sent = fake_send_tx_frame_fake.call_count;
    for (int i = 0; i < 400 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST_QUEUED, sess.teardown);
    TEST_ASSERT_TRUE_MESSAGE(fake_send_tx_frame_fake.call_count > sent, "no DISCONNECT keyed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(sess.control_mode, fake_send_tx_frame_fake.arg1_val,
                                  "on the mode the peer's control decoder always hears");
    TEST_ASSERT_TRUE_MESSAGE(t - (sess.car_last_rx_ms + 130000) < 10000, "out of turn, not after a slot");
    TEST_ASSERT_EQUAL_UINT(0, fake_notify_disconnected_fake.call_count);

    sent = fake_send_tx_frame_fake.call_count;
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(sent, fake_send_tx_frame_fake.call_count, "never retried");
    TEST_ASSERT_EQUAL_UINT(1, fake_notify_disconnected_fake.call_count);
}

/* ...and a caller heard recently is hung up on as before (the drain, then the
 * DISCONNECT in its slot, with retries): the quiet rule is only for a caller
 * quiet ARQ_CAR_PEER_QUIET_MS. */
void test_callee_hangup_on_a_live_caller_waits_for_its_slot(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    mock_set_uptime_ms(sess.car_last_rx_ms + 30000);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE_MESSAGE(sess.conn_state == ARQ_CONN_CONNECTED || sess.conn_state == ARQ_CONN_DISCONNECTING,
                             "still in the session");
    TEST_ASSERT_FALSE_MESSAGE(arq_td_lost(&sess), "not the quiet caller's teardown");
    TEST_ASSERT_EQUAL_UINT(0, fake_cut_tx_fake.call_count);
}

static void goto_connected_callee(void);

/* The caller's ack said its application hung up (M_END) and its DISCONNECT
 * never came: the callee ends a quiet caller's session at 120 s, one
 * DISCONNECT out of turn, not at the 240 s watchdog (K7EK -> KG9NI, 7 Dec
 * 2026 09:04Z). */
void test_callee_ends_when_a_hung_up_callers_disconnect_is_lost(void)
{
    goto_connected_callee();
    sess.car->anc.on = false;               /* as the M_END ack leaves it */
    sess.car->anc.kind = ANC_END;
    RESET_FAKE(fake_notify_disconnected);

    mock_set_uptime_ms(sess.car_last_rx_ms + 119000);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_CONNECTED, sess.conn_state, "its DISCONNECT may still come");
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms <= sess.car_last_rx_ms + 120000,
                             "the timer is armed for the end of the wait");

    uint64_t t = sess.car_last_rx_ms + 120000;
    mock_set_uptime_ms(t);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST, sess.teardown);
    TEST_ASSERT_EQUAL_UINT(0, sess.tx_retries_left);

    for (int i = 0; i < 400 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST_QUEUED, sess.teardown);
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(1, fake_notify_disconnected_fake.call_count);
}

/* A station set to transmit MFSK only (arq:mfsk_tx_only) keys the
 * watchdog's DISCONNECT on its floor too, not on the control mode. */
void test_watchdog_disconnect_mfsk_only(void)
{
    goto_connected();
    atomic_store(&arq_tx_mfsk_only, 1);
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    uint64_t lost = sess.car_last_rx_ms + 241000;
    mock_set_uptime_ms(lost);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    for (int i = 0; i < 200 && !arq_td_sent(&sess); i++)
    {
        lost += 100;
        mock_set_uptime_ms(lost);
        if (lost >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    int mode = fake_send_tx_frame_fake.arg1_val;
    atomic_store(&arq_tx_mfsk_only, 0);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST_QUEUED, sess.teardown);   /* queued, still the watchdog's */
    TEST_ASSERT_EQUAL_INT_MESSAGE(sess.floor_mode, mode, "MFSK only");
}

/* A deferred APP_DISCONNECT that never drains must still tear down once the
 * drain deadline elapses — guarantees the rig is not keyed indefinitely
 * after the host disconnects (the "Mercury kept hanging on" report). */
void test_disconnect_drain_timeout_forces_teardown(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;

    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    /* Advance past the drain budget (the configured one, or the carousel's
     * for its rung where an exchange is slower) and feed any event. */
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    TEST_ASSERT_TRUE(sess.teardown_deadline_ms >= 1000 + (uint64_t)ARQ_DISCONNECT_DRAIN_TIMEOUT_S * 1000);
    mock_set_uptime_ms(sess.teardown_deadline_ms + 1000);
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
}


































/* ---- Bench run 12: a DISCONNECT right behind a frame that invited a reply ----
 *
 * The host hung up while a frame handing the peer the turn (1.9.x's TURN_ACK)
 * was on the air.  The DISCONNECT keyed 42 ms after it ended, the peer keyed
 * its reply 0.9 s later (it never listened), and both were lost. */

/* The same, behind a keydown longer than the deferral cap: an MFSK floor
 * round is 27 s, and the shared 10 s cap ran out while we were still keyed.
 * The DISCONNECT keyed 22 ms after the round, over the peer's ACK pattern;
 * neither decoded, and the teardown took two retries and 46 s (NW8L-KA8RYU,
 * IONOS MPD -5 dB, 1.9.22).  Our own keydown has its own cap; its end starts
 * the DISCONNECT's budget afresh. */
static uint64_t run_disconnect_deferrals_until(uint64_t until)
{
    while (fake_send_tx_frame_fake.call_count == 0 && sess.deadline_ms && sess.deadline_ms <= until)
    {
        mock_set_uptime_ms(sess.deadline_ms);
        arq_event_t ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    return time_now_ms();
}

/* As on air: the host hung up with data undelivered, the drain ran out, and
 * the teardown starts with the peer still answering. */
static void goto_teardown_past_the_drain(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    mock_set_uptime_ms(sess.teardown_deadline_ms + 10);
    sess.car_last_rx_ms = time_now_ms() - 2000;     /* the peer is live */
    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
}

void test_disconnect_waits_out_a_long_keydown(void)
{
    goto_teardown_past_the_drain();

    /* our 27 s floor round is on the air */
    uint64_t start = time_now_ms();
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    RESET_FAKE(fake_send_tx_frame);
    run_disconnect_deferrals_until(start + 27000);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_send_tx_frame_fake.call_count,
        "the DISCONNECT keyed while our own round was still on the air");

    mock_set_uptime_ms(start + 27000);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE_MESSAGE(arq_td_out(&sess), "that was the old keydown");
    uint64_t end = time_now_ms();
    uint64_t sent = run_disconnect_deferrals_until(end + 30000);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_FALSE_MESSAGE(arq_td_out(&sess), "DISCONNECT only queued");
    TEST_ASSERT_TRUE_MESSAGE(sent >= end + ARQ_ISS_POST_ACK_GUARD_MS,
        "the DISCONNECT keyed inside the reply window of our round");
}

/* A TX_COMPLETE that never comes does not hold the DISCONNECT for ever. */
void test_disconnect_keyed_deferral_is_bounded(void)
{
    goto_teardown_past_the_drain();
    uint64_t start = time_now_ms();
    arq_event_t ev;
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    RESET_FAKE(fake_send_tx_frame);
    uint64_t sent = run_disconnect_deferrals_until(start + 60000);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_TRUE(sent <= start + 40000);
}

static void receive_first_disconnect_copy(int mode)
{
    goto_connected();
    if (mode == MERCURY_MODE_MFSK_N32)
        sess.floor_mode = mode;
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    ev.disconnect_bytes = arq_protocol_mode_timing(mode)->payload_bytes;
    ev.disconnect_more = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

/* The next copy never decodes. We still answer after one frame, and
 * don't let a redial put that ACK over the announced frame. */
void test_disconnect_reply_waits_out_the_announced_copy(void)
{
    receive_first_disconnect_copy(ARQ_CONTROL_MODE);
    uint64_t air = (uint64_t)(arq_protocol_mode_timing(ARQ_CONTROL_MODE)->frame_duration_s * 1000.0f);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + air + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
    connect_to("DST2");
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.pending_connect_call);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_STRING("DST2", sess.remote_call);
}

void test_deferred_disconnect_reply_redial_can_be_cancelled(void)
{
    receive_first_disconnect_copy(MERCURY_MODE_MFSK);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + 13500 + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
    connect_to("DST2");
    TEST_ASSERT_EQUAL_STRING("DST2", sess.pending_connect_call);
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_STRING("", sess.pending_connect_call);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);
}

void test_bw500_stop_listen_cancels_the_wait_and_redial(void)
{
    receive_first_disconnect_copy(MERCURY_MODE_MFSK_N32);
    connect_to("DST2");
    TEST_ASSERT_EQUAL_STRING("DST2", sess.pending_connect_call);
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_STRING("", sess.pending_connect_call);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

void test_lost_link_disconnect_at_bw500_waits_one_floor_frame(void)
{
    receive_first_disconnect_copy(MERCURY_MODE_MFSK_N32);
    uint64_t due = time_now_ms() + 27000 + ARQ_CHANNEL_GUARD_MS;
    TEST_ASSERT_EQUAL_UINT64(due, sess.deadline_ms);

    /* A repeated announcement cannot keep extending the wait. */
    mock_set_uptime_ms(due - 1000);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    ev.disconnect_more = true;
    ev.disconnect_bytes = arq_protocol_mode_timing(MERCURY_MODE_MFSK_N32)->payload_bytes;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(due, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);
}

void test_bw500_first_copy_alone_notifies_only_after_reply(void)
{
    receive_first_disconnect_copy(MERCURY_MODE_MFSK_N32);
    uint64_t due = time_now_ms() + 27000 + ARQ_CHANNEL_GUARD_MS;
    mock_set_uptime_ms(due - 1);
    TEST_ASSERT_EQUAL_UINT64(due, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
    mock_set_uptime_ms(due);
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NOTIFYING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
}

void test_unexpected_disconnect_size_cannot_reserve_a_floor_frame(void)
{
    goto_connected();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    ev.disconnect_more = true;
    ev.disconnect_bytes = ARQ_FRAME_HDR_SIZE;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
}

/* Bench run 14: the peer's DISCONNECT decoded 186 ms before its TX_COMPLETE
 * (a frame decodes before its tail has played out), our reply keyed 40 ms
 * later and clipped it.  The reply waits one reply guard, like every other
 * answer. */
void test_disconnect_reply_waits_one_reply_guard(void)
{
    goto_connected();
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_send_tx_frame_fake.call_count,
        "replied to the DISCONNECT without a guard");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    TEST_ASSERT_TRUE(sess.deadline_ms >= time_now_ms() + ARQ_CHANNEL_GUARD_MS);

    /* LISTEN ON inside the guard must not drop the owed reply. */
    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);

    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_LISTENING, sess.conn_state,
        "the listen intent given during the guard was lost");
}

/* A peer's DISCONNECT while our TX backlog is queued still ends the session
 * at once (reply after one reply guard): the peer's application has hung up,
 * and its end delivers nothing more, so holding the session open to drain
 * would only delay the teardown (#392, #398). */
void test_rx_disconnect_with_backlog_ends_at_once(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;  /* bytes still queued */

    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
}

static void cancel_before_reply(bool abort)
{
    goto_connected();
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);
    uint64_t due = sess.deadline_ms;

    ev = make_event(abort ? ARQ_EV_APP_DISCONNECT : ARQ_EV_APP_STOP_LISTEN);
    ev.abort = abort;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_FALSE(arq_fsm_notice_owed(&sess));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);

    /* The event loop reads the deadline after the host events. Even
     * an earlier keydown finishing here must not rearm the reply. */
    mock_set_uptime_ms(due);
    TEST_ASSERT_GREATER_THAN_INT(0, arq_fsm_timeout_ms(&sess, due));
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
}

void test_listen_off_drops_an_unsent_reply(void)
{
    cancel_before_reply(false);
}

void test_abort_drops_an_unsent_reply(void)
{
    cancel_before_reply(true);
}

void test_graceful_disconnect_keeps_the_reply_and_listen_off_lets_it_finish(void)
{
    goto_connected();
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_disconnected);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NOTIFYING, sess.teardown);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* The host hears one DISCONNECTED per session.  arq.c answers a host
 * DISCONNECT or ABORT at once only when the FSM owes none: a session ended on
 * the peer's DISCONNECT is no longer active, but its notice still waits for
 * our reply to go out, so it is owed until then (#493). */
void test_notice_owed_until_the_reply_is_out(void)
{
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_notice_owed(&sess), "no session, yet a notice owed");
    goto_connected();
    TEST_ASSERT_TRUE(arq_fsm_notice_owed(&sess));
    RESET_FAKE(fake_notify_disconnected);

    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_TRUE_MESSAGE(arq_fsm_notice_owed(&sess),
        "ended on the peer's DISCONNECT: the notice is still to come");

    ev = make_event(ARQ_EV_TIMER_ACK);                 /* the reply keys */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(arq_fsm_notice_owed(&sess));
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);

    ev = make_event(ARQ_EV_TX_COMPLETE);               /* ...and is out */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_notice_owed(&sess), "the notice went, yet still owed");
}


/* ABORT cuts what is on the air (arq.c), but not the keydown that tells the
 * peer the session is over: nothing follows a cut one.  On air, K7EK
 * 2026-11-24 20:30:34Z, BPQ32's ABORT cut a 26.5 s MFSK500 DISCONNECT 3.7 s
 * in, and KG9NI sat out its 240 s watchdog.  The caller's DISCONNECT: */
void test_keydown_tells_peer_caller_disconnect(void)
{
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_keydown_tells_peer(&sess), "no session");
    goto_disconnecting_caller_held();
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_keydown_tells_peer(&sess), "its DISCONNECT not keyed yet");
    send_our_disconnect();
    TEST_ASSERT_TRUE_MESSAGE(arq_fsm_keydown_tells_peer(&sess), "our DISCONNECT on the air");
}

void test_disconnect_retry_has_its_own_queue_gap(void)
{
    goto_teardown_past_the_drain();
    send_our_disconnect();
    TEST_ASSERT_TRUE(sess.tx_retries_left > 0);
    for (int attempt = 0; attempt < 2; attempt++)
    {
        if (attempt)
        {
            RESET_FAKE(fake_send_tx_frame);
            run_disconnect_deferrals_until(time_now_ms() + 60000);
            TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
        }
        TEST_ASSERT_TRUE(arq_td_sent(&sess));
        TEST_ASSERT_EQUAL_INT(ARQ_TD_QUEUED, sess.teardown);
        TEST_ASSERT_FALSE(arq_td_out(&sess));
        TEST_ASSERT_FALSE(arq_fsm_expect_pattern(&sess, time_now_ms()));
        arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_TD_SENT, sess.teardown);
        TEST_ASSERT_FALSE(arq_td_out(&sess));
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_TRUE(arq_td_out(&sess));
        TEST_ASSERT_TRUE(arq_fsm_expect_pattern(&sess, time_now_ms()));
    }
}

/* ...the callee's, in a slot of the caller's (car_io_end): */
void test_keydown_tells_peer_callee_disconnect(void)
{
    goto_connected();
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_keydown_tells_peer(&sess), "a session's own rounds are cut");
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    sess.teardown = ARQ_TD_SENT;            /* car_io_end: the DISCONNECT in my slot */
    TEST_ASSERT_TRUE(arq_fsm_keydown_tells_peer(&sess));
}

/* ...and our reply to the peer's DISCONNECT, from when it keys until it is
 * out. */
void test_keydown_tells_peer_reply(void)
{
    goto_connected();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE_MESSAGE(arq_fsm_keydown_tells_peer(&sess), "the reply not keyed yet");
    ev = make_event(ARQ_EV_TIMER_ACK);                 /* the reply keys */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(arq_fsm_keydown_tells_peer(&sess));
    ev = make_event(ARQ_EV_TX_COMPLETE);               /* ...and is out */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(arq_fsm_keydown_tells_peer(&sess));
}


/* ---- A callee that ended, its caller still polling (linger) ---- */

/* A callee in a session with PU2UIT (0x21). */
static void goto_connected_callee(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "PU2UIT", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

/* The callee's host ABORTs: its one DISCONNECT goes out (out of turn, by its
 * key-by time) and nothing answers it.  Followed on the FSM's own deadlines
 * until the session has ended. */
static void callee_ends_unanswered_at(int snr_x10)
{
    goto_connected_callee();
    sess.local_snr_x10 = snr_x10;
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    uint64_t t = time_now_ms();
    for (int i = 0; i < 2000 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(arq_td_sent(&sess), "the ABORT's DISCONNECT never went");
    ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_cancelpending);
}

static void callee_ends_unanswered(void)
{
    callee_ends_unanswered_at(ARQ_SNR_X10_UNKNOWN);
}

/* A frame of the caller's session, decoded age_ms after it ended. */
static void hear(const uint8_t *bytes, size_t len, int mode, bool control, uint32_t age_ms)
{
    arq_event_t ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id   = sess.session_id;
    ev.mode         = mode;
    ev.from_control = control;
    ev.rx_age_ms    = age_ms;
    memcpy(ev.payload, bytes, len);
    ev.payload_len  = len;
    arq_fsm_dispatch(&sess, &ev);
}

/* The caller's poll on the control mode: an ack asking for nothing, or (type
 * 3) the ack of a caller whose application has hung up. */
static void hear_poll(int type, bool deaf)
{
    uint8_t b[CAR_POLL_BYTES] = {0};
    b[0] = (uint8_t)(type << 6 | (deaf ? 1 : 0));
    hear(b, sizeof b, sess.control_mode, true, 0);
}

/* A frame of the caller's round on the floor, left frames still to come. */
static void hear_round_frame(int left, bool deaf)
{
    uint8_t b[16] = {0};
    b[0] = (uint8_t)(left << 4);
    b[5] = deaf ? 1 : 0;                    /* the first segment header's flags */
    hear(b, sizeof b, sess.floor_mode, false, 0);
}

/* The slot a frame left us has opened: our DISCONNECT keys. */
static void slot_opens(void)
{
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
}

static void slot_opens_as(arq_event_id_t id)
{
    TEST_ASSERT_EQUAL_INT(id, sess.deadline_event);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(id);
    arq_fsm_dispatch(&sess, &ev);
}

static void keydown_ends(void)
{
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
}

/* Without a pattern sender the reply is a DISCONNECT frame, built a
 * guard after the callee has already entered DISCONNECTED. */
void test_disconnect_reply_keeps_measured_zero_db(void)
{
    goto_connected_callee();
    sess.local_snr_x10 = 0;
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_REPLYING, sess.teardown);

    RESET_FAKE(fake_send_tx_frame);
    fake_send_tx_frame_fake.custom_fake = keep_sent_call;
    slot_opens();
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_HEX8(128, sent_call[ARQ_HDR_SNR_IDX]);
    TEST_ASSERT_EQUAL_INT(ARQ_SNR_X10_UNKNOWN, sess.local_snr_x10);
    keydown_ends();
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

void test_disconnect_linger_keeps_the_estimate_until_a_new_call(void)
{
    callee_ends_unanswered_at(-60);
    fake_send_tx_frame_fake.custom_fake = keep_sent_call;
    hear_poll(0, false);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_HEX8(122, sent_call[ARQ_HDR_SNR_IDX]);
    keydown_ends();

    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "OTHER", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_SNR_X10_UNKNOWN, sess.local_snr_x10);
}

/* On air, K7EK <- N3JXB 2026-11-26 19:30:41Z: N3JXB missed K7EK's DISCONNECT
 * and polled for 70 s; K7EK's decoders locked on its polls and, the seed
 * gone, could not read them.  Now the seed stays, and a poll is answered
 * with the DISCONNECT in the poll's response slot: TG_MS after its end, as
 * the session's callee keys. */
void test_linger_answers_a_callers_poll_in_its_slot(void)
{
    callee_ends_unanswered();
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_FALSE(arq_fsm_expect_pattern(&sess, time_now_ms()));

    uint64_t heard = time_now_ms();
    hear_poll(0, false);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);   /* the slot first */
    TEST_ASSERT_EQUAL_UINT64(heard + 200 + ARQ_ISS_POST_ACK_GUARD_MS, sess.deadline_ms);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(sess.control_mode, fake_send_tx_frame_fake.arg1_val);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);

    keydown_ends();
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_TRUE_MESSAGE(arq_fsm_expect_pattern(&sess, time_now_ms()), "the caller's ACK of it is listened for");
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
}

/* At the floor the caller's round is two MFSK frames.  Answered at the
 * first, the DISCONNECT (13.5 s) went over the second; only the frame that
 * ends the keydown is answered, on the floor where the caller said it hears
 * us below the control mode. */
static void no_pattern(int kind) { (void)kind; }

void test_linger_answers_only_the_end_of_a_keydown(void)
{
    /* The floor's patterns, as the modem has them: the caller's slot for an
     * answer below the control mode is one MFSK frame (carousel.c, s_ctl_for). */
    arq_fsm_callbacks_t cbs = test_callbacks;
    cbs.send_pattern = no_pattern;
    arq_fsm_set_callbacks(&cbs);
    callee_ends_unanswered();
    hear_round_frame(1, true);
    TEST_ASSERT_NOT_EQUAL_INT_MESSAGE(ARQ_EV_TIMER_ACK, sess.deadline_event, "answered inside the keydown");
    hear_round_frame(0, true);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(sess.floor_mode, fake_send_tx_frame_fake.arg1_val);
}

/* ...and only where it fits the slot the caller keeps: a station that keys
 * MFSK only has a 13.5 s DISCONNECT, which a slot for a control-mode answer
 * does not hold. */
void test_linger_answers_only_where_it_fits(void)
{
    callee_ends_unanswered();
    atomic_store(&arq_tx_mfsk_only, true);
    hear_poll(0, false);
    atomic_store(&arq_tx_mfsk_only, false);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
}

/* Not a frame decoded too late to answer, nor the ack of a caller whose
 * application has hung up (it opens no slot: its DISCONNECT follows). */
void test_linger_does_not_answer_a_late_frame_or_an_end_ack(void)
{
    callee_ends_unanswered();
    uint8_t b[CAR_POLL_BYTES] = {0};
    hear(b, sizeof b, sess.control_mode, true, 5000);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    hear_poll(3, false);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
}

/* At most ARQ_LINGER_REPLIES answers; the last one's end ends the linger. */
void test_linger_answers_at_most_twice(void)
{
    callee_ends_unanswered();
    for (int i = 0; i < ARQ_LINGER_REPLIES + 2; i++)
    {
        hear_poll(0, false);
        if (sess.deadline_event == ARQ_EV_TIMER_ACK)
        {
            slot_opens();
            keydown_ends();
        }
    }
    TEST_ASSERT_EQUAL_INT(ARQ_LINGER_REPLIES, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
}

/* A caller that heard our DISCONNECT again answers with an ACK pattern and
 * leaves: the linger ends there, not at ARQ_LINGER_MS.  A pattern before any
 * answer of ours is the caller's own keydown, and ends nothing. */
void test_linger_ends_on_the_callers_ack(void)
{
    callee_ends_unanswered();
    arq_event_t pat = make_event(ARQ_EV_RX_PATTERN);
    arq_fsm_dispatch(&sess, &pat);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);

    hear_poll(0, false);
    slot_opens();
    keydown_ends();
    arq_fsm_dispatch(&sess, &pat);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
}

/* ARQ_LINGER_MS with nothing heard: the seed goes, broadcast decodes again. */
void test_linger_ends_after_its_time(void)
{
    callee_ends_unanswered();
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT64(sess.state_enter_ms + ARQ_LINGER_MS, sess.deadline_ms);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    hear_poll(0, false);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

/* The id of a late ACCEPT can match the session we just answered.
 * We are the callee: only a poll gives us a slot to reply in. */
void test_stale_accept_does_not_key_during_linger(void)
{
    callee_ends_unanswered();
    uint64_t end = sess.deadline_ms;
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(end, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
}

void test_stale_accept_leaves_the_linger_poll_slot_alone(void)
{
    callee_ends_unanswered();
    hear_poll(0, false);
    uint64_t slot = sess.deadline_ms;
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(slot, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
    slot_opens();
    TEST_ASSERT_EQUAL_UINT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_LINGER_REPLIES - 1, sess.tx_retries_left);
    keydown_ends();
}

void test_stale_accept_does_not_rearm_an_expired_keyed_linger(void)
{
    callee_ends_unanswered();
    hear_poll(0, false);
    slot_opens();
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(sess.deadline_ms);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(1, fake_send_tx_frame_fake.call_count);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
}

/* ...but not under an answer still on the air: the linger (and the host it
 * holds) lasts until that DISCONNECT is out. */
void test_linger_outlasts_its_time_while_an_answer_is_keyed(void)
{
    callee_ends_unanswered();
    hear_poll(0, false);
    slot_opens();
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(sess.state_enter_ms + ARQ_LINGER_MS);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

/* ...nor under an answer keyed at its very end, before the transmission has
 * even started: the linger's end waits for that DISCONNECT's air. */
void test_linger_keyed_at_its_end_waits_for_the_air(void)
{
    callee_ends_unanswered();
    mock_set_uptime_ms(sess.state_enter_ms + ARQ_LINGER_MS - 1500);
    hear_poll(0, false);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms > time_now_ms() + 3000,
        "the linger's end fires before the DISCONNECT has keyed");
    TEST_ASSERT_TRUE(arq_fsm_keydown_tells_peer(&sess));   /* an ABORT leaves it on the air */
    arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(sess.state_enter_ms + ARQ_LINGER_MS + 2000);   /* its time up, keyed */
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LINGER, sess.teardown);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
}

/* LISTEN OFF (a scanner hopping) ends it: the radio is the host's again. */
void test_linger_ends_at_listen_off(void)
{
    callee_ends_unanswered();
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    hear_poll(0, false);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

/* A new CALL ends it, and is answered as any other. */
void test_linger_ends_at_a_new_call(void)
{
    callee_ends_unanswered();
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "OTHER", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

/* The caller's own DISCONNECT ends it: nothing left to tell. */
void test_linger_ends_at_the_callers_disconnect(void)
{
    callee_ends_unanswered();
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
}

/* A caller that ended has nobody to poll it (the callee keys only in its
 * slots): no linger, the seed goes at once. */
void test_no_linger_on_the_caller(void)
{
    goto_disconnecting_caller();
    for (int i = 0; i < 200 && sess.conn_state == ARQ_CONN_DISCONNECTING; i++)
    {
        if (sess.tx_active) {
            arq_event_t tx = make_event(ARQ_EV_TX_COMPLETE);
            arq_fsm_dispatch(&sess, &tx);
            continue;
        }
        if (sess.deadline_ms == UINT64_MAX) break;
        mock_set_uptime_ms(sess.deadline_ms);
        arq_event_t ev = make_event(sess.deadline_event);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

/* Nor after the watchdog: 240 s of silence, nobody polling. */
void test_no_linger_after_the_watchdog(void)
{
    goto_connected_callee();
    uint64_t t = sess.car_last_rx_ms + 241000;
    mock_set_uptime_ms(t);
    arq_event_t ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LOST, sess.teardown);
    for (int i = 0; i < 400 && !arq_td_sent(&sess); i++)
    {
        t += 100;
        mock_set_uptime_ms(t);
        if (t >= sess.deadline_ms)
        {
            ev = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &ev);
        }
    }
    keydown_ends();
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

void test_no_linger_after_an_answered_disconnect(void);

/* The caller's DISCONNECT heard again, back in LISTENING: it did not hear our
 * ACK pattern, and unanswered it ended on its timeout.  Answered with the same
 * pattern on the session's seed, the host told nothing more. */
static uint16_t pattern_seeds[16];
static int patterns;
static void seeded_pattern(int kind) { (void)kind; pattern_seeds[patterns++ % 16] = sess.crc_seed; }

static void hear_disconnect(arq_session_t *s, uint8_t id)
{
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = id;
    arq_fsm_dispatch(s, &ev);
}

/* While our answer to a late ACCEPT is queued, a RETRY deadline is
 * not the callee's invitation to answer a repeated DISCONNECT. */
void test_late_reply_backstop_is_not_a_repeat_window(void)
{
    arq_fsm_callbacks_t cbs = test_callbacks;
    cbs.send_pattern = seeded_pattern;
    arq_fsm_set_callbacks(&cbs);
    queue_late_reply();
    uint64_t aired = sess.deadline_ms;
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_UINT64(aired, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    TEST_ASSERT_EQUAL_HEX16(0, sess.crc_seed);
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
}

void test_late_reply_completion_during_listen_off_releases_the_deadline(void)
{
    queue_late_reply();
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
}

void test_late_reply_expiry_while_not_listening_frees_the_timer(void)
{
    queue_late_reply();
    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(sess.deadline_ms != UINT64_MAX);
    mock_set_uptime_ms(sess.deadline_ms);
    TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
    /* As in the event loop: clear the timer before dispatch. */
    sess.deadline_ms = UINT64_MAX;
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
}

/* A callee's session ended on the caller's DISCONNECT, answered once. */
static uint16_t callee_answered_the_end(void)
{
    static arq_fsm_callbacks_t cbs;
    cbs = test_callbacks;
    cbs.send_pattern = seeded_pattern;
    arq_fsm_set_callbacks(&cbs);
    patterns = 0;
    goto_connected_callee();
    uint16_t seed = sess.crc_seed;
    hear_disconnect(&sess, sess.session_id);
    slot_opens();
    keydown_ends();
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(1, patterns);
    TEST_ASSERT_TRUE_MESSAGE(arq_fsm_finished(&sess), "the wait for a repeat holds up nothing");
    RESET_FAKE(fake_notify_disconnected);
    RESET_FAKE(fake_send_tx_frame);
    return seed;
}

static void test_repeat_guard_then_other_call(void)
{
    uint16_t old = callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_HEX16(old, sess.crc_seed);
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x40;
    strcpy(ev.remote_call, "AA1B");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_HEX16_MESSAGE(0, sess.crc_seed, "old seed before the next ACCEPT");
}

static void test_repeat_guard_then_other_call_and_late_data(void)
{
    callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x40;
    strcpy(ev.remote_call, "AA1B");
    arq_fsm_dispatch(&sess, &ev);
    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.payload_len = 8;
    /* No test_dispatch: it would synthesize an ACCEPT. */
    (arq_fsm_dispatch)(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, fake_notify_connected_fake.call_count, "connected before ACCEPT");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* The event loop dispatches queued frames before checking the deadline. */
static void test_late_repeat_before_expiry_event(void)
{
    callee_answered_the_end();
    uint64_t deadline = sess.deadline_ms;
    mock_set_uptime_ms(deadline + 1);
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_HEX16(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    TEST_ASSERT_EQUAL_INT(1, patterns);
}

static void test_repeat_guard_second_decode_and_other_tx(void)
{
    uint16_t old = callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    uint64_t deadline = sess.deadline_ms;
    mock_set_uptime_ms(deadline - 100);
    arq_event_t ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
    TEST_ASSERT_EQUAL_HEX16(old, sess.crc_seed);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(2, patterns);
    TEST_ASSERT_EQUAL_HEX16(old, pattern_seeds[1]);
    TEST_ASSERT_FALSE(arq_fsm_finished(&sess));
    keydown_ends();
    TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
}

void test_stale_accept_leaves_a_repeat_answer_alone(void)
{
    uint16_t seed = callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    uint64_t slot = sess.deadline_ms;
    arq_event_t old = make_event(ARQ_EV_RX_ACCEPT);
    old.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &old);
    TEST_ASSERT_EQUAL_UINT64(slot, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT(0, fake_send_tx_frame_fake.call_count);
    slot_opens();
    TEST_ASSERT_EQUAL_INT(2, patterns);
    TEST_ASSERT_EQUAL_HEX16(seed, pattern_seeds[1]);
    keydown_ends();
}

void test_a_repeated_disconnect_is_answered_again(void)
{
    uint16_t seed = callee_answered_the_end();
    for (int i = 2; i <= 3; i++)
    {
        hear_disconnect(&sess, sess.session_id);
        TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);
        TEST_ASSERT_FALSE_MESSAGE(arq_fsm_finished(&sess), "the station ID waits for the answer");
        slot_opens();
        TEST_ASSERT_EQUAL_INT(i, patterns);
        TEST_ASSERT_EQUAL_HEX16_MESSAGE(seed, pattern_seeds[i - 1], "the caller takes only its session's");
        keydown_ends();
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
        TEST_ASSERT_EQUAL_MESSAGE(0, sess.crc_seed, "plain frames only again");
        TEST_ASSERT_TRUE(arq_fsm_finished(&sess));
    }
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_notify_disconnected_fake.call_count, "the host was told already");
}

/* Not another session's, not after its time, not once the station has moved
 * on, and not after a session that ended any other way. */
void test_a_repeated_disconnect_is_answered_only_in_its_wait(void)
{
    callee_answered_the_end();
    hear_disconnect(&sess, (uint8_t)(sess.session_id + 2));
    TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_RETRY, sess.deadline_event);
    mock_set_uptime_ms(sess.deadline_ms);
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(UINT64_MAX, sess.deadline_ms, "its time was over");

    callee_answered_the_end();
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(UINT64_MAX, sess.deadline_ms, "a LISTEN OFF ends the wait");

    test_no_linger_after_an_answered_disconnect();     /* our own end, acknowledged */
    hear_disconnect(&sess, sess.session_id);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
}

/* A LISTEN OFF or a CALL before the answer has gone: it is dropped with its
 * seed. */
void test_a_new_call_drops_the_answer_to_a_repeat(void)
{
    callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x40;
    strncpy(ev.remote_call, "AA1B", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    slot_opens_as(ARQ_EV_TIMER_RETRY);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, patterns, "only the first session's answer");

    callee_answered_the_end();
    hear_disconnect(&sess, sess.session_id);
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
}

/* A session the caller acknowledged ending leaves no linger. */
void test_no_linger_after_an_answered_disconnect(void)
{
    goto_connected_callee();
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    ev.abort = true;
    arq_fsm_dispatch(&sess, &ev);
    sess.teardown = ARQ_TD_SENT;            /* car_io_end: the DISCONNECT in my slot */
    ev = make_event(ARQ_EV_RX_PATTERN);     /* the caller's ACK */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_NONE, sess.teardown);
    TEST_ASSERT_EQUAL(0, sess.crc_seed);
}

/* ---- Timeout tests ---- */

/* CALL timeout returns to the pre-call status.  The app had LISTEN enabled
 * before placing the call, so an exhausted call must fall back to LISTENING
 * (not DISCONNECTED) -- the connection status returns to where it was. */
void test_call_timeout(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    /* Exhaust retries */
    for (int i = 0; i < ARQ_CALL_RETRY_SLOTS_DEFAULT + 2; i++) {
        ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
        if (sess.conn_state == ARQ_CONN_LISTENING)
            break;
    }

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* Place a call with RETRIES-many CALLs and let them come due every 24 s, the
 * longest call interval (the floor's), with nothing answering.  Returns when
 * the call ends; *last_call_ms is when the last CALL was keyed. */
static int call_unanswered(int retries, uint64_t *last_call_ms)
{
    atomic_store(&arq_call_retry_slots, retries);
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    *last_call_ms = time_now_ms();
    for (int i = 0; i < retries + 2 && sess.conn_state == ARQ_CONN_CALLING; i++) {
        unsigned before = fake_send_tx_frame_fake.call_count;
        mock_set_uptime_ms(time_now_ms() + 24000);
        ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
        if (fake_send_tx_frame_fake.call_count != before) *last_call_ms = time_now_ms();
    }
    return (int)fake_send_tx_frame_fake.call_count;
}

/* RETRIES 20 (BPQ32) is ~8 min of CALLs; arq:call_max_s (300 s) ends it:
 * no CALL is keyed past the cap, and the call ends at the first CALL due
 * after it.  On air K7EK called an unanswering path for 479 s, 18 times. */
void test_call_gives_up_at_call_max_s(void)
{
    uint64_t start = time_now_ms(), last;
    int calls = call_unanswered(20, &last);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_TRUE(last - start < (uint64_t)ARQ_CALL_MAX_S_DEFAULT * 1000);
    TEST_ASSERT_TRUE(time_now_ms() - start >= (uint64_t)ARQ_CALL_MAX_S_DEFAULT * 1000);
    TEST_ASSERT_TRUE(time_now_ms() - start < (uint64_t)ARQ_CALL_MAX_S_DEFAULT * 1000 + 24000);
    TEST_ASSERT_TRUE(calls < 1 + 20);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
}

/* ---- A callee taking another caller (RX_RIVAL) ---- */

/* A CALL to `called` from `caller`, decoded: not for us. */
static void hear_rival_call(const char *caller, const char *called)
{
    arq_event_t ev = make_event(ARQ_EV_RX_RIVAL);
    ev.car_called_crc = arq_protocol_callsign_crc16(called);
    ev.rival_caller_crc = arq_protocol_callsign_crc16(caller);
    snprintf(ev.remote_call, sizeof(ev.remote_call), "%s", caller);
    arq_fsm_dispatch(&sess, &ev);
}

/* An ACCEPT from `answering` to `caller`, decoded: not for us. */
static void hear_rival_accept(const char *answering, const char *caller)
{
    arq_event_t ev = make_event(ARQ_EV_RX_RIVAL);
    ev.rival_accept = true;
    ev.car_called_crc = arq_protocol_callsign_crc16(answering);
    ev.rival_caller_crc = arq_protocol_callsign_crc16(caller);
    arq_fsm_dispatch(&sess, &ev);
}

/* Our CONNECT to `dst`, from `me`, on BW2300 (the CALL frame needs one). */
static void start_call(const char *me, const char *dst)
{
    snprintf(arq_conn.my_call_sign, sizeof(arq_conn.my_call_sign), "%s", me);
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    snprintf(ev.remote_call, sizeof(ev.remote_call), "%s", dst);
    arq_fsm_dispatch(&sess, &ev);
}

/* Fire TIMER_RETRY at every deadline until t_end; the CALLs sent meanwhile,
 * and when the first of them went (*first, 0: none). */
static unsigned run_calling_until_at(uint64_t t_end, uint64_t *first)
{
    unsigned before = fake_send_tx_frame_fake.call_count;
    if (first) *first = 0;
    while (sess.conn_state == ARQ_CONN_CALLING && sess.deadline_ms <= t_end) {
        mock_set_uptime_ms(sess.deadline_ms);
        arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
        if (first && !*first && fake_send_tx_frame_fake.call_count > before)
            *first = time_now_ms();
    }
    if (time_now_ms() < t_end) mock_set_uptime_ms(t_end);
    return fake_send_tx_frame_fake.call_count - before;
}

static unsigned run_calling_until(uint64_t t_end)
{
    return run_calling_until_at(t_end, NULL);
}

/* On air, KG9NI calling K7EK (1.9.26, 2026-11-26 22:21Z): N3JXB's CALLs to
 * K7EK decoded, and KG9NI's next CALLs went over the K7EK-N3JXB session.
 * Now no CALL is keyed for ARQ_CALL_RIVAL_HOLD_MS after it, no retry slot
 * is spent, and the CALLs resume within the spread after. */
void test_call_holds_while_callee_takes_another_caller(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);

    hear_rival_call("RIVAL", "DST1");
    int slots = sess.tx_retries_left;
    uint64_t heard = time_now_ms(), first;
    TEST_ASSERT_EQUAL_UINT(0, run_calling_until(heard + ARQ_CALL_RIVAL_HOLD_MS - 1));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(slots, sess.tx_retries_left);
    TEST_ASSERT_TRUE(run_calling_until_at(heard + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS,
                                          &first) >= 1);
    TEST_ASSERT_TRUE(first >= heard + ARQ_CALL_RIVAL_HOLD_MS);
}

/* A CALL to another station, or by one that is not our callee, holds nothing. */
void test_call_ignores_rival_for_other_station(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    hear_rival_call("RIVAL", "OTHER");
    hear_rival_accept("OTHER", "RIVAL");
    TEST_ASSERT_TRUE(run_calling_until(time_now_ms() + 60000) >= 1);
}

/* Our callee CALLing a third station is as busy: held as well. */
void test_call_holds_while_callee_calls_another(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    hear_rival_call("DST1", "OTHER");
    TEST_ASSERT_EQUAL_UINT(0, run_calling_until(time_now_ms() + 60000));
}

/* The callee's own ACCEPTs renew the hold: it is in that exchange. */
void test_call_hold_renewed_by_callees_accept(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    hear_rival_accept("DST1", "RIVAL");
    run_calling_until(time_now_ms() + 100000);
    hear_rival_accept("DST1", "RIVAL");               /* an ACCEPT again */
    uint64_t again = time_now_ms();
    TEST_ASSERT_EQUAL_UINT(0, run_calling_until(again + ARQ_CALL_RIVAL_HOLD_MS - 1));
    TEST_ASSERT_TRUE(run_calling_until(again + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS) >= 1);
}

/* An ACCEPT to our callee (it called someone, and was answered) holds too. */
void test_call_holds_while_callee_is_answered(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    hear_rival_accept("OTHER", "DST1");
    TEST_ASSERT_EQUAL_UINT(0, run_calling_until(time_now_ms() + 60000));
}

/* A third station that calls our callee and is never answered says the
 * callee is idle: its repeats do not extend the hold (#677 review: one
 * calling for its full 300 s held every other caller 480 s, 0 CALLs). */
void test_call_third_callers_repeats_do_not_extend_hold(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    uint64_t first_heard = time_now_ms(), first;
    unsigned calls = 0;
    for (int i = 0; i < 30; i++) {                  /* RIVAL calls for 300 s */
        hear_rival_call("RIVAL", "DST1");
        calls += run_calling_until_at(time_now_ms() + 10000, calls ? NULL : &first);
    }
    TEST_ASSERT_TRUE(calls >= 1);
    TEST_ASSERT_TRUE(first >= first_heard + ARQ_CALL_RIVAL_HOLD_MS);
    TEST_ASSERT_TRUE(first <= first_heard + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS);
}

/* A frame a decoder of ours catches renews nothing: it says nothing of whose
 * it is, and may be the callee's ACCEPT to us (#677 review). */
void test_call_hold_not_renewed_by_any_frame(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    hear_rival_call("RIVAL", "DST1");
    uint64_t heard = time_now_ms();
    mock_set_uptime_ms(heard + ARQ_CALL_RIVAL_HOLD_MS - 5000);
    sess.rx_frame_busy_until_ms = heard + ARQ_CALL_RIVAL_HOLD_MS - 1000;   /* a frame arriving */
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_TRUE(run_calling_until(heard + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS
                                       + ARQ_CALL_DECODE_WAIT_MS) >= 1);
}

/* Heard before our CONNECT: the first CALL waits too, and the call still has
 * all its CALLs once the hold ends. */
void test_call_first_waits_after_recent_rival(void)
{
    hear_rival_call("RIVAL", "DST1");
    uint64_t heard = time_now_ms();
    mock_set_uptime_ms(heard + 10000);
    start_call("ME", "DST1");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_RETRY_SLOTS + 1, sess.tx_retries_left);
    TEST_ASSERT_EQUAL_UINT(0, run_calling_until(heard + ARQ_CALL_RIVAL_HOLD_MS - 1));
    unsigned sent = run_calling_until(heard + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS);
    TEST_ASSERT_TRUE(sent >= 1);
    TEST_ASSERT_EQUAL_INT(ARQ_CALL_RETRY_SLOTS + 1 - (int)sent, sess.tx_retries_left);
}

/* Two callers that heard the same exchange do not key together at its end
 * (#677 review: A CONNECTed at +5 s, B at +40 s, both keyed at +180.000 s
 * and every retry after).  The spread is drawn per call. */
void test_call_rival_release_is_spread(void)
{
    const char *me[2] = { "STA-A", "STA-B" };
    uint64_t rel[2];
    uint64_t t0 = time_now_ms();
    for (int k = 0; k < 2; k++) {
        arq_fsm_init(&sess);
        RESET_FAKE(fake_send_tx_frame);
        mock_set_uptime_ms(t0);
        hear_rival_call("N3JXB", "K7EK");
        mock_set_uptime_ms(t0 + (k ? 40000 : 5000));
        start_call(me[k], "K7EK");
        TEST_ASSERT_TRUE(run_calling_until_at(t0 + ARQ_CALL_RIVAL_HOLD_MS + ARQ_CALL_RIVAL_SPREAD_MS,
                                              &rel[k]) >= 1);
        TEST_ASSERT_TRUE(rel[k] >= t0 + ARQ_CALL_RIVAL_HOLD_MS);
    }
    uint64_t d = rel[0] > rel[1] ? rel[0] - rel[1] : rel[1] - rel[0];
    TEST_ASSERT_TRUE(d >= 1500);                       /* a sync time apart, at least */
}

/* The hold does not stretch the call: arq:call_max_s ends it on time. */
void test_call_rival_hold_keeps_call_max_s(void)
{
    start_call("ME", "DST1");
    uint64_t start = time_now_ms();
    hear_rival_accept("DST1", "RIVAL");               /* the callee busy throughout */
    run_calling_until(start + 150000);
    hear_rival_accept("DST1", "RIVAL");
    run_calling_until(start + (uint64_t)ARQ_CALL_MAX_S_DEFAULT * 1000);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
}

/* arq:call_max_s = 0: the hold still ends, ARQ_CALL_RIVAL_MAX_MS into the
 * call, however long the callee stays busy (#677 review: an hour held, 4
 * retries left). */
void test_call_rival_hold_has_a_ceiling(void)
{
    arq_protocol_set_call_max_s(0);
    start_call("ME", "DST1");
    uint64_t start = time_now_ms();
    unsigned calls = 0;
    while (time_now_ms() < start + ARQ_CALL_RIVAL_MAX_MS - 1) {   /* an ACCEPT every 2 min */
        hear_rival_accept("DST1", "RIVAL");
        uint64_t next = time_now_ms() + 120000;
        calls += run_calling_until(next < start + ARQ_CALL_RIVAL_MAX_MS - 1
                                   ? next : start + ARQ_CALL_RIVAL_MAX_MS - 1);
    }
    TEST_ASSERT_EQUAL_UINT(0, calls);
    hear_rival_accept("DST1", "RIVAL");               /* still busy: we call */
    TEST_ASSERT_TRUE(run_calling_until(start + ARQ_CALL_RIVAL_MAX_MS + ARQ_CALL_RIVAL_SPREAD_MS) >= 1);
}

/* arq:call_max_s = 0: RETRIES alone decides, every CALL is sent. */
void test_call_max_s_zero_sends_every_retry(void)
{
    arq_protocol_set_call_max_s(0);
    uint64_t start = time_now_ms(), last;
    int calls = call_unanswered(20, &last);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1 + 20, calls);
    TEST_ASSERT_TRUE(last - start >= (uint64_t)ARQ_CALL_MAX_S_DEFAULT * 1000);
}

/* The default RETRIES ends well inside the cap: nothing changes for it. */
void test_call_max_s_leaves_default_retries_alone(void)
{
    uint64_t last;
    int calls = call_unanswered(ARQ_CALL_RETRY_SLOTS_DEFAULT, &last);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1 + ARQ_CALL_RETRY_SLOTS_DEFAULT, calls);
}

/* CALL timeout with NO listen intent falls back to DISCONNECTED. */
void test_call_timeout_no_listen(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    for (int i = 0; i < ARQ_CALL_RETRY_SLOTS_DEFAULT + 2; i++) {
        ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
        if (sess.conn_state == ARQ_CONN_DISCONNECTED)
            break;
    }

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* STOP_LISTEN returns to DISCONNECTED */
void test_stop_listen(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);

    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* FSM timeout_ms returns INT_MAX when idle */
void test_timeout_ms_idle(void)
{
    int ms = arq_fsm_timeout_ms(&sess, 1000);
    /* When DISCONNECTED with no deadline, should return INT_MAX or large value */
    TEST_ASSERT_GREATER_THAN(60000, ms);
}


/* ---- LISTEN OFF releases the radio (VARA semantics, host interlock) ----
 *
 * A host asserting a transmitter interlock or stopping a frequency scan sends
 * LISTEN OFF meaning "release the radio now". Honouring it only in LISTENING
 * left Mercury retrying CALL/ACCEPT on a channel another port had taken —
 * reported from the field as BPQ32 INTERLOCK being ignored, and as a scanner
 * that kept stepping frequencies while Mercury answered a connect request.
 */

void test_listen_off_drops_pending_accept(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    RESET_FAKE(fake_send_tx_frame);
    RESET_FAKE(fake_notify_cancelpending);

    /* Advance time past the LISTEN OFF grace period so the event is
     * acted on immediately rather than deferred (see ARQ_LISTEN_OFF_GRACE_MS). */
    mock_set_uptime_ms(4000);

    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    /* Must leave ACCEPTING: staying there keeps retrying ACCEPT on the air. */
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    /* The host must learn the pending connection is gone. */
    TEST_ASSERT_GREATER_THAN(0, fake_notify_cancelpending_fake.call_count);
    /* And listen intent is cleared, so we do not fall back into LISTENING. */
    TEST_ASSERT_FALSE(sess.listen_enabled);
}

void test_listen_off_drops_outgoing_call(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    /* Advance time past the LISTEN OFF grace period. */
    mock_set_uptime_ms(4000);

    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
}

/* A scanning host's hop is LISTEN OFF then LISTEN ON, 1 ms apart: the end of
 * the listening spell must be reported per event, or the MFSK call listeners
 * keep a CALL heard on the last channel and it is answered on this one. */
void test_listen_off_ends_listening_even_when_listen_on_follows(void)
{
    arq_event_t on  = make_event(ARQ_EV_APP_LISTEN);
    arq_event_t off = make_event(ARQ_EV_APP_STOP_LISTEN);
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, &on));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(arq_fsm_dispatch_ends_listening(&sess, &off));
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, &on));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    /* LISTEN OFF with nothing to stop ends nothing */
    TEST_ASSERT_TRUE(arq_fsm_dispatch_ends_listening(&sess, &off));
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, &off));
}

/* Answering a CALL keeps listening (the caller's MFSK CALLs must still be
 * heard while ACCEPTING).  A LISTEN OFF inside the grace is held, so nothing
 * ends yet; the timer that honours it does -- a deadline event, which arq.c
 * counts too. */
void test_accepting_listens_until_listen_off_is_honoured(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(1010);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x21;
    strncpy(ev.remote_call, "W1ABC", CALLSIGN_MAX_SIZE);
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, &ev));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, &ev));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    mock_set_uptime_ms(4000);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    /* no session after it: the control decoder is flushed too */
    TEST_ASSERT_EQUAL_INT(ARQ_LISTEN_ENDS_RELEASED, arq_fsm_dispatch_ends_listening(&sess, &ev));
    TEST_ASSERT_FALSE(arq_fsm_dispatch_ends_listening(&sess, NULL));
}

/* How listening ends decides which decoders drop what they hold.  A scan
 * hop's LISTEN OFF gives the radio back with no session: every decoder,
 * the DATAC16 one included, or a CALL that straddled the hop is answered on
 * the next channel (K7EK, 2026-11-07).  A CONNECT starts a session, whose
 * control decoder must keep running: only the MFSK listeners. */
void test_listen_off_releases_but_connect_starts_a_session(void)
{
    arq_event_t on  = make_event(ARQ_EV_APP_LISTEN);
    arq_event_t off = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &on);
    TEST_ASSERT_EQUAL_INT(ARQ_LISTEN_ENDS_RELEASED, arq_fsm_dispatch_ends_listening(&sess, &off));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);

    arq_fsm_dispatch(&sess, &on);
    arq_event_t call = make_event(ARQ_EV_APP_CONNECT);
    strncpy(call.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
    TEST_ASSERT_EQUAL_INT(ARQ_LISTEN_ENDS_IN_SESSION, arq_fsm_dispatch_ends_listening(&sess, &call));
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
}

/* LISTEN OFF received within ARQ_LISTEN_OFF_GRACE_MS of entering ACCEPTING
 * must be deferred, not acted on immediately — a scanning host (BPQ32) sends
 * LISTEN OFF at dwell expiry and needs time to process the just-sent PENDING
 * and cancel its own timer.  Once the grace expires, the deferred event is
 * honoured on the next TIMER_RETRY. */
void test_listen_off_deferred_within_grace_accepting(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(1010);
    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    /* LISTEN OFF at 1010 ms (just after state enter at 1010) — inside grace. */
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    /* Must still be in ACCEPTING: grace deferred the teardown. */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);

    /* Advance past the grace period and fire TIMER_RETRY. */
    mock_set_uptime_ms(4000);
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);

    /* Now the deferred LISTEN OFF should have been processed. */
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_cancelpending_fake.call_count);
}

/* CALLING has no grace period: PENDING announces an INCOMING call, so it is
 * never sent while we are the caller and there is no race to protect. The host
 * asked for the radio; it gets it at once. */
void test_listen_off_in_calling_is_immediate(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(1010);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    /* Well inside what used to be the grace window. */
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    /* Released straight away — not deferred. */
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);
}

/* The case the grace period is FOR, and the one that decides whether the
 * interlock still means anything: LISTEN OFF arrives during the grace, and the
 * handshake then SUCCEEDS. The release must survive the transition into
 * CONNECTED and be honoured there. Clearing the flag on every state change made
 * a successful answer swallow the host's request entirely — the interlock was
 * respected only when the call failed anyway. */
void test_deferred_listen_off_survives_connect(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    mock_set_uptime_ms(1010);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x42;
    strncpy(ev.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    /* Host releases the channel inside the grace window: deferred, not acted on. */
    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);

    RESET_FAKE(fake_notify_disconnected);

    /* The caller answers our ACCEPT and the session would come up. */
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);

    /* We must NOT settle into a session on a channel we were told to release. */
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_LISTEN_OFF, sess.teardown);
    TEST_ASSERT_GREATER_THAN(0, fake_notify_disconnected_fake.call_count);
}

void test_listen_off_drops_live_link_without_draining(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    RESET_FAKE(fake_send_tx_frame);

    ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    /* Unlike APP_DISCONNECT this must NOT linger in a draining teardown:
     * the radio was requested back, so queued bytes buy no more airtime. */
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
    TEST_ASSERT_NOT_EQUAL_INT(ARQ_TD_DRAINING, sess.teardown);
    /* No air-side DISCONNECT frame — that is one more keydown on a channel we
     * were just told to give up; the peer times out instead. */
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

/* LISTEN OFF during the DISCONNECT exchange ends the session the way every
 * other end of DISCONNECTING does: the host is told and the connection is
 * cleared (arq.c's disconnect callback, which also logs "Disconnected").
 * It was told only when a call was queued behind the teardown (on air, KG9NI
 * -> KE8CGS, 1.9.22: the log stopped at the DISCONNECT). */
void test_listen_off_in_disconnecting_ends_the_session(void)
{
    goto_disconnecting_caller_held();

    arq_event_t ev = make_event(ARQ_EV_APP_STOP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);

    TEST_ASSERT_NOT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    /* Still no more keydowns on a channel the host asked back. */
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
}

/* The CALL retry interval must be measured from PTT-OFF, not from the moment
 * the CALL was queued.
 *
 * The CALL occupies ~3.7 s of DATAC16 airtime and the peer cannot start its
 * ACCEPT until our transmitter releases, so anchoring the retry at enqueue
 * spends most of the interval on our own transmission and fires the retry into
 * the arriving ACCEPT.  fsm_accepting already anchors on TX_COMPLETE; this pins
 * the same behaviour for CALLING.
 *
 * Asserts the deadline strictly ADVANCES on TX_COMPLETE -- that is the whole
 * property, and it fails if the handler is absent. */
void test_call_retry_deadline_anchored_to_ptt_off(void)
{
    /* Deterministic stagger ranks us against "TEST1" (we rank first), so the
     * deadline is exact — no random draw. */
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "AAA");

    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);

    uint64_t at_enqueue = sess.deadline_ms;

    /* Time passes while the CALL is actually on the air, then PTT drops. */
    mock_set_uptime_ms(1000 + 3700);
    arq_event_t done = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &done);

    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms > at_enqueue,
        "CALL retry deadline must be re-anchored to PTT-OFF");
    /* And it must be a full interval from PTT-OFF, not a partial remainder. */
    uint64_t ptt_off_ms = (uint64_t)(1000 + 3700);
    uint64_t base_deadline_ms = ptt_off_ms +
                               (uint64_t)arq_protocol_call_interval_s() * 1000ULL;
    TEST_ASSERT_EQUAL_UINT64(base_deadline_ms, sess.deadline_ms);
}


/* The next CALL is due one call interval of the carrier the ACCEPT may come
 * back on: after a repeat on the control mode that is the floor, whose ACCEPT
 * (13.5 s) outlasts the control mode's 8 s.  At 8 s the CALL keyed over it
 * whenever no decoder of ours had caught it (on air, KG9NI calling K7EK,
 * 2026-11-10: 5 of 6 floor ACCEPTs, 3.7-4.9 s of each). */
void test_call_after_a_repeat_waits_out_a_floor_accept(void)
{
    snprintf(arq_conn.my_call_sign, CALLSIGN_MAX_SIZE, "%s", "AAA");   /* we rank first: no stagger */
    arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "TEST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);                         /* CALL 1, control mode */
    mock_set_uptime_ms(time_now_ms() + 3700);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    /* The first CALL's ACCEPT comes on its own carrier: the control mode's interval. */
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + (uint64_t)(arq_protocol_call_interval_s() * 1000.0f),
                             sess.deadline_ms);

    mock_set_uptime_ms(sess.deadline_ms);
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_TIMER_RETRY);                  /* CALL 2: a repeat */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, fake_send_tx_frame_fake.arg1_val);
    mock_set_uptime_ms(time_now_ms() + 3700);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);

    /* Its ACCEPT may come on the floor: guard, 13.5 s on the air, decode. */
    int floor = arq_floor_mode(arq_get_bw());
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(floor);
    uint64_t accept_end = time_now_ms() + ARQ_CHANNEL_GUARD_MS + (uint64_t)(tm->frame_duration_s * 1000.0f);
    TEST_ASSERT_EQUAL_UINT64(time_now_ms() + (uint64_t)(arq_protocol_call_interval_for_mode_s(floor) * 1000.0f),
                             sess.deadline_ms);
    TEST_ASSERT_TRUE_MESSAGE(sess.deadline_ms >= accept_end + ARQ_CALL_DECODE_WAIT_MS,
                             "the next CALL would key over the floor ACCEPT or before it decodes");
}

/* An ACCEPT is only correct one channel guard after a CALL we actually heard:
 * that is the only moment we know the caller has dropped PTT and is listening.
 *
 * The RX window armed at TX_COMPLETE is a LISTENING window, not a retry timer.
 * Firing an ACCEPT when it expires has no phase relationship to the caller and
 * lands inside its next CALL, where a half-duplex radio is deaf.  This is a
 * protocol invariant — the caller cannot hear anything over its own
 * transmission — independent of any measured connect outcome.
 *
 * tx_retries_left is spent whether we transmit or merely wait, so the frame
 * counter is what distinguishes the two. */
void test_accept_is_only_sent_in_answer_to_a_heard_call(void)
{
    enter_accepting();

    /* The CALL that put us here earns one ACCEPT. */
    int sent = (int)fake_send_tx_frame_fake.call_count;
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(sent + 1, (int)fake_send_tx_frame_fake.call_count);

    /* Our ACCEPT finishes: the deadline now guards the caller's reply. */
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(sess.accept_tx_pending);
    TEST_ASSERT_EQUAL_UINT64(1000 + ARQ_ACCEPT_RX_WINDOW_MS, sess.deadline_ms);

    /* That window expiring means the caller never came back.  Stay off the air
     * -- but keep spending the budget, so a pending call stays bounded. */
    sent = (int)fake_send_tx_frame_fake.call_count;
    int budget = (int)sess.tx_retries_left;
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(sent, (int)fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(budget - 1, (int)sess.tx_retries_left);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    /* A fresh CALL re-arms both the budget and the right to transmit, and
     * re-anchors the ACCEPT to the gap the caller just opened — one channel
     * guard after NOW, not a leftover RX-window deadline. */
    arq_event_t call = make_event(ARQ_EV_RX_CALL);
    call.session_id = 0x42;
    strncpy(call.remote_call, "REMOTE1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &call);
    TEST_ASSERT_TRUE(sess.accept_tx_pending);
    TEST_ASSERT_EQUAL_UINT64(1000 + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);

    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(sent + 1, (int)fake_send_tx_frame_fake.call_count);
}

/* The silent-wait give-up path: after the RX window armed at TX_COMPLETE
 * closes without another CALL, we must hold the pending call open for the
 * remaining budget WITHOUT transmitting again, then return to LISTENING. */
void test_accepting_silent_wait_gives_up_after_budget(void)
{
    enter_accepting();

    /* First (and only) ACCEPT, anchored to the CALL that put us here. */
    arq_event_t ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    int sent = (int)fake_send_tx_frame_fake.call_count;
    TEST_ASSERT_EQUAL_INT(1, sent);

    /* ACCEPT finishes; the caller never comes back. */
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_FALSE(sess.accept_tx_pending);

    /* Exhaust the remaining budget through silent waits: every slot must be
     * spent off the air, and the give-up must still arrive. */
    for (int i = 0; i < ARQ_ACCEPT_RETRY_SLOTS + 2; i++) {
        ev = make_event(ARQ_EV_TIMER_RETRY);
        mock_set_uptime_ms(1000 + (uint64_t)(i + 1) * 10000);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(sent, (int)fake_send_tx_frame_fake.call_count);
        if (sess.conn_state == ARQ_CONN_LISTENING)
            break;
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* A teardown's state belongs to that teardown.  The host hangs up with data
 * queued (the DISCONNECT waits to deliver it), and the peer, gone already,
 * calls again: that ends the session, and the CALL is answered.  The new
 * session must not inherit the old one's held DISCONNECT, whose drain deadline
 * has long passed: it would end at once. */
void test_held_disconnect_does_not_outlive_its_session(void)
{
    goto_connected();
    fake_tx_backlog_fake.return_val = 256;
    arq_event_t ev = make_event(ARQ_EV_APP_DISCONNECT);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = 0x31;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    fake_tx_backlog_fake.return_val = 0;
    /* Past the old drain deadline (at most ~150 s, car_drain_budget_ms), and
     * the new session just heard from its peer. */
    mock_set_uptime_ms(1000 + 200000);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x31;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);

    ev = make_event(ARQ_EV_TIMER_CAROUSEL);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_CONNECTED, sess.conn_state,
        "the new session was ended by the previous one's held DISCONNECT");
}

/* The peer hangs up, and within the reply guard the host dials again: the
 * reply goes, then the CALL.  That call failing, the station is idle, and a
 * LISTEN ON then must listen: the old teardown's notice is not still owed. */
void test_redial_inside_reply_guard_leaves_nothing_owed(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);

    connect_to("DST2");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    sess.tx_retries_left = 0;
    ev = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);

    ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ARQ_CONN_LISTENING, sess.conn_state,
        "LISTEN ON ignored: the previous session's DISCONNECTED was still owed");
}

/* The reply to the peer's DISCONNECT is owed until it has gone out: the end of
 * some other transmission inside the reply guard does not end the teardown. */
void test_disconnect_reply_survives_another_tx_complete(void)
{
    goto_connected();
    RESET_FAKE(fake_send_tx_frame);
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);     /* not the reply: it has not gone */
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);

    ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, fake_send_tx_frame_fake.call_count,
        "the reply to the peer's DISCONNECT was dropped");
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
}

/* BUFFER's figure for the carousel's open blocks (arq_buffer_inflight_shown):
 * the blocks a floor BREAK said are in come off, but 0 -- "all data has been
 * acknowledged by the peer" -- only once nothing is unconfirmed. */
void test_buffer_shown_counts_break_stopped_blocks_as_in(void)
{
    /* VE4KLM -> K7EK, 15 Nov 2026: blocks of 524 and 229, the first BREAKed */
    TEST_ASSERT_EQUAL_INT(753, arq_buffer_inflight_shown(753, 753));
    TEST_ASSERT_EQUAL_INT(229, arq_buffer_inflight_shown(753, 229));
}

void test_buffer_shown_is_never_zero_while_unconfirmed(void)
{
    TEST_ASSERT_EQUAL_INT(1, arq_buffer_inflight_shown(753, 0));    /* every block BREAKed */
    TEST_ASSERT_EQUAL_INT(0, arq_buffer_inflight_shown(0, 0));      /* a poll retired them */
    /* never above the exact count, whatever it is handed */
    TEST_ASSERT_EQUAL_INT(753, arq_buffer_inflight_shown(753, 900));
    TEST_ASSERT_EQUAL_INT(0, arq_buffer_inflight_shown(-3, -1));
}

/* What BUFFER would show when the host is told DISCONNECTED. */
static int g_shown_at_notice;
static void note_buffer_at_notice(bool to_no_client)
{
    (void)to_no_client;
    g_shown_at_notice = arq_fsm_tx_inflight_published();
}

static void peer_hangs_up(void)
{
    arq_event_t ev = make_event(ARQ_EV_RX_DISCONNECT);
    ev.session_id = sess.session_id;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTED, sess.conn_state);
}

/* Connected, with 256 bytes in the carousel's open blocks; how many BUFFER
 * counts. */
static int goto_connected_with_bytes_in_flight(void)
{
    goto_connected();
    queue_bytes(256);
    arq_event_t ev = make_event(ARQ_EV_APP_DATA_READY);
    arq_fsm_dispatch(&sess, &ev);
    for (int i = 0; i < 100 && arq_fsm_tx_inflight_published() == 0; i++)
    {
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(ARQ_EV_TIMER_CAROUSEL);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(256, arq_fsm_tx_inflight_published());
    return 256;
}

/* The peer hangs up with our bytes in the carousel, unconfirmed.  The host
 * hears DISCONNECTED about a second later, once our reply is out, and BUFFER
 * must not say 0 -- "all data has been acknowledged" -- before it (#834). */
void test_buffer_is_not_zero_before_disconnected_when_the_peer_hangs_up(void)
{
    int held = goto_connected_with_bytes_in_flight();
    fake_notify_disconnected_fake.custom_fake = note_buffer_at_notice;
    g_shown_at_notice = -1;

    peer_hangs_up();
    TEST_ASSERT_EQUAL_INT(held, arq_fsm_tx_inflight_published());
    TEST_ASSERT_EQUAL_INT(0, sess.tx_inflight_bytes);   /* nothing is left to send */

    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(held, g_shown_at_notice);
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());   /* the next session starts at 0 */
}

/* A redial inside the reply guard: the old session's bytes are not counted
 * in the new call. */
void test_buffer_drops_the_old_sessions_bytes_at_a_redial(void)
{
    goto_connected_with_bytes_in_flight();
    peer_hangs_up();
    connect_to("DST2");
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
}

/* Bytes still in the queue, none in the carousel: arq.c drops them just before
 * it says DISCONNECTED, and the count is not 0 in between either. */
void test_buffer_is_not_zero_while_the_queue_is_dropped(void)
{
    goto_connected();
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
    peer_hangs_up();
    queue_bytes(100);
    fake_notify_disconnected_fake.custom_fake = note_buffer_at_notice;
    g_shown_at_notice = -1;
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, g_shown_at_notice);
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
}

/* Everything confirmed: nothing holds BUFFER above 0 while our reply to the
 * peer's DISCONNECT goes out. */
void test_buffer_stays_zero_when_the_peer_hangs_up_after_all_was_confirmed(void)
{
    goto_connected();
    peer_hangs_up();
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
    arq_event_t ev = make_event(ARQ_EV_TIMER_ACK);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
    ev = make_event(ARQ_EV_TX_COMPLETE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(0, arq_fsm_tx_inflight_published());
}

/* As the carousel takes the queue's last bytes, the TCP reactor may read an
 * empty queue: the other count is above 0 by then. */
static int g_shown_at_read;
static int read_noting_buffer(uint8_t *buf, size_t len)
{
    int n = queued_read(buf, len);
    if (n > 0 && g_shown_at_read < 0) g_shown_at_read = arq_fsm_tx_inflight_published();
    return n;
}
void test_buffer_is_not_zero_as_the_queue_empties_into_the_carousel(void)
{
    goto_connected();
    queue_bytes(256);
    fake_tx_read_fake.custom_fake = read_noting_buffer;
    g_shown_at_read = -1;
    arq_event_t ev = make_event(ARQ_EV_APP_DATA_READY);
    arq_fsm_dispatch(&sess, &ev);
    for (int i = 0; i < 100 && g_shown_at_read < 0; i++)
    {
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(ARQ_EV_TIMER_CAROUSEL);
        arq_fsm_dispatch(&sess, &ev);
    }
    TEST_ASSERT_EQUAL_INT(1, g_shown_at_read);
    TEST_ASSERT_EQUAL_INT(256, arq_fsm_tx_inflight_published());   /* exact again */
}

/* ---- arq:answer_bw500 (ignore narrowband CALLs; K7EK, US ACDS segments) ---- */

/* A CALL for a new session from REMOTE1, at this bandwidth and carrier. */
static arq_event_t bw_call(int bw_hz, int mode, uint8_t session_id, const char *from)
{
    arq_event_t ev = make_event(ARQ_EV_RX_CALL);
    ev.session_id = session_id;
    ev.rx_snr = 5.0f;
    ev.bw_hz = bw_hz;
    ev.mode = mode;
    strncpy(ev.remote_call, from, CALLSIGN_MAX_SIZE - 1);
    return ev;
}

static void listen_on(void)
{
    arq_event_t ev = make_event(ARQ_EV_APP_LISTEN);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

void test_accept_fallback_checks_the_queued_listener_seed(void)
{
    accept_once_then_fall_back();
    uint16_t seed = sess.crc_seed;
    TEST_ASSERT_NOT_EQUAL(0, seed);
    arq_event_t round = make_event(ARQ_EV_RX_CAROUSEL);
    round.mode = sess.floor_mode;
    round.payload_len = 8;
    round.rx_listener_seed = seed == 1 ? 2 : 1;
    uint64_t deadline = sess.deadline_ms;
    uint64_t last = sess.last_rx_ms;
    mock_set_uptime_ms(80000);
    arq_fsm_dispatch(&sess, &round);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT64(last, sess.last_rx_ms);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
    /* A current listener cannot make an old decoded frame current. */
    round.rx_listener_seed = seed;
    round.rx_frame_seed = seed == 1 ? 2 : 1;
    arq_fsm_dispatch(&sess, &round);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_UINT64(deadline, sess.deadline_ms);
    TEST_ASSERT_EQUAL_UINT64(last, sess.last_rx_ms);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);

    round.rx_frame_seed = seed;
    arq_fsm_dispatch(&sess, &round);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
}

/* Before the first round, M may be on either carrier. Releasing the
 * host must not drop a CALL or a round in progress on the other one. */
void test_accept_fallback_listens_on_negotiated_floor(void)
{
    const int bw[] = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_NARROW_HZ };
    const int floor[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_N32 };
    for (int i = 0; i < 2; i++) {
        setUp();
        arq_test_session_bw_hz = bw[i];
        listen_on();
        arq_event_t ev = bw_call(bw[i], FREEDV_MODE_DATAC16, 0x42, "REMOTE1");
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
        int mode = sess.peer_tx_mode, level = sess.car_rx_level;
        uint16_t seed = sess.crc_seed;
        TEST_ASSERT_GREATER_THAN(0, level);
        TEST_ASSERT_NOT_EQUAL(floor[i], mode);
        TEST_ASSERT_EQUAL_INT(-1, arq_fsm_accept_floor(&sess));
        accept_until_fallback();
        TEST_ASSERT_EQUAL_INT(floor[i], arq_fsm_accept_floor(&sess));
        TEST_ASSERT_EQUAL_INT(ARQ_TD_HOLDING, sess.teardown);
        TEST_ASSERT_EQUAL_INT(mode, sess.peer_tx_mode);

        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(mode, sess.peer_tx_mode);
        TEST_ASSERT_EQUAL_INT(floor[i], arq_fsm_accept_floor(&sess));
        arq_event_t foreign = make_event(ARQ_EV_RX_CAROUSEL);
        foreign.mode = floor[1-i];
        foreign.payload_len = 8;
        arq_fsm_dispatch(&sess, &foreign);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
        TEST_ASSERT_TRUE(sess.accept_fallback);
        TEST_ASSERT_EQUAL_INT(level, sess.car_rx_level);
        TEST_ASSERT_NOT_EQUAL(0, seed);
        TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
        mock_set_uptime_ms(sess.deadline_ms);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(sess.initial_payload_mode, sess.peer_tx_mode);
        TEST_ASSERT_EQUAL(0, sess.crc_seed);
        TEST_ASSERT_EQUAL_INT(-1, arq_fsm_accept_floor(&sess));
    }
}

/* On by default: a BW500 caller is answered, as before the setting. */
void test_answer_bw500_default_answers_a_narrow_call(void)
{
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&arq_answer_bw500));
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x42, "N0NAR");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* Off: a BW500 CALL is not answered -- no PENDING, no ACCEPT, and the
 * session keeps nothing of it -- on any carrier, however often it repeats. */
void test_answer_bw500_off_ignores_a_narrow_call(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    const int modes[] = { FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK_N32, MERCURY_MODE_MFSK };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
    {
        arq_event_t ev = bw_call(ARQ_BANDWIDTH_NARROW_HZ, modes[i], 0x42, "N0NAR");
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    }
    TEST_ASSERT_EQUAL_INT(0, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("", sess.remote_call);
    TEST_ASSERT_EQUAL_UINT8(0, sess.session_id);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);

    /* Nothing goes out on any later timer either. */
    RESET_FAKE(fake_send_tx_frame);
    arq_event_t t = make_event(ARQ_EV_TIMER_RETRY);
    mock_set_uptime_ms(60000);
    arq_fsm_dispatch(&sess, &t);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* Off: wide callers are answered on DATAC16 and the 1 kHz MFSK, and a narrow
 * CALL first does not stop a wide one after it. */
void test_answer_bw500_off_answers_wide_calls(void)
{
    arq_protocol_set_answer_bw500(false);
    const int bws[]   = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_TACTICAL_HZ };
    const int modes[] = { FREEDV_MODE_DATAC16, MERCURY_MODE_MFSK };
    for (size_t b = 0; b < 2; b++)
        for (size_t m = 0; m < 2; m++)
        {
            setUp();
            arq_protocol_set_answer_bw500(false);
            listen_on();
            arq_event_t nar = bw_call(ARQ_BANDWIDTH_NARROW_HZ, modes[m], 0x41, "N0NAR");
            arq_fsm_dispatch(&sess, &nar);
            TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);

            arq_event_t ev = bw_call(bws[b], modes[m], 0x42, "W1WID");
            arq_fsm_dispatch(&sess, &ev);
            TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
            TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
            TEST_ASSERT_EQUAL_STRING("W1WID", sess.remote_call);
            TEST_ASSERT_EQUAL_INT(1, fake_notify_pending_fake.call_count);
            TEST_ASSERT_EQUAL_STRING("W1WID", fake_notify_pending_fake.arg0_val);
        }
}

/* Off, while we wait in LISTENING on a wide caller whose ACCEPTs ran out (the
 * ACCEPT fallback): a narrow CALL from someone else leaves that wait as it
 * was, and the wide caller's first frame still connects. */
void test_answer_bw500_off_leaves_an_accept_fallback_alone(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);
    uint16_t seed = sess.crc_seed;
    uint16_t nonce = sess.car_nonce;
    int pendings = fake_notify_pending_fake.call_count;

    arq_event_t nar = bw_call(ARQ_BANDWIDTH_NARROW_HZ, MERCURY_MODE_MFSK_N32, 0x55, "N0NAR");
    arq_fsm_dispatch(&sess, &nar);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
    TEST_ASSERT_EQUAL_STRING("REMOTE1", sess.remote_call);
    TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    TEST_ASSERT_EQUAL_UINT16(nonce, sess.car_nonce);
    TEST_ASSERT_EQUAL_INT(pendings, fake_notify_pending_fake.call_count);

    RESET_FAKE(fake_notify_connected);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x42;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_connected_fake.call_count);
}

/* A narrow session answered while the setting was on, turned off since: the
 * caller's repeat after our ACCEPTs ran out may hold one of them, so it is
 * answered still (the same ACCEPT).  The setting is ini-only, and a restart
 * drops the fallback, so production cannot reach this today: the test pins
 * the rule the model checks (~(EHolds /\ eSid = cSid) in ConnectHandshake.tla)
 * for a setting that may one day change at run time. */
void test_answer_bw500_off_still_answers_a_repeat_of_an_answered_session(void)
{
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x42, "N0NAR");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);

    arq_protocol_set_answer_bw500(false);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);

    /* The same caller in a new session is a new narrow session: not answered. */
    setUp();
    listen_on();
    arq_protocol_set_answer_bw500(true);
    arq_fsm_dispatch(&sess, &ev);
    accept_until_fallback();
    arq_protocol_set_answer_bw500(false);
    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x43, "N0NAR");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
}

/* Answering a wide caller whose ACCEPT window has closed, it redials at
 * 500 Hz (its host set BW500 and CONNECTed again): it has left the call we
 * answer.  That answer ends without a session -- seed dropped, the host's
 * PENDING cancelled, the session bandwidth cleared -- and the redial is not
 * answered: no ACCEPT, no new PENDING.  (fsm_accepting's switch handed it to
 * LISTENING, which refused it, and the host's PENDING was never cancelled.) */
void test_answer_bw500_off_narrow_redial_ends_the_answer(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());      /* our ACCEPT */
    TEST_ASSERT_NOT_EQUAL(0, sess.crc_seed);
    arq_event_t window = make_event(ARQ_EV_TIMER_RETRY);  /* its answer window closes */
    arq_fsm_dispatch(&sess, &window);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    int pendings = fake_notify_pending_fake.call_count;
    int clears = arq_test_session_bw_clears;
    RESET_FAKE(fake_notify_cancelpending);
    RESET_FAKE(fake_send_tx_frame);

    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x44, "REMOTE1");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
    TEST_ASSERT_FALSE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_cancelpending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(clears + 1, arq_test_session_bw_clears);
    TEST_ASSERT_EQUAL_INT(pendings, fake_notify_pending_fake.call_count);

    /* Nothing keyed, now or on a later timer. */
    arq_event_t t = make_event(ARQ_EV_TIMER_RETRY);
    mock_set_uptime_ms(120000);
    arq_fsm_dispatch(&sess, &t);
    TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
}

/* ...but inside that window it is a stale frame, as any other session's
 * CALL is there: ignored, the answer kept (the caller may have taken it). */
void test_answer_bw500_off_narrow_redial_in_the_accept_window_is_ignored(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    uint16_t seed = sess.crc_seed;
    RESET_FAKE(fake_notify_cancelpending);

    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x44, "REMOTE1");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x42, sess.session_id);
    TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
}

/* With the setting on, the same redial is answered as before: fresh. */
void test_answer_bw500_on_narrow_redial_is_answered(void)
{
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "REMOTE1");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    arq_event_t window = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &window);
    int pendings = fake_notify_pending_fake.call_count;
    RESET_FAKE(fake_notify_cancelpending);

    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x44, "REMOTE1");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT8(0x44, sess.session_id);
    TEST_ASSERT_EQUAL_INT(pendings + 1, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_cancelpending_fake.call_count);
}

/* A narrow peer of a live session calling again has left it: the session
 * still ends at once (fsm_connected), but its new CALL is not answered. */
void test_answer_bw500_off_narrow_redial_still_ends_the_session(void)
{
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x21, "N0NAR");
    arq_fsm_dispatch(&sess, &ev);
    ev = make_event(ARQ_EV_RX_CAROUSEL);
    ev.session_id = 0x21;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    RESET_FAKE(fake_notify_disconnected);
    RESET_FAKE(fake_notify_pending);

    arq_protocol_set_answer_bw500(false);
    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x22, "N0NAR");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_pending_fake.call_count);
}

/* Likewise a teardown: the narrow peer calling again finalizes it. */
void test_answer_bw500_off_narrow_redial_still_ends_a_teardown(void)
{
    goto_disconnecting_caller();
    arq_protocol_set_answer_bw500(false);
    RESET_FAKE(fake_notify_pending);
    arq_event_t redial = bw_call(ARQ_BANDWIDTH_NARROW_HZ, FREEDV_MODE_DATAC16, 0x33, "DST1");
    arq_fsm_dispatch(&sess, &redial);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_pending_fake.call_count);
}

/* Off: a wide caller's CALL on the 500 Hz MFSK is not answered -- the ACCEPT
 * would go there and make it the session's floor -- and its next one on the
 * control mode is.  With the setting on it is answered, as before. */
void test_answer_bw500_off_ignores_a_wide_call_on_mfsk500(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_N32, 0x42, "W1WID");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_pending_fake.call_count);
    TEST_ASSERT_EQUAL_STRING("", sess.remote_call);
    ev.mode = FREEDV_MODE_DATAC16;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);

    setUp();
    arq_protocol_set_answer_bw500(true);
    listen_on();
    ev.mode = MERCURY_MODE_MFSK_N32;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* Off, with short connect frames on: the 500 Hz short CALL is not answered
 * either (its ACCEPT would make the 500 Hz MFSK the floor); the 1 kHz one is. */
void test_answer_bw500_off_ignores_a_short_call_at_500(void)
{
    arq_protocol_set_answer_bw500(false);
    arq_protocol_set_short_connect(true);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_N32_SC, 0x42, "W1WID");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_EQUAL_INT(0, fake_notify_pending_fake.call_count);
    ev.mode = MERCURY_MODE_MFSK_SC;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* Off: the caller we are answering repeats its CALL on the 500 Hz MFSK.  The
 * answer stays open and the scanner held, nothing is keyed there, and its
 * next CALL on the 1 kHz MFSK gets the ACCEPT, on that carrier. */
void test_answer_bw500_off_no_accept_to_a_repeat_on_mfsk500(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "W1WID");
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
    arq_event_t window = make_event(ARQ_EV_TIMER_RETRY);
    arq_fsm_dispatch(&sess, &window);
    uint16_t seed = sess.crc_seed;
    RESET_FAKE(fake_send_tx_frame);

    ev.mode = MERCURY_MODE_MFSK_N32;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
    TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    TEST_ASSERT_EQUAL_INT(ARQ_ACCEPT_RETRY_SLOTS, sess.tx_retries_left);
    TEST_ASSERT_NOT_EQUAL(MERCURY_MODE_MFSK_N32, sess.call_rx_mode);
    TEST_ASSERT_EQUAL_INT(0, accepts_after_guard());

    ev.mode = MERCURY_MODE_MFSK;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, sess.call_rx_mode);
    TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
}

/* Likewise once our ACCEPTs have run out: the fallback is kept as it was. */
void test_answer_bw500_off_fallback_ignores_a_repeat_on_mfsk500(void)
{
    arq_protocol_set_answer_bw500(false);
    listen_on();
    arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, FREEDV_MODE_DATAC16, 0x42, "W1WID");
    arq_fsm_dispatch(&sess, &ev);
    accept_until_fallback();
    TEST_ASSERT_TRUE(sess.accept_fallback);
    uint16_t seed = sess.crc_seed;
    ev.mode = MERCURY_MODE_MFSK_N32;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_LISTENING, sess.conn_state);
    TEST_ASSERT_TRUE(sess.accept_fallback);
    TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    ev.mode = FREEDV_MODE_DATAC16;
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_ACCEPTING, sess.conn_state);
}

/* Turning off 500 Hz answers must cover the floor implicit in an
 * otherwise wide ACCEPT. A narrow floor must never be selected locally. */
void test_short_connect_wide_only_rejects_a_deep_floor(void)
{
    const int modes[] = { MERCURY_MODE_MFSK_SC, MERCURY_MODE_MFSK_N32_SC, MERCURY_MODE_MFSK_N32 };
    int saved_bw = arq_conn.bw;
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        setUp();
        arq_protocol_set_short_connect(true);
        arq_protocol_set_answer_bw500(false);
        arq_protocol_set_call_mfsk500(false);
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        listen_on();
        arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
        strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
        arq_fsm_dispatch(&sess, &ev);
        sess.call_carrier = modes[i];
        RESET_FAKE(fake_send_tx_frame);
        ev = make_event(ARQ_EV_RX_ACCEPT);
        ev.session_id = sess.session_id;
        ev.mode = modes[i];
        ev.bw_hz = arq_conn.bw;
        ev.rx_snr = 2.0f;
        ev.car_call_snr = -12.0f;
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
        TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
        TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, sess.floor_mode);
        TEST_ASSERT_EQUAL_INT(0, sess.tx_retries_left);
        mock_set_uptime_ms(sess.deadline_ms);
        ev = make_event(ARQ_EV_TIMER_ACK);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_val);
    }
    arq_conn.bw = saved_bw;
}

/* When only three or four CALLs fit, do not spend the ordinary
 * floor's one chance on a second short frame. */
void test_short_connect_few_retries_keep_the_ordinary_floors(void)
{
    uint64_t waits[6];
    int saved_bw = arq_conn.bw;
    for (int retries = 2; retries <= 3; retries++) {
        setUp();
        arq_protocol_set_short_connect(true);
        atomic_store(&arq_call_retry_slots, retries);
        arq_conn.bw = ARQ_BANDWIDTH_FULL_HZ;
        TEST_ASSERT_EQUAL_INT(retries + 1, run_unanswered_call(waits, 6));
        TEST_ASSERT_EQUAL_INT(ARQ_CONTROL_MODE, fake_send_tx_frame_fake.arg1_history[0]);
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_SC, fake_send_tx_frame_fake.arg1_history[1]);
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK, fake_send_tx_frame_fake.arg1_history[2]);
        if (retries == 3)
            TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, fake_send_tx_frame_fake.arg1_history[3]);
    }
    arq_conn.bw = saved_bw;
}

/* A short CALL heard on a repeat can change the floor, not the
 * negotiated rung or nonce. Round once, as the ACCEPT does. */
void test_short_connect_repeat_near_the_floor_boundary(void)
{
    const struct { float db, wire; bool narrow_ok; int floor; } row[] = {
        { -10.4f, -10, true,  MERCURY_MODE_MFSK },
        { -10.5f, -10, true,  MERCURY_MODE_MFSK },
        { -10.6f, -11, true,  MERCURY_MODE_MFSK_N32 },
        { -13.0f, -10, false, MERCURY_MODE_MFSK },
        {  -8.0f,  -8, true,  MERCURY_MODE_MFSK }
    };
    for (size_t i = 0; i < sizeof(row) / sizeof(row[0]); ++i) {
        setUp();
        arq_protocol_set_short_connect(true);
        arq_protocol_set_answer_bw500(row[i].narrow_ok);
        listen_on();
        arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, MERCURY_MODE_MFSK_SC, 0x42, "W1WID");
        ev.rx_snr = -13.0f;
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
        uint16_t seed = sess.crc_seed;
        ev.rx_snr = row[i].db;
        arq_fsm_dispatch(&sess, &ev);
        RESET_FAKE(fake_send_tx_frame);
        fake_send_tx_frame_fake.custom_fake = keep_sent_call;
        ev = make_event(ARQ_EV_TIMER_RETRY);
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
        arq_accept_t acc;
        TEST_ASSERT_EQUAL_INT(0, arq_protocol_parse_accept(sent_call, sizeof(sent_call), &acc));
        TEST_ASSERT_EQUAL_FLOAT(row[i].wire, acc.call_snr_db);
        TEST_ASSERT_EQUAL_INT(row[i].floor, sess.floor_mode);
        TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    }
}

/* The callee heard an earlier CALL at -6. Its ACCEPT never got back.
 * The short CALL at -13 needs the deep floor, even after fallback. */
void test_short_connect_repeat_uses_the_short_calls_snr(void)
{
    for (int fallback = 0; fallback <= 1; fallback++) {
        setUp();
        arq_protocol_set_short_connect(true);
        listen_on();
        arq_event_t ev = bw_call(ARQ_BANDWIDTH_FULL_HZ, ARQ_CONTROL_MODE, 0x42, "W1WID");
        ev.rx_snr = -6.0f;
        arq_fsm_dispatch(&sess, &ev);
        if (fallback) accept_until_fallback();
        else TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
        uint16_t seed = sess.crc_seed;
        int level = sess.car_rx_level;
        int deaf = sess.car_ctl_deaf;
        ev.mode = MERCURY_MODE_MFSK_SC;
        ev.rx_snr = -13.0f;
        arq_fsm_dispatch(&sess, &ev);
        TEST_ASSERT_EQUAL_INT(1, accepts_after_guard());
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_SC, fake_send_tx_frame_fake.arg1_val);
        TEST_ASSERT_EQUAL_FLOAT(-13.0f, sess.car_call_snr);
        TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, sess.floor_mode);
        TEST_ASSERT_EQUAL_INT(level, sess.car_rx_level);
        TEST_ASSERT_EQUAL_INT(deaf, sess.car_ctl_deaf);
        TEST_ASSERT_EQUAL_UINT16(seed, sess.crc_seed);
    }
}

/* Our own call at own_bw, answered by the callee at accept_bw. */
static void call_answered_at(int own_bw, int accept_bw)
{
    int saved_bw = arq_conn.bw;
    arq_conn.bw = own_bw;
    listen_on();
    arq_event_t ev = make_event(ARQ_EV_APP_CONNECT);
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CALLING, sess.conn_state);
    RESET_FAKE(fake_notify_connected);
    RESET_FAKE(fake_notify_disconnected);
    RESET_FAKE(fake_send_tx_frame);
    ev = make_event(ARQ_EV_RX_ACCEPT);
    ev.session_id = sess.session_id;
    ev.bw_hz = accept_bw;
    strncpy(ev.remote_call, "DST1", CALLSIGN_MAX_SIZE);
    arq_fsm_dispatch(&sess, &ev);
    arq_conn.bw = saved_bw;
}

/* Off: a wide call of ours that a BW500 callee answers ends there: no
 * session, one DISCONNECT a reply guard later to free the callee, on the
 * control mode, and the host told once it is out.  With LISTEN OFF too: BPQ32
 * sends it before a CONNECT.  On air, K7EK -> KG9NI 2026-12-19 16:35Z, it ran
 * as a 500 Hz session. */
void test_answer_bw500_off_ends_a_wide_call_answered_narrow(void)
{
    const int bws[] = { ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_TACTICAL_HZ };
    for (size_t i = 0; i < 4; i++)
    {
        setUp();
        arq_protocol_set_answer_bw500(false);
        bool listen = i < 2;
        /* Two copies for a weak peer in the current session, not for
         * a subsequent call that never started its own carousel. */
        int saved_bw = arq_conn.bw;
        TEST_ASSERT_EQUAL_UINT(2, unanswered_disconnects(false, false, false, -6.0f));
        arq_conn.bw = saved_bw;
        TEST_ASSERT_FALSE(sess.car_session);
        /* The previous floor must not carry the DISCONNECT either. */
        sess.ctl_floor_at_stop = true;
        sess.floor_mode = MERCURY_MODE_MFSK_N32;
        call_answered_at(bws[i % 2], ARQ_BANDWIDTH_NARROW_HZ);
        sess.listen_enabled = listen;
        TEST_ASSERT_EQUAL_INT(ARQ_CONN_DISCONNECTING, sess.conn_state);
        TEST_ASSERT_EQUAL_INT(0, fake_send_tx_frame_fake.call_count);
        TEST_ASSERT_EQUAL_INT(ARQ_EV_TIMER_ACK, sess.deadline_event);
        TEST_ASSERT_EQUAL_UINT64(time_now_ms() + ARQ_CHANNEL_GUARD_MS, sess.deadline_ms);

        for (int n = 0; n < 20 && !fake_send_tx_frame_fake.call_count; n++)
        {
            mock_set_uptime_ms(sess.deadline_ms);
            arq_event_t t = make_event(sess.deadline_event);
            arq_fsm_dispatch(&sess, &t);
        }
        TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
        TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC16, fake_send_tx_frame_fake.arg1_val);
        TEST_ASSERT_EQUAL_INT(0, fake_notify_disconnected_fake.call_count);
        arq_event_t ev = make_event(ARQ_EV_TX_STARTED);
        arq_fsm_dispatch(&sess, &ev);
        ev = make_event(ARQ_EV_TX_COMPLETE);
        arq_fsm_dispatch(&sess, &ev);

        TEST_ASSERT_EQUAL_INT(listen ? ARQ_CONN_LISTENING : ARQ_CONN_DISCONNECTED, sess.conn_state);
        TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sess.deadline_ms);
        TEST_ASSERT_EQUAL_INT(0, fake_notify_connected_fake.call_count);
        TEST_ASSERT_EQUAL_INT(1, fake_notify_disconnected_fake.call_count);
        TEST_ASSERT_EQUAL_INT(1, fake_send_tx_frame_fake.call_count);
        TEST_ASSERT_EQUAL_INT(0, sess.crc_seed);
    }
}

/* ...but one the host made at BW500 connects, as does a wide one answered
 * wide, and with the setting on a wide one answered at 500 Hz. */
void test_answer_bw500_off_other_calls_connect(void)
{
    arq_protocol_set_answer_bw500(false);
    call_answered_at(ARQ_BANDWIDTH_NARROW_HZ, ARQ_BANDWIDTH_NARROW_HZ);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    setUp();
    arq_protocol_set_answer_bw500(false);
    call_answered_at(ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_FULL_HZ);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
    setUp();
    arq_protocol_set_answer_bw500(true);
    call_answered_at(ARQ_BANDWIDTH_FULL_HZ, ARQ_BANDWIDTH_NARROW_HZ);
    TEST_ASSERT_EQUAL_INT(ARQ_CONN_CONNECTED, sess.conn_state);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_buffer_shown_counts_break_stopped_blocks_as_in);
    RUN_TEST(test_buffer_shown_is_never_zero_while_unconfirmed);
    RUN_TEST(test_buffer_is_not_zero_before_disconnected_when_the_peer_hangs_up);
    RUN_TEST(test_buffer_drops_the_old_sessions_bytes_at_a_redial);
    RUN_TEST(test_buffer_is_not_zero_while_the_queue_is_dropped);
    RUN_TEST(test_buffer_stays_zero_when_the_peer_hangs_up_after_all_was_confirmed);
    RUN_TEST(test_buffer_is_not_zero_as_the_queue_empties_into_the_carousel);
    /* Connection lifecycle tests */
    RUN_TEST(test_init_state_disconnected);
    RUN_TEST(test_init_mode_defaults);
    RUN_TEST(test_listen_transitions_to_listening);
    RUN_TEST(test_connect_transitions_to_calling);
    RUN_TEST(test_connect_session_id_offers_nothing);
    RUN_TEST(test_connect_offer_is_the_session_ids_low_bit);
    RUN_TEST(test_connect_carries_the_compression_offer_in_the_call);
    RUN_TEST(test_caller_without_tx_model_closes_at_connect);
    RUN_TEST(test_caller_without_rx_model_closes_at_connect);
    RUN_TEST(test_compression_offer_of_a_call_is_asked_once);
    RUN_TEST(test_accept_takes_the_compression_answer_and_the_session_asks_once_up);
    RUN_TEST(test_call_retry_deadline_anchored_to_ptt_off);
    RUN_TEST(test_call_after_a_repeat_waits_out_a_floor_accept);
    RUN_TEST(test_incoming_call_transitions_to_accepting);
    RUN_TEST(test_incoming_call_records_dialed_secondary);
    RUN_TEST(test_accept_transitions_to_connected);
    RUN_TEST(test_old_minor_accept_ends_the_call);
    RUN_TEST(test_old_minor_accept_of_another_call_is_ignored);
    RUN_TEST(test_connect_behind_incoming_call_connects_as_caller);
    RUN_TEST(test_connect_clears_the_dialed_callsign);
    RUN_TEST(test_peer_states_are_connected_and_disconnecting);
    RUN_TEST(test_mfsk_only_connect_starts_deaf_on_the_floor);
    RUN_TEST(test_floor_accept_to_a_control_mode_call_is_not_deafness);
    RUN_TEST(test_accept_reports_a_call_at_zero_db);
    RUN_TEST(test_control_mode_connect_goes_deaf_at_the_carousels_line);
    RUN_TEST(test_non_control_mode_connect_keeps_datac15s_line);
    RUN_TEST(test_narrow_listener_answers_short_control_on_datac16);
    RUN_TEST(test_repeat_on_control_mode_is_answered_on_the_floor);
    RUN_TEST(test_wide_caller_also_calls_on_the_500_hz_mfsk);
    RUN_TEST(test_short_connect_calls_on_the_short_frames_first);
    RUN_TEST(test_short_connect_frames_answer_on_themselves_and_set_the_floor);
    RUN_TEST(test_short_connect_read_weak_takes_the_deep_floor);
    RUN_TEST(test_every_accept_waits_for_the_callers_first_frame);
    RUN_TEST(test_call_mfsk500_off_alternates_floor_and_control_mode);
    RUN_TEST(test_call_scanning_carriers);
    RUN_TEST(test_call_scanning_cadence_and_count);
    RUN_TEST(test_call_scanning_mfsk_only_cadence);
    RUN_TEST(test_call_scanning_count_under_call_max_s);
    RUN_TEST(test_call_scanning_yields_to_callint_and_longer_retries);
    RUN_TEST(test_connect_on_the_500_hz_mfsk_is_the_deep_floor);
    RUN_TEST(test_call_after_a_repeat_listens_on_the_floor_and_waits_for_a_frame);
    RUN_TEST(test_busy_detector_does_not_hold_a_call);
    RUN_TEST(test_listen_mode_does_not_leak_into_inbound_session);
    RUN_TEST(test_listen_mode_restored_after_session_ends);
    RUN_TEST(test_disconnect_from_connected);
    RUN_TEST(test_connect_during_teardown_is_deferred_not_dropped);
    RUN_TEST(test_crossed_disconnect_is_answered);
    RUN_TEST(test_disconnect_sends_zero_in_reserved_bytes);
    RUN_TEST(test_disconnect_reports_measured_zero_db);
    RUN_TEST(test_disconnect_without_a_measurement_reports_unknown);
    RUN_TEST(test_disconnect_drops_the_estimate_on_return_to_idle);
    RUN_TEST(test_a_callers_refusal_over_encryption_goes_in_two_copies);
    RUN_TEST(test_a_callees_end_over_encryption_goes_once);
    RUN_TEST(test_disconnect_after_ours_is_the_answer);
    RUN_TEST(test_peer_calling_again_ends_teardown);
    RUN_TEST(test_ending_callee_takes_a_call_from_any_callsign);
    RUN_TEST(test_connected_callee_takes_its_callers_redial);
    RUN_TEST(test_deferred_connect_is_placed_after_teardown_timeout);
    RUN_TEST(test_disconnect_cancels_deferred_connect);
    RUN_TEST(test_listen_off_cancels_deferred_connect);
    RUN_TEST(test_connect_on_live_session_without_disconnect_is_not_queued);
    RUN_TEST(test_listen_off_drops_pending_accept);
    RUN_TEST(test_listen_off_drops_outgoing_call);
    RUN_TEST(test_listen_off_deferred_within_grace_accepting);
    RUN_TEST(test_listen_off_ends_listening_even_when_listen_on_follows);
    RUN_TEST(test_accepting_listens_until_listen_off_is_honoured);
    RUN_TEST(test_listen_off_releases_but_connect_starts_a_session);
    RUN_TEST(test_listen_off_in_calling_is_immediate);
    RUN_TEST(test_deferred_listen_off_survives_connect);
    RUN_TEST(test_held_disconnect_does_not_outlive_its_session);
    RUN_TEST(test_redial_inside_reply_guard_leaves_nothing_owed);
    RUN_TEST(test_disconnect_reply_survives_another_tx_complete);
    RUN_TEST(test_listen_off_drops_live_link_without_draining);
    RUN_TEST(test_listen_off_in_disconnecting_ends_the_session);
    RUN_TEST(test_rx_disconnect_from_connected);
    RUN_TEST(test_connected_rejects_zero_session_id);
    RUN_TEST(test_short_disconnect_needs_current_readings_in_both_directions);
    RUN_TEST(test_short_disconnect_retries_on_the_long_mode);
    RUN_TEST(test_abort_after_our_notice_keeps_one_long_try);
    RUN_TEST(test_listen_off_after_our_notice_keeps_one_long_try);
    RUN_TEST(test_abort_after_short_does_not_retry);
    RUN_TEST(test_listen_off_after_short_releases_the_radio);
    RUN_TEST(test_disconnect_keeps_the_long_mode_without_a_retry);
    RUN_TEST(test_disconnect_keeps_the_long_mode_after_a_weak_report);
    RUN_TEST(test_disconnect_keeps_the_long_mode_after_a_stale_report);
    RUN_TEST(test_disconnect_keeps_the_long_mode_without_a_report);
    RUN_TEST(test_app_disconnect_defers_with_backlog);
    RUN_TEST(test_repeat_disconnect_while_draining_ends_now);
    RUN_TEST(test_redial_while_draining_ends_the_drain);
    RUN_TEST(test_drain_ends_when_the_peer_falls_silent);
    RUN_TEST(test_disconnect_during_a_slow_exchange_still_drains);
    RUN_TEST(test_quiet_peer_disconnect_waits_only_for_the_answer_slot);
    RUN_TEST(test_silent_peer_after_hangup_is_ended_early);
    RUN_TEST(test_silent_peer_after_hangup_waits_the_callees_drain);
    RUN_TEST(test_silent_peer_without_hangup_waits_for_the_watchdog);
    RUN_TEST(test_watchdog_waits_for_an_answer_on_the_air);
    RUN_TEST(test_watchdog_does_not_wait_for_a_keydown_after_the_mark);
    RUN_TEST(test_watchdog_cuts_the_keydown_on_the_air);
    RUN_TEST(test_watchdog_disconnect_waits_out_the_answer_to_the_cut_keydown);
    RUN_TEST(test_watchdog_sends_one_disconnect_then_tells_the_host);
    RUN_TEST(test_watchdog_disconnect_mfsk_only);
    RUN_TEST(test_callee_watchdog_sends_one_disconnect_out_of_turn);
    RUN_TEST(test_callee_teardown_outlasts_a_false_preamble);
    RUN_TEST(test_callee_teardown_counts_the_hold_from_the_blind_bound);
    RUN_TEST(test_callee_teardown_never_keys_over_a_live_sync);
    RUN_TEST(test_callee_hangup_on_a_quiet_caller_tells_it_once);
    RUN_TEST(test_callee_ends_when_a_hung_up_callers_disconnect_is_lost);
    RUN_TEST(test_callee_hangup_on_a_live_caller_waits_for_its_slot);
    RUN_TEST(test_disconnect_waits_out_a_long_keydown);
    RUN_TEST(test_disconnect_keyed_deferral_is_bounded);
    RUN_TEST(test_disconnect_reply_waits_one_reply_guard);
    RUN_TEST(test_disconnect_reply_waits_out_the_announced_copy);
    RUN_TEST(test_deferred_disconnect_reply_redial_can_be_cancelled);
    RUN_TEST(test_bw500_stop_listen_cancels_the_wait_and_redial);
    RUN_TEST(test_lost_link_disconnect_at_bw500_waits_one_floor_frame);
    RUN_TEST(test_bw500_first_copy_alone_notifies_only_after_reply);
    RUN_TEST(test_unexpected_disconnect_size_cannot_reserve_a_floor_frame);
    RUN_TEST(test_rx_disconnect_with_backlog_ends_at_once);
    RUN_TEST(test_listen_off_drops_an_unsent_reply);
    RUN_TEST(test_abort_drops_an_unsent_reply);
    RUN_TEST(test_graceful_disconnect_keeps_the_reply_and_listen_off_lets_it_finish);
    RUN_TEST(test_notice_owed_until_the_reply_is_out);
    RUN_TEST(test_keydown_tells_peer_caller_disconnect);
    RUN_TEST(test_disconnect_retry_has_its_own_queue_gap);
    RUN_TEST(test_keydown_tells_peer_callee_disconnect);
    RUN_TEST(test_keydown_tells_peer_reply);
    RUN_TEST(test_disconnect_drain_timeout_forces_teardown);
    /* Timeout tests */
    RUN_TEST(test_disconnect_reply_keeps_measured_zero_db);
    RUN_TEST(test_disconnect_linger_keeps_the_estimate_until_a_new_call);
    RUN_TEST(test_linger_answers_a_callers_poll_in_its_slot);
    RUN_TEST(test_linger_answers_only_the_end_of_a_keydown);
    RUN_TEST(test_linger_answers_only_where_it_fits);
    RUN_TEST(test_linger_does_not_answer_a_late_frame_or_an_end_ack);
    RUN_TEST(test_linger_answers_at_most_twice);
    RUN_TEST(test_linger_ends_on_the_callers_ack);
    RUN_TEST(test_linger_ends_after_its_time);
    RUN_TEST(test_stale_accept_does_not_key_during_linger);
    RUN_TEST(test_stale_accept_leaves_the_linger_poll_slot_alone);
    RUN_TEST(test_stale_accept_does_not_rearm_an_expired_keyed_linger);
    RUN_TEST(test_linger_outlasts_its_time_while_an_answer_is_keyed);
    RUN_TEST(test_linger_keyed_at_its_end_waits_for_the_air);
    RUN_TEST(test_linger_ends_at_listen_off);
    RUN_TEST(test_linger_ends_at_a_new_call);
    RUN_TEST(test_linger_ends_at_the_callers_disconnect);
    RUN_TEST(test_no_linger_on_the_caller);
    RUN_TEST(test_no_linger_after_the_watchdog);
    RUN_TEST(test_no_linger_after_an_answered_disconnect);
    RUN_TEST(test_stale_accept_leaves_a_repeat_answer_alone);
    RUN_TEST(test_late_reply_backstop_is_not_a_repeat_window);
    RUN_TEST(test_late_reply_completion_during_listen_off_releases_the_deadline);
    RUN_TEST(test_late_reply_expiry_while_not_listening_frees_the_timer);
    RUN_TEST(test_a_repeated_disconnect_is_answered_again);
    RUN_TEST(test_repeat_guard_then_other_call);
    RUN_TEST(test_repeat_guard_then_other_call_and_late_data);
    RUN_TEST(test_repeat_guard_second_decode_and_other_tx);
    RUN_TEST(test_late_repeat_before_expiry_event);
    RUN_TEST(test_a_repeated_disconnect_is_answered_only_in_its_wait);
    RUN_TEST(test_a_new_call_drops_the_answer_to_a_repeat);
    RUN_TEST(test_call_timeout);
    RUN_TEST(test_call_timeout_no_listen);
    RUN_TEST(test_call_gives_up_at_call_max_s);
    RUN_TEST(test_call_max_s_zero_sends_every_retry);
    RUN_TEST(test_call_holds_while_callee_takes_another_caller);
    RUN_TEST(test_call_ignores_rival_for_other_station);
    RUN_TEST(test_call_hold_renewed_by_callees_accept);
    RUN_TEST(test_call_holds_while_callee_is_answered);
    RUN_TEST(test_call_third_callers_repeats_do_not_extend_hold);
    RUN_TEST(test_call_hold_not_renewed_by_any_frame);
    RUN_TEST(test_call_holds_while_callee_calls_another);
    RUN_TEST(test_call_first_waits_after_recent_rival);
    RUN_TEST(test_call_rival_release_is_spread);
    RUN_TEST(test_call_rival_hold_keeps_call_max_s);
    RUN_TEST(test_call_rival_hold_has_a_ceiling);
    RUN_TEST(test_call_max_s_leaves_default_retries_alone);
    RUN_TEST(test_accepting_gives_up_after_budget);
    RUN_TEST(test_accept_fallback_completes_on_first_frame);
    RUN_TEST(test_repeat_call_keeps_the_encryption_answer);
    RUN_TEST(test_accepting_releases_on_the_callers_disconnect);
    RUN_TEST(test_accepting_keeps_answering_past_another_sessions_disconnect);
    RUN_TEST(test_accept_fallback_ends_on_the_callers_disconnect);
    RUN_TEST(test_accept_fallback_holds_the_host_until_the_late_connect);
    RUN_TEST(test_accept_fallback_hold_ends_with_one_cancelpending);
    RUN_TEST(test_accept_fallback_listens_on_negotiated_floor);
    RUN_TEST(test_accept_fallback_checks_the_queued_listener_seed);
    RUN_TEST(test_accept_fallback_late_hold_timer_keeps_original_expiry);
    RUN_TEST(test_accept_fallback_overdue_hold_expires_in_same_dispatch);
    RUN_TEST(test_accept_fallback_no_hold_past_the_last_accept);
    RUN_TEST(test_accept_fallback_no_hold_without_a_keyed_accept);
    RUN_TEST(test_accept_fallback_hold_released_by_the_callers_disconnect);
    RUN_TEST(test_accept_fallback_hold_released_by_the_hosts_disconnect);
    RUN_TEST(test_accept_fallback_hold_released_by_listen_off_and_connect);
    RUN_TEST(test_accept_fallback_hold_hands_over_to_a_new_call);
    RUN_TEST(test_accept_fallback_keeps_the_session_bandwidth_for_a_late_connect);
    RUN_TEST(test_accept_fallback_end_gives_the_session_bandwidth_up);
    RUN_TEST(test_ended_session_is_not_resurrected_by_a_late_frame);
    RUN_TEST(test_accepting_rx_call_rearms_budget);
    RUN_TEST(test_accepting_repeat_call_sends_pending_again);
    RUN_TEST(test_accepting_same_caller_new_session_is_answered);
    RUN_TEST(test_accepting_new_session_call_in_accept_window_is_ignored);
    RUN_TEST(test_accepting_new_session_call_decoded_too_late_is_ignored);
    RUN_TEST(test_accepting_new_session_waits_for_deferred_listen_off);
    RUN_TEST(test_accepting_call_decoded_while_keyed_is_not_answered);
    RUN_TEST(test_accepting_call_decoded_too_late_is_not_answered);
    RUN_TEST(test_accepting_call_within_the_decode_bound_is_answered);
    RUN_TEST(test_listening_late_first_call_waits_for_the_next);
    RUN_TEST(test_fallback_new_caller_waits_for_its_own_accept);
    RUN_TEST(test_fallback_redial_waits_for_its_own_accept);
    RUN_TEST(test_fallback_new_local_call_waits_for_its_own_accept);
    RUN_TEST(test_accepting_redial_on_a_different_local_call_is_not_a_repeat);
    RUN_TEST(test_fallback_repeat_keeps_the_first_accept);
    RUN_TEST(test_fallback_keeps_the_answer_across_a_late_call);
    RUN_TEST(test_default_call_accept_slots_are_short);
    RUN_TEST(test_retries_scale_fast_call_slots);
    RUN_TEST(test_stop_listen);
    RUN_TEST(test_timeout_ms_idle);
    RUN_TEST(test_accept_is_only_sent_in_answer_to_a_heard_call);
    RUN_TEST(test_accepting_silent_wait_gives_up_after_budget);
    RUN_TEST(test_stale_accept_disconnect_waits_the_reply_guard);
    RUN_TEST(test_stale_accept_must_name_the_station_called);
    RUN_TEST(test_stale_accept_twice_still_waits_for_one_guard);
    RUN_TEST(test_stale_accept_waits_for_queued_reply_to_air);
    RUN_TEST(test_listen_toggle_does_not_unqueue_the_late_reply);
    RUN_TEST(test_stale_accept_queue_hold_has_a_backstop);
    RUN_TEST(test_stale_accept_cannot_rearm_under_a_keyed_reply);
    RUN_TEST(test_stale_accept_does_not_interrupt_accept_fallback);
    RUN_TEST(test_taking_an_incoming_call_retires_the_outgoing_call);
    RUN_TEST(test_foreign_accept_in_listening_is_ignored);
    RUN_TEST(test_caller_records_the_accept_carrier);
    RUN_TEST(test_callee_records_the_accept_carrier);
    RUN_TEST(test_answer_bw500_default_answers_a_narrow_call);
    RUN_TEST(test_answer_bw500_off_ignores_a_narrow_call);
    RUN_TEST(test_answer_bw500_off_answers_wide_calls);
    RUN_TEST(test_answer_bw500_off_leaves_an_accept_fallback_alone);
    RUN_TEST(test_answer_bw500_off_still_answers_a_repeat_of_an_answered_session);
    RUN_TEST(test_answer_bw500_off_narrow_redial_ends_the_answer);
    RUN_TEST(test_answer_bw500_off_narrow_redial_in_the_accept_window_is_ignored);
    RUN_TEST(test_answer_bw500_on_narrow_redial_is_answered);
    RUN_TEST(test_answer_bw500_off_narrow_redial_still_ends_the_session);
    RUN_TEST(test_answer_bw500_off_narrow_redial_still_ends_a_teardown);
    RUN_TEST(test_answer_bw500_off_ignores_a_wide_call_on_mfsk500);
    RUN_TEST(test_answer_bw500_off_ignores_a_short_call_at_500);
    RUN_TEST(test_answer_bw500_off_no_accept_to_a_repeat_on_mfsk500);
    RUN_TEST(test_answer_bw500_off_fallback_ignores_a_repeat_on_mfsk500);
    RUN_TEST(test_short_connect_wide_only_rejects_a_deep_floor);
    RUN_TEST(test_short_connect_few_retries_keep_the_ordinary_floors);
    RUN_TEST(test_short_connect_repeat_near_the_floor_boundary);
    RUN_TEST(test_short_connect_repeat_uses_the_short_calls_snr);
    RUN_TEST(test_answer_bw500_off_ends_a_wide_call_answered_narrow);
    RUN_TEST(test_answer_bw500_off_other_calls_connect);
    return UNITY_END();
}
