/* tests/sim/sim_core.h
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Rhizomatica */
#ifndef SIM_CORE_H
#define SIM_CORE_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "sim_channel.h"
#include "sim_endpoint.h"
#include "arq_fsm.h"

typedef struct sim sim_t;

sim_t          *sim_create(const sim_channel_cfg_t *chan_cfg,
                            const char *call_a, const char *call_b);
void            sim_destroy(sim_t *s);
sim_endpoint_t *sim_a(sim_t *s);
sim_endpoint_t *sim_b(sim_t *s);

/* Inject an app event into one endpoint. */
void            sim_inject(sim_t *s, sim_endpoint_t *ep, const arq_event_t *ev);
/* After dispatch, identify the endpoint and the event behind the observation. */
typedef void (*sim_dispatch_hook_t)(sim_t *s, const arq_session_t *who, arq_event_id_t event, void *ctx);
void            sim_set_dispatch_hook(sim_t *s, sim_dispatch_hook_t hook, void *ctx);

/* Run the event loop until no channel frames in flight AND both FSM deadlines
 * are INT_MAX-idle, OR until max_ms virtual time elapses.
 * Returns virtual ms elapsed. */
uint64_t        sim_run_until_idle(sim_t *s, uint64_t max_ms);

/* Number of pending channel events (for liveness checks). */
int             sim_frames_in_flight(sim_t *s);

/* Half-duplex shared medium: two stations keyed at once destroy each other's
 * frames.  OFF by default so existing tests keep their channel semantics; turn
 * it on for anything about turn coordination, where a collision IS the bug. */
void            sim_set_half_duplex(sim_t *s, bool on);
int             sim_collisions(sim_t *s);
/* Carousel frames keyed in this mode so far, both stations (FreeDV mode or
 * MERCURY_MODE_MFSK). */
#define SIM_MODES 128
int             sim_mode_frames(sim_t *s, int mode);
/* Frames this endpoint keyed on another mode than MFSK (connect frames too). */
int             sim_non_mfsk_frames(sim_t *s, sim_endpoint_t *ep);
/* The timing context both FSMs share (session byte/frame counters). */
const void     *sim_timing(sim_t *s);

/* Carrier sense: a station hears the peer (decoder sync, what listen-before-
 * talk reads) from acq_ms after the peer keys until it unkeys, unless it is
 * keyed itself; senders also get TX_STARTED.  OFF by default. */
void            sim_set_carrier_sense(sim_t *s, bool on, uint32_t acq_ms);
/* With carrier sense on: each keydown that would be sensed goes unsensed
 * whole with probability p (MFSK: detection isn't guaranteed), its frames
 * still delivered and decoded as the channel says.  seed: the draws' own. */
void            sim_set_sense_miss(sim_t *s, double p, uint64_t seed);
/* Is this endpoint on the air right now? */
bool            sim_keyed(sim_t *s, sim_endpoint_t *ep);

/* Fade controls: change channel loss / delivered-frame SNR mid-simulation. */
void            sim_set_per(sim_t *s, double per);
void            sim_set_rx_snr(sim_t *s, float snr_db);
/* Coherent fade: cliff-model channel SNR + delivered-frame SNR together. */
void            sim_set_snr(sim_t *s, double snr_db);
/* A carrier the endpoint's decoder senses from from_ms and that never ends:
 * the "busy channel" arm of the ABORT give-up test (a third station keying,
 * or the busy detector's verdict, from the callee's point of view). */
void            sim_force_carrier(sim_t *s, int idx, uint64_t from_ms);
/* ...with its own SNR each way: dir 0 is A sending, dir 1 B. */
void            sim_set_snr_asym(sim_t *s, double snr_dir0_db, double snr_dir1_db);

/* Rayleigh fading around mean_snr_db at doppler_hz (see sim_channel_set_fading). */
void            sim_set_fading(sim_t *s, double mean_snr_db, double doppler_hz);

/* B's frames (direction 1) on this mode also lost with this probability:
 * see sim_channel_set_return_mode_per. */
void            sim_set_return_mode_per(sim_t *s, int freedv_mode, double per);
/* The same for direction dir (0: A to B, 1: B to A). */
void            sim_set_dir_mode_per(sim_t *s, int dir, int freedv_mode, double per);

/* Empirical per-mode erasure table (see sim_channel_set_mode_per) plus the
 * SNR stamped on delivered frames — models ISI-limited channels (e.g. NVIS
 * disturbed) where the SNR reads healthy while fast modes fail. */
void            sim_set_mode_per(sim_t *s, const sim_mode_per_t *table,
                                 int count, float rx_snr_db);

#endif
