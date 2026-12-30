/*
 * The compression negotiation's rules in the session glue (arq.c,
 * cb_compression_negotiate, #506): a station with [compression] off offers
 * nothing and answers nothing; one that is on offers on its CALLs, answers
 * what a CALL offered, and the car compresses only when both ends said yes --
 * and not on an encrypted session, whose payload is ciphertext.
 *
 * arq.c is included for its static callbacks, as test_arq_reactor_lock.c does.
 * No ARQ thread is started.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* BUFFER as the host reads it when its DISCONNECTED goes out. */
#define arq_tnc_send_disconnected noted_disconnected
#include "../../datalink_arq/arq.c"
#undef arq_tnc_send_disconnected
static int g_shown_at_disc = -1;
void noted_disconnected(void) { g_shown_at_disc = arq_buffer_bytes_nowait(); }

#include <stdio.h>
#include <unistd.h>

#include "unity.h"

/* ---- what arq.c takes from the modem and its threads ---- */

cbuf_handle_t data_rx_buffer_arq;
cbuf_handle_t data_tx_buffer_arq;
cbuf_handle_t data_tx_buffer_arq_control;

int  arq_modem_queue_init(size_t capacity) { (void)capacity; return 0; }
void arq_modem_queue_shutdown(void) { }
int  arq_modem_enqueue(const arq_action_t *action) { (void)action; return 0; }
bool arq_modem_dequeue(arq_action_t *action, int timeout_ms) { (void)action; (void)timeout_ms; return false; }
void arq_modem_set_event_fn(void (*fn)(int mode, bool ptt_on)) { (void)fn; }
bool arq_modem_channel_busy(void) { return false; }
void arq_modem_crc_seed(uint16_t seed) { (void)seed; }
void arq_modem_floor_mode(int mode) { (void)mode; }
void arq_modem_ptt_off(void) { }
void arq_modem_cut_tx(const char *why) { (void)why; }
int  arq_modem_preferred_rx_mode(const arq_session_t *sess) { (void)sess; return 0; }
int  arq_modem_preferred_tx_mode(const arq_session_t *sess) { (void)sess; return 0; }
bool tnc_rx_reader_attached(void) { return false; }

/* a session id: random bits (6, nonzero) above the encryption offer */
#define ID(r, enc) ((uint8_t)(((r) << 1) | ((enc) ? ARQ_CALL_CRYPTO_OFFER : 0)))

void setUp(void)
{
    arq_compression_configure(true);
    arq_compression_set_host(true);
    memset(&g_neg, 0, sizeof g_neg);
    memset(&g_cneg, 0, sizeof g_cneg);
}
void tearDown(void) { arq_compression_configure(false); }

void test_a_station_with_it_off_offers_and_answers_nothing(void)
{
    arq_compression_configure(false);
    uint8_t id = ID(7, false);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false));
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_CALL_IN, "A", ID(7, false), true));
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", ID(7, false), false));
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", ID(7, false), false));
}

/* The caller: it offers, hears the answer, and the session compresses only if
 * the ACCEPT took the offer. */
void test_the_caller_compresses_when_the_accept_took_the_offer(void)
{
    uint8_t id = ID(7, false);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false));
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_CALL_TX, "B", id, false));
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "B", id, false));   /* not answered yet */
    cb_compression_negotiate(ARQ_NEG_ACCEPT_IN, "B", id, true);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "B", id, false));
}

void test_the_caller_does_not_compress_when_the_accept_did_not(void)
{
    uint8_t id = ID(9, false);
    cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false);
    cb_compression_negotiate(ARQ_NEG_ACCEPT_IN, "B", id, false);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "B", id, false));
}

/* An ACCEPT of another id answers another CONNECT. */
void test_an_accept_of_another_id_is_not_ours(void)
{
    uint8_t id = ID(9, false), other = ID(9, true);
    cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false);
    cb_compression_negotiate(ARQ_NEG_ACCEPT_IN, "B", other, true);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "B", id, false));
}

/* A CALL that did not offer: the caller (a release without compression, or one
 * with it off) gets no answer bit, and the session does not compress. */
void test_the_callee_answers_only_what_was_offered(void)
{
    uint8_t id = ID(5, false);
    cb_compression_negotiate(ARQ_NEG_CALL_IN, "A", id, false);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", id, false));
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", id, false));

    id = ID(6, false);
    cb_compression_negotiate(ARQ_NEG_CALL_IN, "A", id, true);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", id, false));
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", id, false));
    /* ...and not for another session's id */
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", ID(7, false), false));
}

/* The host's COMPRESSION OFF: its CONNECTs do not offer, decided at the CONNECT
 * (a change in the middle of a call waits for the next one), and an ACCEPT that
 * took an offer all the same does not turn it on. */
void test_the_host_decides_for_the_calls_it_makes(void)
{
    uint8_t id = ID(7, false);
    arq_compression_set_host(false);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false));
    arq_compression_set_host(true);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_CALL_TX, "B", id, false));
    cb_compression_negotiate(ARQ_NEG_ACCEPT_IN, "B", id, true);
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "B", id, false));

    id = ID(8, false);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_CALL_OUT, "B", id, false));
    arq_compression_set_host(false);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_CALL_TX, "B", id, false));
}

/* The caller decides, for both directions: the callee's host said OFF, the
 * caller offers, the session compresses. */
void test_a_call_answered_follows_its_caller(void)
{
    uint8_t id = ID(6, false);
    arq_compression_set_host(false);
    cb_compression_negotiate(ARQ_NEG_CALL_IN, "A", id, true);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", id, false));
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", id, false));
}

/* An encrypted session compresses in its records, before they are sealed, and
 * not in the car, where the payload is ciphertext. */
void test_an_encrypted_session_compresses_in_its_records(void)
{
    uint8_t id = ID(5, true);
    cb_compression_negotiate(ARQ_NEG_CALL_IN, "A", id, true);
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_ACCEPT_OUT, "A", id, false));   /* answered ... */
    g_neg.valid = true; g_neg.caller = false; g_neg.session_id = id; g_neg.offer = true; g_neg.accept = true;
    TEST_ASSERT_FALSE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", id, false));  /* ... not in the car */
    g_neg.accept = false;                                /* the encryption was not taken: it is plaintext */
    TEST_ASSERT_TRUE(cb_compression_negotiate(ARQ_NEG_SESSION_UP, "A", id, false));
}

static void end_test_session(void)
{
    g_sess.car = NULL;
    g_sess.car_active = false;
    g_sess.conn_state = ARQ_CONN_DISCONNECTED;
    g_initialized = false;
    circular_buf_free(g_app_tx_buf);                     /* each test makes its own */
    g_app_tx_buf = NULL;
}

/* CLEANTXBUFFER (#803 review): the host's clean command drops what the car had read out of
 * the application's buffer into its own and no block has taken -- up to ~18 KB with
 * compression on -- not only what is still in the application's buffer.  BPQ32 sends it
 * right before DISCONNECT at its session time limit; the drain would otherwise wait for
 * the rest, minutes at the floor.  The bytes in the open blocks stay: they are on their way. */
void test_cleantxbuffer_drops_the_bytes_the_car_holds(void)
{
    static car_t car;
    car_io_t io;
    memset(&io, 0, sizeof io);
    car_init(&car, &io, 4, 4);
    car.comp = true;
    car.nsb = 1;
    car.sb[0].app_len = 700;
    car.comp_len = 6000; car.comp_pos = 1500;
    g_initialized = true;
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    TEST_ASSERT_NOT_NULL(g_app_tx_buf);
    g_sess.car = &car;
    g_sess.car_active = true;
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    arq_fsm_tx_dropped_by_host(&g_sess);                 /* the count as an event leaves it */
    TEST_ASSERT_EQUAL_INT(5200, arq_buffer_bytes_nowait());

    arq_cmd_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = ARQ_CMD_CLEAN_TX_BUFFER;
    handle_cmd(&m);
    int shown = arq_buffer_bytes_nowait();

    end_test_session();
    car.comp = false;
    TEST_ASSERT_EQUAL_size_t_MESSAGE(0, car.comp_len, "the car's held bytes survived the clean");
    TEST_ASSERT_EQUAL_size_t(700, car_tx_inflight(&car));
    TEST_ASSERT_EQUAL_INT_MESSAGE(700, shown, "BUFFER still counts the bytes the clean dropped");
}

/* An encrypted session that fails drops the host's queue at once, and
 * DISCONNECTED follows only after the teardown on the air.  BUFFER 0 in between
 * would say the peer has those bytes, and the host lets its copy go (#834). */
void test_buffer_is_not_zero_when_an_encrypted_session_fails(void)
{
    static car_t car;
    car_io_t io;
    memset(&io, 0, sizeof io);
    car_init(&car, &io, 4, 4);
    uint8_t queued[500] = { 0 };
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    TEST_ASSERT_NOT_NULL(g_app_tx_buf);
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, queued, sizeof queued));
    g_initialized = true;
    arq_xs_begin_clear(&g_xs);
    g_sess.car = &car;
    g_sess.car_active = true;
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    arq_fsm_tx_dropped_by_host(&g_sess);                 /* none in flight; the last test's count goes */
    TEST_ASSERT_EQUAL_INT(500, arq_buffer_bytes_nowait());

    crypto_abort("test");
    int at_abort = arq_buffer_bytes_nowait();
    arq_fsm_tx_dropped_by_host(&g_sess);                 /* the end of the dispatch: the exact count */
    int after_dispatch = arq_buffer_bytes_nowait();
    size_t left = size_buffer(g_app_tx_buf);
    g_shown_at_disc = -1;
    cb_notify_disconnected(false);
    int after = arq_buffer_bytes_nowait();

    end_test_session();
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, g_shown_at_disc, "BUFFER 0 just before DISCONNECTED");
    TEST_ASSERT_EQUAL_INT(0, after);
    TEST_ASSERT_EQUAL_size_t(0, left);
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(0, at_abort, "BUFFER 0 for bytes the failure dropped");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(0, after_dispatch, "BUFFER 0 once the dispatch ended");
}

/* The host redials while the failed session is still ending: the FSM then
 * skips the old session's DISCONNECTED, the end of BUFFER's hold.  The host
 * let those bytes go (docs/TNC.md), so BUFFER drops at the CONNECT, and counts
 * what the host writes for the new call. */
void test_a_redial_ends_a_failed_sessions_hold_on_buffer(void)
{
    static car_t car;
    car_io_t io;
    memset(&io, 0, sizeof io);
    car_init(&car, &io, 4, 4);
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    TEST_ASSERT_NOT_NULL(g_app_tx_buf);
    g_initialized = true;
    arq_xs_begin_clear(&g_xs);
    g_sess.car = &car;
    g_sess.car_active = true;
    g_sess.conn_state = ARQ_CONN_CONNECTED;
    arq_fsm_tx_dropped_by_host(&g_sess);
    /* No reactor thread in this fixture. Start with an empty event queue. */
    g_evq_head = g_evq_tail = g_evq_count = 0;
    crypto_abort("test");
    arq_event_t ev;
    TEST_ASSERT_TRUE(evq_pop_locked(&ev));
    TEST_ASSERT_EQUAL_INT(ARQ_EV_APP_DISCONNECT, ev.id);
    g_sess.teardown = ARQ_TD_DRAINING;                   /* the APP_DISCONNECT it pushed */
    int held = arq_buffer_bytes_nowait();

    arq_cmd_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = ARQ_CMD_CONNECT;
    snprintf(m.arg0, sizeof m.arg0, "SRC");
    snprintf(m.arg1, sizeof m.arg1, "DST2");
    m.connect_id = ++g_connect_sent;
    handle_cmd(&m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, arq_buffer_bytes_nowait(), "BUFFER must hold until dispatch");
    TEST_ASSERT_TRUE(evq_pop_locked(&ev));
    TEST_ASSERT_EQUAL_INT(ARQ_EV_APP_CONNECT, ev.id);
    TEST_ASSERT_EQUAL_UINT64(m.connect_id, ev.connect_id);
    pthread_mutex_lock(&g_sess_lock);
    dispatch_connect(&ev);
    pthread_mutex_unlock(&g_sess_lock);
    int at_redial = arq_buffer_bytes_nowait();
    uint8_t next[300] = { 0 };
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, next, sizeof next));
    int with_bytes = arq_buffer_bytes_nowait();
    bool still_failed = g_xs.state == ARQ_XS_FAILED;
    crypto_abort("test again");                          /* a failure afterwards holds again */
    int again = arq_buffer_bytes_nowait();

    g_sess.teardown = ARQ_TD_NONE;
    g_sess.pending_connect_call[0] = '\0';
    arq_xs_end(&g_xs);
    g_failed_replaced = false;
    end_test_session();
    TEST_ASSERT_EQUAL_INT(1, held);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, at_redial, "BUFFER held for a session the host replaced");
    TEST_ASSERT_EQUAL_INT_MESSAGE(300, with_bytes, "the new call's bytes not counted");
    TEST_ASSERT_TRUE_MESSAGE(still_failed, "the old session's frames must stay refused");
    TEST_ASSERT_EQUAL_INT(1, again);
}

/* With [crypto] on, BUFFER counts what the host has queued before the session
 * is up and during its handshake, as with [crypto] off: docs/TNC.md says it
 * counts bytes written while no session is up, and tells a host that needs
 * an empty queue to check for BUFFER 0.  It read 0, and only the handshake
 * message during the handshake. */
#if defined(ARQ_HAVE_CRYPTO)
#include <sys/stat.h>
#include "noise_kk.h"
static char g_key_dir[] = "crypto_buffer_XXXXXX";
static void configure_crypto(arq_crypto_mode_t mode)
{
    static bool made;
    char key[64];
    if (!made)
        TEST_ASSERT_NOT_NULL(mkdtemp(g_key_dir));
    made = true;
    snprintf(key, sizeof key, "%s/station.key", g_key_dir);
    FILE *f = fopen(key, "wb");
    uint8_t k[32];
    memset(k, 0x41, sizeof k);
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL_size_t(32, fwrite(k, 1, 32, f));
    fclose(f);
    chmod(key, 0600);
    TEST_ASSERT_EQUAL_INT(0, arq_crypto_configure(mode, key, g_key_dir));
}
#endif

/* BUFFER, the FSM's figure, with 300 bytes queued and the layer as it is. */
static void buffer_with_300_queued(int *buffer, int *fsm)
{
    uint8_t b[300] = { 0 };
    if (g_app_tx_buf)                                    /* the clean test's */
        circular_buf_free(g_app_tx_buf);
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    TEST_ASSERT_NOT_NULL(g_app_tx_buf);
    TEST_ASSERT_EQUAL_INT(0, write_buffer(g_app_tx_buf, b, sizeof b));
    g_initialized = true;
    *buffer = arq_buffer_bytes_nowait();
    *fsm = cb_tx_backlog();
    g_initialized = false;
    circular_buf_free(g_app_tx_buf);
    g_app_tx_buf = NULL;
}

void test_buffer_counts_bytes_queued_before_an_encrypted_session(void)
{
#if !defined(ARQ_HAVE_CRYPTO)
    TEST_IGNORE_MESSAGE("built without libsodium");
#else
    int buffer, fsm;
    memset(&g_xs, 0, sizeof g_xs);                       /* ARQ_XS_IDLE: startup, and between sessions */

    buffer_with_300_queued(&buffer, &fsm);
    TEST_ASSERT_EQUAL_INT(300, buffer);                  /* [crypto] off, as before */

    arq_crypto_mode_t modes[] = { ARQ_CRYPTO_OPTIONAL, ARQ_CRYPTO_REQUIRED };
    int idle_buffer[2], idle_fsm[2];
    for (size_t i = 0; i < 2; i++)
    {
        configure_crypto(modes[i]);
        buffer_with_300_queued(&idle_buffer[i], &idle_fsm[i]);
    }

    /* The handshake: our message, and the host's bytes as they will go out. */
    uint8_t priv[32], peer_priv[32], peer_pub[32];
    memset(priv, 0x41, sizeof priv);
    memset(peer_priv, 0x52, sizeof peer_priv);
    TEST_ASSERT_EQUAL_INT(0, noise_pubkey(peer_priv, peer_pub));
    arq_xs_params_t p = { .initiator = true, .initiator_call = "PU2UIT-2", .responder_call = "PU2UIT-3",
                          .bw_token = 2, .session_id = 0x2a, .offer_bit = true, .accept_bit = true };
    TEST_ASSERT_EQUAL_INT(0, arq_xs_begin_secure_with_keys(&g_xs, &p, priv, peer_pub));
    int hs = (int)(g_xs.hs_out_len - g_xs.hs_out_off);
    buffer_with_300_queued(&buffer, &fsm);
    arq_xs_end(&g_xs);
    arq_crypto_configure(ARQ_CRYPTO_OFF, NULL, NULL);
    char key[64];
    snprintf(key, sizeof key, "%s/station.key", g_key_dir);
    remove(key);
    rmdir(g_key_dir);
    for (size_t i = 0; i < 2; i++)
    {
        TEST_ASSERT_EQUAL_INT_MESSAGE(300, idle_buffer[i], arq_crypto_mode_name(modes[i]));
        TEST_ASSERT_EQUAL_INT(0, idle_fsm[i]);           /* the FSM: no session to send them in */
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(hs + 300 + ARQ_CRYPTO_REC_OVERHEAD, buffer,
                                  "the host's bytes not counted in the handshake");
    TEST_ASSERT_EQUAL_INT(hs, fsm);                      /* nothing of the host's goes yet */
#endif
}

/* A refusal over encryption (required mode meets a clear peer, a wrong key)
 * ends the session as the host's ABORT does: nothing of it may go on the air,
 * so the carousel is not drained.  A plain DISCONNECT kept a required station
 * keying the floor for 95 s (AG7JC, 2026-12-22). */
void test_a_refusal_over_encryption_ends_at_once(void)
{
    g_app_tx_buf = circular_buf_init(g_app_tx_storage, APP_TX_BUF_SIZE);
    TEST_ASSERT_NOT_NULL(g_app_tx_buf);
    g_initialized = true;
    arq_xs_begin_clear(&g_xs);
    pthread_mutex_lock(&g_evq_lock);
    g_evq_head = g_evq_tail = g_evq_count = 0;
    pthread_mutex_unlock(&g_evq_lock);

    crypto_abort("test");
    pthread_mutex_lock(&g_evq_lock);
    size_t n = g_evq_count;
    arq_event_t ev = g_evq[g_evq_head];
    g_evq_head = g_evq_tail = g_evq_count = 0;
    pthread_mutex_unlock(&g_evq_lock);

    arq_xs_end(&g_xs);
    g_failed_replaced = false;
    end_test_session();
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_INT(ARQ_EV_APP_DISCONNECT, ev.id);
    TEST_ASSERT_TRUE_MESSAGE(ev.abort, "a refusal over encryption drained the carousel first");
    TEST_ASSERT_TRUE_MESSAGE(ev.tell_twice, "a refusal over encryption is told to the peer in one copy");
}

/* A CALL that offers encryption to a station with [crypto] off is said in the
 * log as it is answered -- a caller requiring encryption hangs up before the
 * callee's session is up, and the callee's host has no other way to learn why.
 * Only that CALL: not the next one, which offers nothing, nor our own. */
static int lines_saying(const char *path, const char *what)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, fp))
        if (strstr(line, what))
            n++;
    fclose(fp);
    return n;
}

void test_an_offer_answered_in_the_clear_is_said(void)
{
    char log[] = "/tmp/mercury_offer_XXXXXX";
    int fd = mkstemp(log);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    TEST_ASSERT_EQUAL_INT(0, hermes_log_init(64));
    TEST_ASSERT_EQUAL_INT(0, hermes_log_set_file(log, HERMES_LOG_LEVEL_DEBUG, false));
    hermes_log_set_level(HERMES_LOG_LEVEL_ERROR);    /* the line goes to the file, not the run */

    arq_crypto_configure(ARQ_CRYPTO_OFF, NULL, NULL);
    cb_crypto_negotiate(ARQ_NEG_CALL_IN, "TESTA", (uint8_t)(0x40 | ARQ_CALL_CRYPTO_OFFER), true);
    cb_crypto_negotiate(ARQ_NEG_CALL_IN, "TESTB", 0x40, false);    /* the next CALL offers nothing */
    cb_crypto_negotiate(ARQ_NEG_CALL_OUT, "TESTC", 0x44, false);   /* our own CALLs never note */
    hermes_log_shutdown();                                         /* written out */

    TEST_ASSERT_EQUAL_INT(1, lines_saying(log, "TESTA's CALL offers encryption; answering in the clear"));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, lines_saying(log, "answering in the clear"),
                                  "a CALL that offered nothing, or our own, was said too");
    unlink(log);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_station_with_it_off_offers_and_answers_nothing);
    RUN_TEST(test_the_caller_compresses_when_the_accept_took_the_offer);
    RUN_TEST(test_the_caller_does_not_compress_when_the_accept_did_not);
    RUN_TEST(test_an_accept_of_another_id_is_not_ours);
    RUN_TEST(test_the_callee_answers_only_what_was_offered);
    RUN_TEST(test_the_host_decides_for_the_calls_it_makes);
    RUN_TEST(test_a_call_answered_follows_its_caller);
    RUN_TEST(test_an_encrypted_session_compresses_in_its_records);
    RUN_TEST(test_cleantxbuffer_drops_the_bytes_the_car_holds);
    RUN_TEST(test_buffer_is_not_zero_when_an_encrypted_session_fails);
    RUN_TEST(test_a_redial_ends_a_failed_sessions_hold_on_buffer);
    RUN_TEST(test_buffer_counts_bytes_queued_before_an_encrypted_session);
    RUN_TEST(test_a_refusal_over_encryption_ends_at_once);
    RUN_TEST(test_an_offer_answered_in_the_clear_is_said);
    return UNITY_END();
}
