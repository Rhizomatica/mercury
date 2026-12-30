/* tests/sim/carousel_sim.h -- two carousel data planes on the sim's channel
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef CAROUSEL_SIM_H
#define CAROUSEL_SIM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef CAR_SIM_BYTES
#define CAR_SIM_BYTES 8192        /* each direction */
#endif
#define CAR_SIM_MSGS 64           /* a traffic script's messages (carousel_sim.c) */

typedef struct {
    size_t   a2b, b2a;            /* bytes delivered each way */
    bool     intact;              /* what was delivered is a prefix of what was sent */
    uint64_t done_ms;             /* both complete (0: not within the limit) */
    int      collisions;
    int      bad_frames;   /* keydown frames the modem would refuse (length != mode payload) */
    int      overruns;            /* keydowns the turn rules forbid: M's longer than its slot check
                                     allowed (car_overruns), S's outside a slot M's log holds */
    bool     stalled;             /* nothing left to happen, data undelivered */
    int      frames;              /* frames and patterns keyed, both ways */
    int      non_mfsk[2];         /* ...frames each station keyed on another mode than MFSK
                                     (control included; CAR_MFSK_TX) */
    int      rung7_frames;        /* frames keyed on 64-QAM, rung 7 (CAR_RUNG7) */
    int      keydowns;            /* keydowns, both stations */
    int      kd_overlaps;         /* keydowns that started while the peer was on the air */
    int      app_wait_says;       /* the application's data said what it waits for (car_on_app_data) */
    int      recv_fallbacks;      /* falls back to ok_lv as the turn passed to a station that heard
                                     nothing (fall_back_unconfirmed in m_decide_recv, #448) */
    int      floor_blind;         /* unanswered floor rounds M kept going on
                                     ("tx: no answer -- continuing", #529) */
    int      gated_probes;        /* polls naming a rung out of the running (dead or locked
                                     out) whose SNR gate the smoothed SNR is below */
    int      dark_polls;          /* the most polls above the floor in a row, by one station,
                                     with nothing of the peer heard between them */
    uint64_t slot_hold_ms;        /* the longest wait of a planned keydown of M's to be clear of
                                     the peer's slots ("tx: held ... clear of the peer's slots") */
    int      one_frame_kills;     /* rounds of one frame, none of it heard, that left their
                                     rung out of the running (#502) */
    int      over_scored;         /* rounds, their tail unheard, scored as more frames than the
                                     peer's keydown carried (#507, #516) */
    int      under_scored;        /* ...as fewer: frames lost, scored as never sent */
    int      kd_unexplained;      /* ... over a keydown of the peer that could be sensed */
    const char *failed;           /* a station failed the session (car_failed), or NULL */
    uint64_t air_ms[2];           /* each station on the air */
    uint64_t max_kd_ms[2];        /* each station's longest keydown */
    uint64_t app_gap_ms[2];       /* each station's application: the longest time between two
                                     deliveries to it, once it has had its first (NNCP gives up on a
                                     link silent for 120 s: #803) */
    uint64_t silent_ms[2];        /* each station's longest time hearing nothing of its peer, frame
                                     or pattern, to the end of the run: what the FSM's lost-peer
                                     watchdog counts (240 s ends a session) */
    int      msgs;                /* a traffic script's messages (0: a transfer) */
    uint64_t msg_delay_ms[CAR_SIM_MSGS];   /* ...each from written to delivered (UINT64_MAX: never) */
    /* What the delivered frames' estimates read: the control frames' and the
     * data frames'.  CAR_CTL_SNR_OFFSET moves the first without the second
     * (#501); NAN when no frame of that kind was delivered. */
    double   ctl_snr_db, data_snr_db;
    int      ctl_frames, data_frames;
    /* BUFFER's estimate (car_tx_inflight_unstopped): the most bytes either
     * station counted as in beyond what its peer had delivered, and how many
     * times a BREAK lowered it ahead of the poll that retires the block. */
    size_t   buffer_overclaim;
    int      buffer_break_drops;
    /* CAR_CONFIRM=1: the run goes on past done_ms until each sender has had
     * everything it sent confirmed (car_tx_inflight 0, nothing left to send),
     * as a sender's host sees it from BUFFER 0 and an application from the
     * end of the transfer.  confirm_ms: then (0: not within the limit).
     * done_polls: "done" polls the receivers keyed (rx -> done), and
     * done_heard those a sender decoded (tx polled ... n=0). */
    uint64_t confirm_ms;
    int      done_polls, done_heard;
    int      floor_continues;     /* "tx: no answer -- continuing": a sender's
                                     floor round answered by nothing it heard */
    /* Data frames keyed on each rung, both stations. */
    int      level_frames[8];     /* by rung, 0..CAR_NLEVELS-1 */
} car_sim_result_t;

/* Exploration: from the next run on, no random loss -- the frames (and
 * patterns) with these indices, counted from 0 in the order they are keyed,
 * are lost and every other one arrives.  n < 0 restores the channel model. */
void carousel_sim_force_losses(const int *frame_idx, int n);
/* Exploration: the keydowns with these indices (counted from 0 in the order
 * they are keyed, both stations) are never sensed by the peer -- a carrier
 * sense failure.  n <= 0: sensing as the model has it. */
void carousel_sim_force_unsensed(const int *keydown_idx, int n);
/* Exploration: each of these keydowns is lost whole, and a BREAK pattern
 * nobody sent reaches the station that keyed it 1.2 s after it ends -- a
 * faded round "answered" by another station or a detector false alarm.
 * n <= 0: none. */
void carousel_sim_force_spurious_break(const int *keydown_idx, int n);
/* Exploration: these frames (indices as for carousel_sim_force_losses) arrive
 * with one byte flipped, as a corrupt frame that passed its CRC would. */
void carousel_sim_force_corrupt(const int *frame_idx, int n);

/* A connected session, A sending first, B too when bidir; chan as in
 * ab_bench (clean | awgn:<per> | cliff:<snr> | nvis | fade:<snr>:<hz>), or
 * asym:<a2b>:<b2a>, step:<from>:<to>:<at_s>, stepa:<from>:<to>:<at_s>:<d> (a
 * step from A to B, the way back d dB better throughout); cliff:<snr>:<per>
 * loses that share of the frames above the cliff too. */
void carousel_sim_run(uint64_t seed, const char *chan, bool bidir, uint64_t limit_ms, car_sim_result_t *res);

/* The channel such a run uses (fresh, seeded): for bounds. */
struct sim_channel;
struct sim_channel *carousel_sim_channel(uint64_t seed, const char *chan, double *snr_out);

#endif
