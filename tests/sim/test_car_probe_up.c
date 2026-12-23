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

/* A round that came whole still opens the way up, as before. */
void test_a_delivered_round_still_probes_up(void)
{
    car.snr_ema = car.snr_last = 9.0f;
    score(3, 1);
    TEST_ASSERT_TRUE(choose_level(&car, 10000) > 3);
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
/* Off, as before: half the gate under PSK3's -3.0, whatever the frame says. */
void test_steady_climb_off_keeps_the_half_gate(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(false, -5.0f, 0.3f));
    TEST_ASSERT_EQUAL_INT(2, psk3_try_after_one_mfsk2k_frame(false, -4.0f, 0.3f));
}
/* On air (IONOS WGN -1 dB) MFSK2K's first reading was -4.6 to -5.1 dB and
 * PSK3 then decoded every frame: on a frame that held steady, the whole gate. */
void test_steady_climb_on_tries_psk3_within_the_whole_gate(void)
{
    TEST_ASSERT_EQUAL_INT(2, psk3_try_after_one_mfsk2k_frame(true, -5.0f, 0.3f));
}
void test_steady_climb_on_not_past_the_whole_gate(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(true, -6.5f, 0.3f));
}
void test_steady_climb_on_not_on_a_frame_that_faded(void)
{
    TEST_ASSERT_EQUAL_INT(1, psk3_try_after_one_mfsk2k_frame(true, -5.0f, 1.6f));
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
 * line, full rounds for a whole MFSK probe, PSK3 within the whole gate. */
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
    TEST_ASSERT_EQUAL_FLOAT(SNR_GATE_DB / 2, climb_allowance(&car, lv, psk3));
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

/* The FSK ladder (car_set_ladder; floor, MFSK2K, the 16-tone rung, PSK3, ...):
 * its climbs on a fading link and on a steady one.  On air (IONOS MPP -3 dB
 * 4243) the 16-tone rung was tried from MFSK2K at -3.0 dB in faded frames and
 * lost; at MPP 0 dB 4243 PSK3 was tried from it at ~0 dB and lost its round. */
static int fsk_climb(float db, float fade_db, int scored)
{
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK, true);
    car.snr_ema = car.snr_last = db;
    for (int lv = 1; lv <= scored; lv++) score(lv, 1);
    car_note_fade(&car, lmode(&car, scored), false, fade_db);
    return choose_level(&car, 10000);
}
void test_fsk_ladder_levels(void)
{
    static const int M[] = { MERCURY_MODE_MFSK, MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_W4, MERCURY_MODE_PSK3,
                             FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2 };
    TEST_ASSERT_FALSE(car_fsk_ladder(&car));
    TEST_ASSERT_EQUAL_INT(-1, frame_level(&car, MERCURY_MODE_MFSK_W4));   /* not on the standard one */
    TEST_ASSERT_EQUAL_INT(2, frame_level(&car, MERCURY_MODE_PSK3));
    TEST_ASSERT_EQUAL_INT(6, rx_top(&car));                               /* 64-QAM is asked for only with rung7 */
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK, true);
    TEST_ASSERT_TRUE(car_fsk_ladder(&car));
    for (int lv = 0; lv < CAR_NLEVELS; lv++) {
        TEST_ASSERT_EQUAL_INT(M[lv], lmode(&car, lv));
        TEST_ASSERT_EQUAL_INT(lv, frame_level(&car, M[lv]));
    }
    TEST_ASSERT_EQUAL_INT(-1, frame_level(&car, FREEDV_MODE_QAM64C2));
    TEST_ASSERT_EQUAL_INT(7, rx_top(&car));
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK_N32, true);              /* the deep floor's */
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_N32, lmode(&car, 0));
    TEST_ASSERT_EQUAL_INT(MERCURY_MODE_MFSK_W4, lmode(&car, 2));
    car_set_ladder(&car, 500, MERCURY_MODE_MFSK_N32, true);               /* BW500: no such rung */
    TEST_ASSERT_FALSE(car_fsk_ladder(&car));
    TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC4, lmode(&car, 2));
}
/* A session starts on the same mode either way, at its level there. */
void test_fsk_ladder_starts_on_the_same_mode(void)
{
    for (float db = -15.0f; db <= 25.0f; db += 0.5f) {
        int lv = car_bw_start_level(2300, db, false), fsk = car_bw_start_level(2300, db, true);
        TEST_ASSERT_EQUAL_INT(car_start_level(db), lv);
        TEST_ASSERT_TRUE(fsk <= 6);
        TEST_ASSERT_EQUAL_INT(lv, car_bw_start_level(500, db, true));
        if (lv < 6) TEST_ASSERT_EQUAL_INT(car_bw_level_mode(2300, lv, false), car_bw_level_mode(2300, fsk, true));
        else        TEST_ASSERT_EQUAL_INT(FREEDV_MODE_DATAC17, car_bw_level_mode(2300, fsk, true));
    }
}
void test_fsk_ladder_stays_on_mfsk2k_at_minus_3_in_a_fade(void)
{
    TEST_ASSERT_EQUAL_INT(1, fsk_climb(-3.0f, 1.8f, 1));
}
void test_fsk_ladder_tries_the_16_tone_rung_at_minus_2_in_a_fade(void)
{
    TEST_ASSERT_EQUAL_INT(2, fsk_climb(-2.0f, 1.8f, 1));
}
/* At WGN -3 dB on air it read -5.3 to -5.6 there and decoded 47 of 48. */
void test_fsk_ladder_tries_the_16_tone_rung_at_minus_7_on_a_steady_frame(void)
{
    TEST_ASSERT_EQUAL_INT(2, fsk_climb(-7.0f, 0.3f, 1));
}
void test_fsk_ladder_not_the_16_tone_rung_under_its_threshold(void)
{
    TEST_ASSERT_EQUAL_INT(1, fsk_climb(-7.5f, 0.3f, 1));
}
/* Its edge is sharp, so its gate is half the others'. */
void test_fsk_ladder_leaves_the_16_tone_rung_under_its_gate(void)
{
    TEST_ASSERT_TRUE(fsk_climb(-7.5f, 0.3f, 2) < 2);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, -7.3f, car_rung_gate_db(&car, 2));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, -9.5f, car_rung_gate_db(&car, 1));
}
/* On a steady frame, where PSK3 may be tried (-4.5 dB), straight to it. */
void test_fsk_ladder_passes_the_16_tone_rung_on_a_steady_frame(void)
{
    TEST_ASSERT_EQUAL_INT(3, fsk_climb(-4.0f, 0.3f, 1));
}
void test_fsk_ladder_stays_on_the_16_tone_rung_at_0_in_a_fade(void)
{
    TEST_ASSERT_TRUE(fsk_climb(0.0f, 1.8f, 2) < 3);
}
void test_fsk_ladder_tries_psk3_from_the_16_tone_rung_at_1_in_a_fade(void)
{
    TEST_ASSERT_EQUAL_INT(3, fsk_climb(1.0f, 1.8f, 2));
}
/* The standard ladder reads no margin from the same frame. */
void test_the_standard_ladder_has_no_fade_margin(void)
{
    car.snr_ema = car.snr_last = -4.0f;
    score(1, 1);
    car_note_fade(&car, lmode(&car, 1), false, 1.8f);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, fade_margin(&car, 2));
    TEST_ASSERT_EQUAL_INT(2, choose_level(&car, 10000));
}
/* A silence after my poll for the 16-tone rung, in a fade within its margin:
 * the frame lost, not the poll (on air, 4 more asks). */
void test_fsk_ladder_scores_a_silent_16_tone_probe_in_a_fade(void)
{
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK, true);
    car.snr_ema = car.snr_last = -1.0f;
    car_note_fade(&car, lmode(&car, 1), false, 1.8f);
    TEST_ASSERT_FALSE(level_marginal(&car, 2));
    TEST_ASSERT_TRUE(fade_unsure(&car, 2));
    TEST_ASSERT_FALSE(fade_unsure(&car, 1));       /* MFSK2K: as before */
    car_note_fade(&car, lmode(&car, 1), false, 0.3f);
    TEST_ASSERT_FALSE(fade_unsure(&car, 2));       /* a steady frame: as before */
}

/* A receiver deaf by its connect's mode (CAR_DEAF_HARD) on the FSK ladder.  On
 * air (IONOS MPP +3 dB 4243): MFSK2K 1/1, the 16-tone rung 1/1, the PSK3 probe
 * whole at ~2 dB; the PSK3 round refused, the floor to the end (877 B of
 * 1,024).  Now the 16-tone rung, which delivered. */
static int deaf_after_psk3(int delivered_top, bool master)
{
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK, true);
    car.ctl_deaf = CAR_DEAF_HARD;
    car.master = master;
    car.snr_valid = true;
    car.snr_ema = car.snr_last = 2.0f;
    memset(car.rung, 0, sizeof(car.rung));
    for (int lv = 1; lv <= 3; lv++) score(lv, lv <= delivered_top || lv == 3 ? 1 : 0);
    return deaf_rung(&car, 3);
}
void test_fsk_deaf_receiver_falls_back_to_the_mfsk_rung_that_delivered(void)
{
    TEST_ASSERT_EQUAL_INT(2, deaf_after_psk3(2, false));
    TEST_ASSERT_EQUAL_INT(0, deaf_rung_at(&car, 3));    /* PSK3 is refused, */
    TEST_ASSERT_EQUAL_INT(2, deaf_rung(&car, 2));       /* the rung itself kept */
    TEST_ASSERT_EQUAL_INT(1, deaf_after_psk3(1, false));   /* 16 tones lost: MFSK2K */
    TEST_ASSERT_EQUAL_INT(0, deaf_after_psk3(0, false));   /* none delivered: the floor */
    TEST_ASSERT_EQUAL_INT(0, deaf_after_psk3(2, true));    /* M polling for data: as before */
}
/* Deaf by lost control or by the reading, the record is the old channel's; a
 * reading under a rung's threshold rules it out too. */
void test_fsk_deaf_fallback_only_by_the_connect_and_the_reading(void)
{
    deaf_after_psk3(2, false);
    car.ctl_deaf = CAR_DEAF_LOSS;
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, 3));
    car.ctl_deaf = CAR_DEAF_HARD;
    TEST_ASSERT_EQUAL_INT(2, deaf_rung(&car, 3));
    car.snr_ema = car.snr_last = fminf(level_min_db(&car, 1), level_min_db(&car, 2)) - 0.1f;
    TEST_ASSERT_EQUAL_INT(0, deaf_rung(&car, 3));
}
/* The plain ladder is as before: the floor, MFSK2K delivering or not. */
void test_plain_ladder_deaf_receiver_goes_to_the_floor_as_before(void)
{
    deaf_after_psk3(2, false);
    car_set_ladder(&car, 2300, MERCURY_MODE_MFSK, false);
    car.rung[1].sent = 3; car.rung[1].lost = 0;
    for (int lv = 1; lv <= 2; lv++) TEST_ASSERT_EQUAL_INT(deaf_rung_at(&car, lv), deaf_rung(&car, lv));
    TEST_ASSERT_FALSE(deaf_mfsk_keeps(&car, 1));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_lost_first_round_does_not_probe_up);
    RUN_TEST(test_a_delivered_round_still_probes_up);
    RUN_TEST(test_a_lost_poll_leaves_the_rung_untried);
    RUN_TEST(test_a_lost_probe_is_scored_when_the_next_round_comes);
    RUN_TEST(test_a_req_for_the_held_round_is_scored_by_the_req_alone);
    RUN_TEST(test_an_unmeasured_start_follows_a_higher_reading);
    RUN_TEST(test_a_level_7_control_frame_is_dropped_on_bw500);
    RUN_TEST(test_steady_climb_off_keeps_the_half_gate);
    RUN_TEST(test_steady_climb_on_tries_psk3_within_the_whole_gate);
    RUN_TEST(test_steady_climb_on_not_past_the_whole_gate);
    RUN_TEST(test_steady_climb_on_not_on_a_frame_that_faded);
    RUN_TEST(test_steady_climb_floor_leave_line);
    RUN_TEST(test_steady_climb_reads_the_moves_between_frames);
    RUN_TEST(test_steady_climb_spread_only_from_mfsk_data_frames);
    RUN_TEST(test_steady_climb_off_keeps_the_floor_at_minus_8);
    RUN_TEST(test_steady_climb_on_tries_mfsk2k_from_the_floor_at_minus_8);
    RUN_TEST(test_steady_climb_on_not_under_the_floor_line);
    RUN_TEST(test_steady_climb_off_a_whole_probe_earns_as_before);
    RUN_TEST(test_steady_climb_on_a_whole_probe_earns_full_rounds);
    RUN_TEST(test_steady_climb_floor_line_on_one_steady_frame);
    RUN_TEST(test_steady_climb_not_on_the_deep_floor);
    RUN_TEST(test_steady_climb_full_rounds_not_for_a_marginal_ofdm_rung);
    RUN_TEST(test_fsk_ladder_levels);
    RUN_TEST(test_fsk_ladder_starts_on_the_same_mode);
    RUN_TEST(test_fsk_ladder_stays_on_mfsk2k_at_minus_3_in_a_fade);
    RUN_TEST(test_fsk_ladder_tries_the_16_tone_rung_at_minus_2_in_a_fade);
    RUN_TEST(test_fsk_ladder_tries_the_16_tone_rung_at_minus_7_on_a_steady_frame);
    RUN_TEST(test_fsk_ladder_leaves_the_16_tone_rung_under_its_gate);
    RUN_TEST(test_fsk_ladder_not_the_16_tone_rung_under_its_threshold);
    RUN_TEST(test_fsk_ladder_passes_the_16_tone_rung_on_a_steady_frame);
    RUN_TEST(test_fsk_ladder_stays_on_the_16_tone_rung_at_0_in_a_fade);
    RUN_TEST(test_fsk_ladder_tries_psk3_from_the_16_tone_rung_at_1_in_a_fade);
    RUN_TEST(test_the_standard_ladder_has_no_fade_margin);
    RUN_TEST(test_fsk_ladder_scores_a_silent_16_tone_probe_in_a_fade);
    RUN_TEST(test_fsk_deaf_receiver_falls_back_to_the_mfsk_rung_that_delivered);
    RUN_TEST(test_fsk_deaf_fallback_only_by_the_connect_and_the_reading);
    RUN_TEST(test_plain_ladder_deaf_receiver_goes_to_the_floor_as_before);
    return UNITY_END();
}
