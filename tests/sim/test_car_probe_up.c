/* tests/sim/test_car_probe_up.c -- a receiver does not probe a faster rung
 * from one that has delivered nothing, and a probe whose poll was lost does
 * not count against the rung.  Includes carousel.c for its statics.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "unity.h"
#include "../../datalink_arq/carousel.c"

static car_t car;
static void no_pattern(void *ctx, int kind) { (void)ctx; (void)kind; }

void setUp(void)
{
    car_io_t io;
    memset(&io, 0, sizeof(io));
    io.pattern = no_pattern;   /* a peer that can send the floor's patterns */
    car_init(&car, &io, 3, 0);
    car.snr_valid = true; car.snr_ema = car.snr_last = 3.1f; car.snr_ms = 1;
}
void tearDown(void) {}

/* One round of one frame on lv, as a receiver scores it. */
static void score(int lv, int seen)
{
    car.poll_level = lv; car.poll_n = 1;
    car.round_lv = lv; car.round_seen = seen; car.round_frames = 1; car.rx_tail = seen > 0;
    rx_score(&car, lv, 1, 10000);
    car.polls++;
}

/* On air (KG9NI to K7EK, 2026-11-23 00:36): K7EK lost its one DATAC3 round at
 * 3.1 dB and asked for DATAC1.  The rung stays where the SNR started it. */
void test_a_lost_first_round_does_not_probe_up(void)
{
    score(3, 0);
    TEST_ASSERT_TRUE(fabs(level_delivery(&car, 3) - 0.5) < 1e-9);   /* the prior alone */
    TEST_ASSERT_TRUE(choose_level(&car, 10000) <= 3);
}

/* Try the return path alone on a link where DATAC16 would be
 * used. Two asks at this reading, or only control heard, are not
 * enough to infer one-way loss. */
void test_return_probe_needs_prior_data_and_three_asks(void)
{
    car.master = true;
    car.m_kind = KD_REQ;
    car.snr_ema = 2.0f;
    car.reqs = 3;
    car.m_heard_ever = true;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.peer_data_ms = 1;
    car.rx_data_lv = 3;
    car.reqs = 2;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.reqs = 3;
    car.snr_ema = ARQ_SNR_MIN_CTL_FAST_DB;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.snr_ema = 2.0f;
    car.m_kind = KD_ROUND;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.m_kind = KD_REQ;
    car.rx_data_lv = 0;
    car.peer_unopened = true;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.peer_unopened = false;
    car.peer_hi_known = true;
    car.peer_hi = (uint8_t)(car.rbase - 1);
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    TEST_ASSERT_EQUAL_INT(0, car.peer_ctl_deaf);
    ctl_loss_expired(&car);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

/* ACCEPT seeded the SNR, but M has decoded no reply since. Give a
 * complete short opening the same third-ask probe as a data exchange. */
void test_opening_return_probe_needs_one_complete_frame(void)
{
    car.master = true;
    car.snr_ms = 0;
    car.snr_ema = 1.0f;
    car.m_kind = KD_REQ;
    car.last_lv = 1; car.last_nf = 1;
    car.nsb = 1;
    car.sb[0].K = car.sb[0].sent = 2;
    car.reqs = 2;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.reqs = 3;
    car.last_lv = CAR_NLEVELS;
    TEST_ASSERT_FALSE(short_opening(&car));
    car.last_lv = 1;
    car.sb[0].K = 0;
    TEST_ASSERT_FALSE(short_opening(&car));
    car.sb[0].K = 2;
    car.sb[0].sent = 1;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.sb[0].K = car.sb[0].sent = block_k_for(&car, car.last_lv);
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.sb[0].K = car.sb[0].sent = 2;
    car.last_nf = 2;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.last_nf = 1;
    car.snr_ms = 1;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.snr_ms = 0;
    car.peer_ctl_deaf = CAR_DEAF_SNR;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    car.peer_ctl_deaf = 0;
    ctl_deaf_on_asks(&car, 30000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    TEST_ASSERT_EQUAL_INT(0, car.peer_ctl_deaf);
}

static void no_key(void *ctx, const car_frame_t *fr, int n) { (void)ctx; (void)fr; (void)n; }

static size_t opening_left;
static size_t opening_pending(void *ctx) { (void)ctx; return opening_left; }
static size_t opening_read(void *ctx, uint8_t *p, size_t max)
{
    (void)ctx;
    size_t n = opening_left < max ? opening_left : max;
    memset(p, 'A', n);
    opening_left -= n;
    return n;
}

/* A later application write waits for the opening round to be
 * answered. It cannot change whether that round finished a block. */
static void opening_asked_again(size_t bytes)
{
    car.master = true;
    car.snr_ms = 0;
    car.snr_ema = 1.0f;
    car.io.keydown = no_key;
    car.io.tx_pending = opening_pending;
    car.io.tx_read = opening_read;
    car.tx_level = 2; car.tx_n = 1;
    opening_left = bytes;
    TEST_ASSERT_TRUE(send_round(&car, 1));
    TEST_ASSERT_EQUAL_INT(1, car.last_nf);
    TEST_ASSERT_EQUAL_INT(1, car.nsb);
    car.m_kind = KD_REQ;
    car.reqs = 3;
}

void test_opening_probe_skips_an_upload_already_in_progress(void)
{
    opening_asked_again(8192);
    TEST_ASSERT_TRUE(opening_left > 0);
    TEST_ASSERT_FALSE(short_opening(&car));
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

void test_opening_probe_skips_buffered_compression_input(void)
{
    opening_asked_again(8);
    car.comp = true;
    car.comp_len = 2; car.comp_pos = 1;
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

void test_a_later_write_does_not_cancel_the_opening_probe(void)
{
    opening_asked_again(8);
    TEST_ASSERT_EQUAL_INT(0, opening_left);
    opening_left = 5;
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    TEST_ASSERT_EQUAL_INT(0, car.peer_ctl_deaf);
    TEST_ASSERT_EQUAL_INT(5, opening_left);
    car.reqs++;
    ctl_deaf_on_asks(&car, 67000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    TEST_ASSERT_EQUAL_INT(5, opening_left);
}

void test_one_unanswered_opening_probe_costs_one_slow_slot(void)
{
    opening_asked_again(8);
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    TEST_ASSERT_TRUE(car.deadline[CAR_T_F] > 45000);
    car.reqs++;
    ctl_deaf_on_asks(&car, 67000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
    TEST_ASSERT_TRUE(car.deadline[CAR_T_F] == 0);
    car.reqs++;
    ctl_deaf_on_asks(&car, 78000);
    TEST_ASSERT_EQUAL_INT(0, car.ctl_deaf);
}

void test_a_new_reading_keeps_the_loss_timer(void)
{
    opening_asked_again(8);
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    car.reqs++;
    car.m_heard_ever = true;
    car.snr_ms = 48000;
    ctl_deaf_on_asks(&car, 67000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    TEST_ASSERT_TRUE(car.deadline[CAR_T_F] > 67000);
}

void test_opening_probe_keeps_a_silence_fallback(void)
{
    opening_asked_again(8);
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    car_on_tx_done(&car, S_FALLBACK_MS + 1);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_SNR, car.ctl_deaf);
    car.reqs++;
    ctl_deaf_on_asks(&car, 77000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_SNR, car.ctl_deaf);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_SNR, car.peer_ctl_deaf);
}

void test_opening_probe_keeps_a_hard_fallback(void)
{
    opening_asked_again(8);
    ctl_deaf_on_asks(&car, 45000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_LOSS, car.ctl_deaf);
    car.ctl_deaf = CAR_DEAF_HARD;
    car.reqs++;
    ctl_deaf_on_asks(&car, 67000);
    TEST_ASSERT_EQUAL_INT(CAR_DEAF_HARD, car.ctl_deaf);
}

static void missed_round(int lv, bool both)
{
    car.io.keydown = no_key;
    car.peer_data_ms = car.peer_snr_ms = 1;
    car.last_nf = both ? 1 : 0;
    car.peer_snr_db = 2.0f;
    car.snr_last = car.snr_ema = 2.0f;
    car.rx_level = car.poll_level = car.s_prev_lv = 3;
    car.rx_mk = 9; car.req_mk = 10; car.req_lv = lv; car.req_n = 1;
    s_answer(&car, 10000, true);
}

void test_repeated_req_scores_the_missing_round_once(void)
{
    missed_round(3, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
    car.tx_busy = false;
    s_answer(&car, 21000, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
}

void test_req_on_an_unheard_rung_updates_fallback_not_score(void)
{
    missed_round(2, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[2].rounds);
    TEST_ASSERT_EQUAL_INT(2, car.s_prev_lv);
}

/* A good SNR can suggest DATAC16 while the peer is actually waiting
 * for a floor reply (Doppler). Keep the existing scoring in that case. */
void test_req_with_floor_return_keeps_the_loss_score(void)
{
    car.peer_ctl_deaf = CAR_DEAF_SNR;
    missed_round(2, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

void test_req_on_a_one_way_stream_keeps_the_loss_score(void)
{
    missed_round(2, false);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

/* A round that came whole still opens the way up, as before. */
void test_a_delivered_round_still_probes_up(void)
{
    car.snr_ema = car.snr_last = 9.0f;
    score(3, 1);
    TEST_ASSERT_TRUE(choose_level(&car, 10000) > 3);
}

/* The optimistic prior still gives OFDM positive goodput after two
 * misses.  Sample the other waveform before declaring OFDM dead. */
void test_two_missed_datac3_frames_try_one_psk3_frame(void)
{
    score(3, 0);
    TEST_ASSERT_EQUAL_INT(3, choose_level(&car, 10000));
    score(3, 0);
    TEST_ASSERT_FALSE(level_dead(&car, 3));
    TEST_ASSERT_EQUAL_INT(2, choose_level(&car, 10000));
    TEST_ASSERT_EQUAL_INT(1, poll_size(&car, 2, 10000));
}

/* Level 2 is DATAC4 on the narrow ladder. Two losses on DATAC3
 * do not warrant the probe meant for differential PSK3. */
void test_missed_datac3_frames_do_not_probe_datac4_at_bw500(void)
{
    car_set_bandwidth(&car, ARQ_BANDWIDTH_NARROW_HZ, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC4, lmode(&car, 2));
    score(3, 0);
    score(3, 0);
    TEST_ASSERT_EQUAL_INT(3, best_level(&car, NULL));
    TEST_ASSERT_EQUAL_INT(3, choose_level(&car, 10000));
}

/* A wide session can still connect on MFSK_N32. Its level 2
 * remains PSK3, so test the ladder, not the calling mode. */
void test_missed_datac3_frames_try_psk3_on_the_deep_wide_ladder(void)
{
    car_set_bandwidth(&car, ARQ_BANDWIDTH_TACTICAL_HZ, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_PSK3, lmode(&car, 2));
    score(3, 0);
    score(3, 0);
    TEST_ASSERT_EQUAL_INT(2, choose_level(&car, 10000));
    TEST_ASSERT_EQUAL_INT(1, poll_size(&car, 2, 10000));
}

void test_two_missed_datac1_frames_also_try_psk3(void)
{
    car.snr_ema = car.snr_last = 10.0f;
    score(4, 0);
    score(4, 0);
    TEST_ASSERT_EQUAL_INT(2, choose_level(&car, 10000));
    score(2, 0);
    TEST_ASSERT_EQUAL_INT(4, best_level(&car, NULL));
    TEST_ASSERT_EQUAL_INT(4, choose_level(&car, 10000));
}

void test_two_misses_do_not_bypass_a_recent_delivery(void)
{
    car.snr_ema = car.snr_last = 10.0f;
    score(4, 1);
    score(4, 0);
    score(4, 0);
    TEST_ASSERT_EQUAL_INT(4, choose_level(&car, 10000));
}

/* A silent reply to M may just mean its poll went unheard.  The peer
 * answered something else between those polls, so this is not a dark run. */
void test_missed_polls_across_turns_do_not_force_psk3(void)
{
    car.master = true;
    score(3, 0);
    car.silent_polls = SILENT_ROUND;
    peer_heard(&car, 10000);
    score(3, 0);
    car.silent_polls += SILENT_ROUND;
    TEST_ASSERT_FALSE(level_dark(&car));
    TEST_ASSERT_EQUAL_INT(3, choose_level(&car, 20000));
}

void test_two_misses_higher_up_do_not_skip_down_to_psk3(void)
{
    car.snr_ema = car.snr_last = 14.0f;
    score(5, 0);
    score(5, 0);
    TEST_ASSERT_EQUAL_INT(5, choose_level(&car, 10000));
}

/* On air (sBitx bench, 2026-11-25): my poll asking for an untried rung went
 * unheard, and M's REQ about the round I had answered came after my fallback.
 * The rung was never asked: untried still, not 0 of 1. */
void test_a_lost_poll_leaves_the_rung_untried(void)
{
    car.rung[5].probe_at = 7000;             /* held at the fallback (CAR_T_W) */
    car.rx_mk = 9; car.req_mk = 9; car.req_lv = 3; car.req_n = 1;   /* REQ: a round I had */
    s_settle_probe(&car, 10000, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[5].rounds);
    TEST_ASSERT_TRUE(car.rung[5].probe_at == 0);
}

/* Anything else M sends next: the probe was lost, scored as the fallback did. */
void test_a_lost_probe_is_scored_when_the_next_round_comes(void)
{
    car.rung[5].probe_at = 7000;
    s_settle_probe(&car, 10000, false);
    TEST_ASSERT_EQUAL_INT(1, car.rung[5].rounds);
    TEST_ASSERT_TRUE(fabs(car.rung[5].lost - 1.0) < 1e-9);
}

/* A start misread low at the connect (on air, a CALL at -2.6 dB on a
 * 12-17 dB link) moves up with my reading before anything is measured, and
 * never down below the connect's. */
void test_an_unmeasured_start_follows_a_higher_reading(void)
{
    car.snr_level = 1;
    car.snr_ema = car.snr_last = 15.0f;
    TEST_ASSERT_TRUE(choose_level(&car, 10000) > 1);
    car.snr_level = 4;
    car.snr_ema = car.snr_last = -5.0f;
    TEST_ASSERT_EQUAL_INT(4, choose_level(&car, 10000));
}

/* S asked for an unmeasured rung and CAR_T_W expired. The fallback
 * itself is immediate, even when S waits to score the missing round. */
static void probe_timeout(int bw, int from, int lv, int n, float db)
{
    car_set_bandwidth(&car, bw, arq_floor_mode(bw));
    car.io.keydown = no_key;
    car.snr_last = car.snr_ema = db;
    car.s_prev_lv = from;
    car.rx_level = car.poll_level = lv;
    car.poll_n = n;
    car.rx_mk = 9;
    car.deadline[CAR_T_W] = 10000;
    car_on_time(&car, 10000);
    TEST_ASSERT_EQUAL_INT(from, car.rx_level);
}

void test_a_lost_poll_does_not_cost_psk3_its_first_try(void)
{
    probe_timeout(2300, 1, 2, 1, ARQ_SNR_MIN_PSK3_DB);
    TEST_ASSERT_EQUAL_INT(0, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].probe_at == 10000);
    car.req_mk = 9; car.req_lv = 1; car.req_n = 1;
    s_answer(&car, 13000, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].probe_at == 0);
}

void test_a_req_for_the_psk3_frame_itself_scores_it_once(void)
{
    probe_timeout(2750, 1, 2, 1, -2.0f);
    car.req_mk = 10; car.req_lv = 2; car.req_n = 1;
    s_answer(&car, 13000, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].lost == 1.0);
}

void test_psk3_req_names_an_extra_frame_at_the_tail(void)
{
    probe_timeout(2300, 1, 2, 1, -2.0f);
    car.req_mk = 10; car.req_lv = 2; car.req_n = 2;
    s_answer(&car, 13000, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].lost == 2.0);
}

void test_an_empty_req_does_not_cancel_a_psk3_loss(void)
{
    probe_timeout(2300, 1, 2, 1, -2.0f);
    car.req_mk = 9; car.req_lv = 1; car.req_n = 0;
    s_answer(&car, 13000, true);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].lost == 1.0);
}

void test_an_already_measured_psk3_rung_does_not_wait(void)
{
    measure_level(&car, 2, 1, 0.0, 9000);
    probe_timeout(2300, 1, 2, 1, -2.0f);
    TEST_ASSERT_EQUAL_INT(2, car.rung[2].rounds);
}

void test_psk3_stays_charged_without_a_matching_req(void)
{
    probe_timeout(2300, 1, 2, 1, -2.0f);
    s_settle_probe(&car, 13000, false);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
    TEST_ASSERT_TRUE(car.rung[2].lost == 1.0);
}

void test_psk3_below_threshold_does_not_wait(void)
{
    probe_timeout(2300, 1, 2, 1, ARQ_SNR_MIN_PSK3_DB - 0.1f);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

void test_bw500_level_two_is_not_psk3(void)
{
    car_set_bandwidth(&car, 500, arq_floor_mode(500));
    TEST_ASSERT_NOT_EQUAL(MERCURY_MODE_PSK3, lmode(&car, 2));
    probe_timeout(500, 1, 2, 1, level_min_db(&car, 2));
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

void test_psk3_after_another_rung_keeps_the_old_score(void)
{
    probe_timeout(2300, 3, 2, 1, -2.0f);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

void test_a_longer_psk3_round_keeps_the_old_score(void)
{
    probe_timeout(2300, 1, 2, 2, -2.0f);
    TEST_ASSERT_EQUAL_INT(1, car.rung[2].rounds);
}

/* A REQ naming the held rung's round itself: settle leaves it held, and
 * s_answer's own rx_score of the REQ measures it -- once, not twice. */
void test_a_req_for_the_held_round_is_scored_by_the_req_alone(void)
{
    car.rung[5].probe_at = 7000;
    car.rx_mk = 9; car.req_mk = 10; car.req_lv = 5; car.req_n = 1;   /* a round I never had */
    s_settle_probe(&car, 10000, true);
    TEST_ASSERT_EQUAL_INT(0, car.rung[5].rounds);
    TEST_ASSERT_TRUE(car.rung[5].probe_at == 7000);
}

/* Rung 7 is 64-QAM on BW2300 and BW2750 only: a control frame naming it on a
 * BW500 session is dropped as corrupt, as one naming a level past the
 * field would be, and the same frame on BW2300 is taken (#747 review). */
void test_a_level_7_control_frame_is_dropped_on_bw500(void)
{
    msg_t m, got;
    uint8_t b[CAR_POLL_BYTES];
    memset(&m, 0, sizeof(m));
    m.type = M_POLL; m.level = 7; m.n = 1; m.gap = -1; m.snr_db = 20.0f;
    for (int o = 0; o < CAR_WIN; o++) m.need[o] = FB_UNSEEN;
    encode_ctl(&m, b);
    car_set_bandwidth(&car, 2300, MERCURY_MODE_MFSK);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &got));
    TEST_ASSERT_EQUAL_INT(7, got.level);
    car_set_bandwidth(&car, 500, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_FALSE(decode_ctl(&car, b, sizeof(b), &got));
    m.level = 6;                              /* BW500's top is still taken */
    encode_ctl(&m, b);
    TEST_ASSERT_TRUE(decode_ctl(&car, b, sizeof(b), &got));
    m.level = 1; m.h_level = 7; m.h_n = 1;   /* nor 7 in the second field */
    encode_ctl(&m, b);
    TEST_ASSERT_FALSE(decode_ctl(&car, b, sizeof(b), &got));
}

/* [arq] steady_climb.  A first try of PSK3 after one MFSK2K frame read at
 * db, whose in-frame spread was fade_db. */
static int psk3_try_after_one_mfsk2k_frame(bool on, float db, float fade_db)
{
    car_set_steady_climb(on);
    car.snr_ema = car.snr_last = db;
    score(1, 1);
    car_note_fade(&car, lmode(&car, 1), false, fade_db);
    int lv = choose_level(&car, 10000);
    car_set_steady_climb(false);
    return lv;
}
/* Off: from -3.5 dB, whatever the frame says (PSK3_CLIMB_DB). */
void test_steady_climb_off_tries_psk3_from_its_line(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(false, -4.0f, 0.3f));
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(false, -3.7f, 0.3f));
    TEST_ASSERT_EQUAL_INT(2, psk3_try_after_one_mfsk2k_frame(false, -3.3f, 0.3f));
}
/* On a frame that held steady, from -4.0 dB (PSK3_CLIMB_STEADY_DB). */
void test_steady_climb_on_tries_psk3_sooner(void)
{
    TEST_ASSERT_EQUAL_INT(2, psk3_try_after_one_mfsk2k_frame(true, -3.8f, 0.3f));
}
void test_steady_climb_on_not_past_the_steady_line(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(true, -4.2f, 0.3f));
}
void test_steady_climb_on_not_on_a_frame_that_faded(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(true, -3.8f, 1.6f));
}

/* Leaving the floor for MFSK2K: DATAC15's -7 dB as before; on a steady link
 * with the switch on, the steady line (a reading of -8.5). */
void test_steady_climb_floor_leave_line(void)
{
    car.fade_db = 0.3f;
    car.snr_moves = 2; car.snr_move = 0.2f;
    TEST_ASSERT_FALSE(link_steady(&car));
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, 1));
    car_set_steady_climb(true);
    TEST_ASSERT_TRUE(link_steady(&car));
    TEST_ASSERT_EQUAL_FLOAT(FLOOR_LEAVE_STEADY_DB, floor_leave_db(&car, 1));
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, 3));   /* an OFDM rung: as before */
    car.fade_db = 1.6f;                                                          /* a frame that faded */
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, 1));
    car_set_steady_climb(false);
}

/* Without a spread, the readings between frames: two small moves say steady,
 * a larger one does not. */
void test_steady_climb_reads_the_moves_between_frames(void)
{
    car_set_steady_climb(true);
    car.snr_moves = 1; car.snr_move = 0.2f;
    TEST_ASSERT_FALSE(link_steady(&car));
    car.snr_moves = 2;
    TEST_ASSERT_TRUE(link_steady(&car));
    car.snr_move = 0.7f;
    TEST_ASSERT_FALSE(link_steady(&car));
    car_set_steady_climb(false);
}

/* The spread is an MFSK data frame's: control and OFDM frames leave it. */
void test_steady_climb_spread_only_from_mfsk_data_frames(void)
{
    car_note_fade(&car, FREEDV_MODE_DATAC3, false, 0.3f);
    car_note_fade(&car, lmode(&car, 1), true, 0.3f);
    car_note_fade(&car, lmode(&car, 1), false, 0.0f);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, car.fade_db);
    car_note_fade(&car, lmode(&car, 1), false, 0.4f);
    TEST_ASSERT_EQUAL_FLOAT(0.4f, car.fade_db);
}

/* Off the floor to MFSK2K on a steady link (on air, IONOS WGN -3 dB: the
 * floor read -6.9 to -7.6, under DATAC15's line).  Off, as before: the floor
 * stays.  At WGN -6 dB (the floor read -9.3 to -10.6) it stays on too. */
static int after_one_steady_floor_frame(bool on, float db)
{
    car_set_steady_climb(on);
    car.snr_ema = car.snr_last = db;
    car.snr_moves = 2; car.snr_move = 0.2f;
    score(0, 1);
    car_note_fade(&car, lmode(&car, 0), false, 0.3f);
    int lv = choose_level(&car, 10000);
    car_set_steady_climb(false);
    return lv;
}
void test_steady_climb_off_keeps_the_floor_at_minus_8(void)
{
    TEST_ASSERT_EQUAL_INT(0, after_one_steady_floor_frame(false, -8.2f));
}
void test_steady_climb_on_tries_mfsk2k_from_the_floor_at_minus_8(void)
{
    TEST_ASSERT_EQUAL_INT(1, after_one_steady_floor_frame(true, -8.2f));
}
void test_steady_climb_on_not_under_the_floor_line(void)
{
    TEST_ASSERT_EQUAL_INT(0, after_one_steady_floor_frame(true, -9.3f));
}

/* Two single-frame losses followed by one delivery. The same 0.8
 * decay can leave sent one ulp lower on i386 (BW500, seed 153). */
void test_one_delivery_after_losses_earns_a_whole_frame(void)
{
    car.rung[1].lost = 1.4400000000000002;
    car.rung[1].sent = 2.44;
    TEST_ASSERT_EQUAL_INT(3, level_earned(&car, 1));
    car.rung[1].sent = 2.4400000000000004;
    TEST_ASSERT_EQUAL_INT(3, level_earned(&car, 1));
    car.rung[1].sent = 2.44 - 1e-10;
    TEST_ASSERT_EQUAL_INT(2, level_earned(&car, 1));

    car.snr_valid = false;  /* one credit per frame rather than two */
    car.rung[1].sent = 2.44;
    TEST_ASSERT_EQUAL_INT(2, level_earned(&car, 1));
    car.rung[1].sent = 2.44 - 1e-10;
    TEST_ASSERT_EQUAL_INT(1, level_earned(&car, 1));
}

/* [arq] steady_climb: an MFSK2K probe that came whole on a steady link
 * earns full rounds at once; off, it earns them as before (1 + 2 x got). */
static int earned_after_a_whole_mfsk2k_probe(bool on)
{
    car_set_steady_climb(on);
    car.snr_ema = car.snr_last = -6.0f;
    score(1, 1);
    car_note_fade(&car, lmode(&car, 1), false, 0.3f);
    int n = level_earned(&car, 1);
    car_set_steady_climb(false);
    return n;
}
void test_steady_climb_off_a_whole_probe_earns_as_before(void)
{
    TEST_ASSERT_TRUE(earned_after_a_whole_mfsk2k_probe(false) < keydown_cap(&car, 1));
}
void test_steady_climb_on_a_whole_probe_earns_full_rounds(void)
{
    TEST_ASSERT_EQUAL_INT(keydown_cap(&car, 1), earned_after_a_whole_mfsk2k_probe(true));
}

/* The steady floor line takes one steady floor frame's spread before there
 * are moves to read; a frame that faded within it, or moves that say the
 * link fades, keep DATAC15's line. */
void test_steady_climb_floor_line_on_one_steady_frame(void)
{
    car_set_steady_climb(true);
    car.fade_db = 0.3f;
    car.snr_moves = 0; car.snr_move = 0.0f;
    TEST_ASSERT_EQUAL_FLOAT(FLOOR_LEAVE_STEADY_DB, floor_leave_db(&car, 1));
    car.fade_db = 1.5f;
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, 1));
    car.fade_db = 0.3f;
    car.snr_moves = 2; car.snr_move = 0.7f;
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, 1));
    car_set_steady_climb(false);
}

/* ...and only on the 1 kHz floor's ladders, where it was measured: on a
 * deep ladder's MFSK_N32 floor nothing of steady_climb applies -- the floor
 * line, full rounds for a whole MFSK probe, PSK3 from the steady line. */
void test_steady_climb_not_on_the_deep_floor(void)
{
    car_set_bandwidth(&car, 2300, MERCURY_MODE_MFSK_N32);
    TEST_ASSERT_TRUE(lmode(&car, 0) != MERCURY_MODE_MFSK);
    int lv = 1;
    while (lv <= car.max_level && !mercury_mode_is_mfsk(lmode(&car, lv))) lv++;
    TEST_ASSERT_TRUE(lv <= car.max_level);
    int psk3 = lv + 1;
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_PSK3, lmode(&car, psk3));
    car.snr_ema = car.snr_last = level_min_db(&car, lv) + 0.5f;
    TEST_ASSERT_TRUE(level_marginal(&car, lv));
    score(lv, 1);
    car.fade_db = 0.3f;
    car.snr_moves = 2; car.snr_move = 0.2f;
    int off = level_earned(&car, lv);
    TEST_ASSERT_TRUE(off < keydown_cap(&car, lv));
    car_set_steady_climb(true);
    TEST_ASSERT_FALSE(link_steady(&car));
    TEST_ASSERT_FALSE(fade_says_steady(&car));
    TEST_ASSERT_EQUAL_FLOAT(ARQ_SNR_MIN_DATAC15_DB, floor_leave_db(&car, lv));
    TEST_ASSERT_EQUAL_INT(off, level_earned(&car, lv));
    TEST_ASSERT_EQUAL_FLOAT(PSK3_CLIMB_DB, climb_allowance(&car, lv, psk3));
    car_set_steady_climb(false);
}

/* Full rounds on a steady link are an MFSK rung's: a whole probe of a
 * marginal OFDM rung earns them as before, on or off. */
void test_steady_climb_full_rounds_not_for_a_marginal_ofdm_rung(void)
{
    int lv = 3;
    TEST_ASSERT_FALSE(mercury_mode_is_mfsk(lmode(&car, lv)));
    car.snr_ema = car.snr_last = level_min_db(&car, lv) + 0.5f;
    TEST_ASSERT_TRUE(level_marginal(&car, lv));
    score(lv, 1);
    car_note_fade(&car, lmode(&car, 1), false, 0.3f);
    car.snr_moves = 2; car.snr_move = 0.2f;
    int off = level_earned(&car, lv);
    car_set_steady_climb(true);
    TEST_ASSERT_TRUE(link_steady(&car));
    TEST_ASSERT_EQUAL_INT(off, level_earned(&car, lv));
    TEST_ASSERT_TRUE(off < keydown_cap(&car, lv));
    car_set_steady_climb(false);
}

static void ignore_keydown(void *ctx, const car_frame_t *fr, int n)
{
    (void)ctx; (void)fr; (void)n;
}

static void ask_about_round(uint64_t now, uint32_t poll_id, uint32_t h_id, int n)
{
    msg_t req = { .type = M_REQ, .poll_id = poll_id, .h_id = h_id,
                  .level = 3, .n = n, .has_data = true };
    car.io.keydown = ignore_keydown;
    s_on_ctl(&car, now, &req, ARQ_CONTROL_MODE);
    s_answer(&car, car.anc.eh + TG_MS, true);
}

static void ask_about_first_round(int n) { ask_about_round(20000, 1, 0, n); }

/* M sent data on its first keydown (id zero). Only the REQ got through. */
void test_missed_round_zero_counts_the_frames_in_the_req(void)
{
    car_start_receiver(&car, 1000, false);
    ask_about_first_round(2);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
    TEST_ASSERT_EQUAL_INT(2, car.rung[3].dead_run);
    TEST_ASSERT_EQUAL_INT(3, car.round_lv);
}

/* The same REQ after S heard round zero means the answer was lost. */
void test_heard_round_zero_is_not_charged_again(void)
{
    car_start_receiver(&car, 1000, false);
    msg_t data = { .poll_id = 0 };
    s_on_data(&car, 10000, &data, 3);
    TEST_ASSERT_EQUAL_INT(1, car.round_seen);
    rx_measure(&car, 3, 11000);
    ask_about_first_round(1);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
    TEST_ASSERT_EQUAL_INT(0, car.rung[3].dead_run);
}

/* A separate poll can identify the round even if every data frame is lost.
 * It was already charged when S answered the poll. */
void test_declared_round_zero_is_not_charged_again(void)
{
    car_start_receiver(&car, 1000, false);
    msg_t poll = { .type = M_POLL, .poll_id = 0, .h_level = 3, .h_n = 1 };
    s_on_ctl(&car, 5000, &poll, ARQ_CONTROL_MODE);
    rx_measure(&car, 3, car.anc.eh + TG_MS);
    ask_about_first_round(1);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].dead_run);
}

/* S's answers are lost and M keeps asking about the one round it sent: the
 * loss is that round's, once, and the starting rung is not dead for it. */
void test_repeated_reqs_charge_the_opening_round_once(void)
{
    car_start_receiver(&car, 1000, false);
    for (uint32_t k = 1; k <= DEAD_RUN; k++) ask_about_round(20000 * k, k, 0, 1);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].rounds);
    TEST_ASSERT_EQUAL_INT(1, car.rung[3].dead_run);
    TEST_ASSERT_FALSE(level_dead(&car, 3));
}

/* Another round lost after it is another loss. */
void test_a_second_missed_round_is_charged_too(void)
{
    car_start_receiver(&car, 1000, false);
    ask_about_round(20000, 1, 0, 1);
    ask_about_round(60000, 3, 2, 1);
    TEST_ASSERT_EQUAL_INT(2, car.rung[3].rounds);
    TEST_ASSERT_EQUAL_INT(2, car.rung[3].dead_run);
}

void test_empty_req_does_not_invent_an_opening_round(void)
{
    car_start_receiver(&car, 1000, false);
    ask_about_first_round(0);
    TEST_ASSERT_EQUAL_INT(0, car.rung[3].rounds);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_missed_round_zero_counts_the_frames_in_the_req);
    RUN_TEST(test_heard_round_zero_is_not_charged_again);
    RUN_TEST(test_declared_round_zero_is_not_charged_again);
    RUN_TEST(test_repeated_reqs_charge_the_opening_round_once);
    RUN_TEST(test_a_second_missed_round_is_charged_too);
    RUN_TEST(test_empty_req_does_not_invent_an_opening_round);
    RUN_TEST(test_a_lost_first_round_does_not_probe_up);
    RUN_TEST(test_two_missed_datac3_frames_try_one_psk3_frame);
    RUN_TEST(test_missed_datac3_frames_do_not_probe_datac4_at_bw500);
    RUN_TEST(test_missed_datac3_frames_try_psk3_on_the_deep_wide_ladder);
    RUN_TEST(test_two_missed_datac1_frames_also_try_psk3);
    RUN_TEST(test_two_misses_do_not_bypass_a_recent_delivery);
    RUN_TEST(test_missed_polls_across_turns_do_not_force_psk3);
    RUN_TEST(test_two_misses_higher_up_do_not_skip_down_to_psk3);
    RUN_TEST(test_a_delivered_round_still_probes_up);
    RUN_TEST(test_return_probe_needs_prior_data_and_three_asks);
    RUN_TEST(test_opening_return_probe_needs_one_complete_frame);
    RUN_TEST(test_a_later_write_does_not_cancel_the_opening_probe);
    RUN_TEST(test_one_unanswered_opening_probe_costs_one_slow_slot);
    RUN_TEST(test_opening_probe_skips_an_upload_already_in_progress);
    RUN_TEST(test_opening_probe_skips_buffered_compression_input);
    RUN_TEST(test_a_new_reading_keeps_the_loss_timer);
    RUN_TEST(test_opening_probe_keeps_a_silence_fallback);
    RUN_TEST(test_opening_probe_keeps_a_hard_fallback);
    RUN_TEST(test_repeated_req_scores_the_missing_round_once);
    RUN_TEST(test_req_on_an_unheard_rung_updates_fallback_not_score);
    RUN_TEST(test_req_with_floor_return_keeps_the_loss_score);
    RUN_TEST(test_req_on_a_one_way_stream_keeps_the_loss_score);
    RUN_TEST(test_a_lost_poll_leaves_the_rung_untried);
    RUN_TEST(test_a_lost_probe_is_scored_when_the_next_round_comes);
    RUN_TEST(test_a_lost_poll_does_not_cost_psk3_its_first_try);
    RUN_TEST(test_a_req_for_the_psk3_frame_itself_scores_it_once);
    RUN_TEST(test_psk3_req_names_an_extra_frame_at_the_tail);
    RUN_TEST(test_an_empty_req_does_not_cancel_a_psk3_loss);
    RUN_TEST(test_an_already_measured_psk3_rung_does_not_wait);
    RUN_TEST(test_psk3_stays_charged_without_a_matching_req);
    RUN_TEST(test_psk3_below_threshold_does_not_wait);
    RUN_TEST(test_bw500_level_two_is_not_psk3);
    RUN_TEST(test_psk3_after_another_rung_keeps_the_old_score);
    RUN_TEST(test_a_longer_psk3_round_keeps_the_old_score);
    RUN_TEST(test_a_req_for_the_held_round_is_scored_by_the_req_alone);
    RUN_TEST(test_an_unmeasured_start_follows_a_higher_reading);
    RUN_TEST(test_a_level_7_control_frame_is_dropped_on_bw500);
    RUN_TEST(test_steady_climb_off_tries_psk3_from_its_line);
    RUN_TEST(test_steady_climb_on_tries_psk3_sooner);
    RUN_TEST(test_steady_climb_on_not_past_the_steady_line);
    RUN_TEST(test_steady_climb_on_not_on_a_frame_that_faded);
    RUN_TEST(test_steady_climb_floor_leave_line);
    RUN_TEST(test_steady_climb_reads_the_moves_between_frames);
    RUN_TEST(test_steady_climb_spread_only_from_mfsk_data_frames);
    RUN_TEST(test_steady_climb_off_keeps_the_floor_at_minus_8);
    RUN_TEST(test_steady_climb_on_tries_mfsk2k_from_the_floor_at_minus_8);
    RUN_TEST(test_steady_climb_on_not_under_the_floor_line);
    RUN_TEST(test_one_delivery_after_losses_earns_a_whole_frame);
    RUN_TEST(test_steady_climb_off_a_whole_probe_earns_as_before);
    RUN_TEST(test_steady_climb_on_a_whole_probe_earns_full_rounds);
    RUN_TEST(test_steady_climb_floor_line_on_one_steady_frame);
    RUN_TEST(test_steady_climb_not_on_the_deep_floor);
    RUN_TEST(test_steady_climb_full_rounds_not_for_a_marginal_ofdm_rung);
    return UNITY_END();
}
