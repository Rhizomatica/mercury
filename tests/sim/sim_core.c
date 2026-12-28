/* tests/sim/sim_core.c
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Rhizomatica
 *
 * Discrete-event scheduler driving two arq_session_t FSMs through a
 * deterministic lossy virtual channel. */

#include "sim_core.h"
#include "sim_clock.h"
#include "sim_translate.h"
#include "sim_channel.h"
#include "arq_fsm.h"
#include "arq_timing.h"
#include "freedv_api.h"
#include "modem_mfsk.h"   /* mercury_mode_is_mfsk */
#include "modem_psk.h"    /* mercury_mode_is_psk */

#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <assert.h>

/* ======================================================================
 * Pending event queue
 * ====================================================================== */

#define SIM_PENDING_MAX 128   /* a carousel keydown queues up to 17 frames */

typedef enum {
    SIM_PENDING_FRAME,       /* deliver a translated frame to target */
    SIM_PENDING_TX_STARTED,  /* inject ARQ_EV_TX_STARTED to target (sender) */
    SIM_PENDING_TX_COMPLETE  /* inject ARQ_EV_TX_COMPLETE to target (sender) */
} sim_pending_kind_t;

typedef struct {
    uint64_t           fire_at_ms;
    sim_endpoint_t    *target;
    sim_pending_kind_t kind;
    /* for SIM_PENDING_FRAME: */
    uint8_t            frame[1280];
    size_t             frame_len;
    float              rx_snr;
    /* The transmission that produced this frame, kept so a later overlapping
     * transmission can destroy it retroactively (see half-duplex below). */
    uint64_t           tx_start_ms;
    uint64_t           tx_end_ms;
    /* A carousel frame: its mode and the CRC seed it was sent with. */
    bool               car;
    int                mode;
    uint16_t           seed;
} sim_pending_t;

/* ======================================================================
 * sim_t
 * ====================================================================== */

struct sim {
    sim_endpoint_t  *a;
    sim_endpoint_t  *b;
    sim_channel_t   *ch;

    /* Called after every FSM dispatch (sim_set_dispatch_hook): a trace
     * recorder reads both sessions there (connect_trace.c). */
    sim_dispatch_hook_t hook;
    void            *hook_ctx;

    sim_pending_t    pending[SIM_PENDING_MAX];
    int              pending_count;

    /* The ABORT give-up test's busy channel: a carrier endpoint idx senses
     * from forced_from[idx] on, that no keydown can overwrite (0: off). */
    uint64_t         forced_from[2];

    float            rx_snr_db;  /* SNR stamped on delivered frames */
    float            rx_snr_dir_db[2];  /* ...per direction (sim_set_snr_asym), NAN: rx_snr_db */

    /* Half-duplex shared medium.  Two stations keyed at once destroy each
     * other's frames; without this the sim cannot represent a collision at
     * all, and every turn-coordination bug whose mechanism IS a collision is
     * invisible to it.  That is not hypothetical: #278 (the ISS keying
     * TURN_ACK into the peer's ACK) passed the whole sim suite unchanged both
     * before and after the fix, because both frames were delivered happily in
     * parallel.
     *
     * tx_end_ms[] is when each endpoint's last transmission stops. */
    bool             half_duplex;
    uint64_t         tx_end_ms[2];   /* [0] = a, [1] = b */
    uint64_t         tx_start_ms[2];
    int              collisions;     /* frames destroyed by overlap */
    int              mode_frames[SIM_MODES]; /* frames keyed, by mode (both ways) */
    int              non_mfsk[2];            /* ...each way, on another mode than MFSK */

    /* Carrier sense.  A real station knows the peer is on the air once a
     * decoder holds sync on its frame, which takes the preamble to arrive --
     * about acq_ms after the peer keys -- and that is what the FSM's
     * listen-before-talk reads (last_rx_sync_ms).  Without it every such
     * check is inert here and the race it leaves open (two stations deciding
     * within acq_ms of each other) cannot happen.  Off by default. */
    bool             carrier_sense;
    uint32_t         acq_ms;
    /* ...from the first frame of the keydown that is not PSK: the PSK
     * decoder finds a frame once it has ended, and reports no sync
     * (modem_psk.c), so a keydown of PSK frames only gives none, and one
     * that opens with the short control frame none until its round. */
    uint64_t         tx_sense_from[2];
    /* ...and a keydown that would be sensed may not be, from its first frame
     * to its last: MFSK can report sync while a burst is arriving, but
     * detection isn't guaranteed (on air, 2026-12-17: neither of two MFSK
     * floor frames raised sync at the callee, the first decoded).  The
     * frames are still delivered and decoded as the channel says; only the
     * sync is gone.  sim_set_sense_miss; 0: every such keydown sensed. */
    double           sense_miss;
    uint64_t         sense_miss_rng;

    arq_timing_ctx_t timing;  /* shared timing context (metrics only, not correctness) */
};

/* ======================================================================
 * Internal helpers
 * ====================================================================== */

/* sim_set_sense_miss: is this keydown's sync missed whole?  Its own
 * generator (xorshift64), so it moves nothing else's draws. */
static bool sense_missed(sim_t *s)
{
    if (s->sense_miss <= 0.0)
        return false;
    uint64_t x = s->sense_miss_rng;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    s->sense_miss_rng = x;
    return (double)(x >> 11) / 9007199254740992.0 < s->sense_miss;
}

/* Add a pending event. Asserts on queue overflow (shouldn't happen for
 * a session, but catches bugs early). */
/* The SNR a frame sent in direction dir arrives with. */
static float stamp(const sim_t *s, int dir)
{
    float d = s->rx_snr_dir_db[dir & 1];
    return isnan(d) ? s->rx_snr_db : d;
}

static void enqueue(sim_t *s, const sim_pending_t *p)
{
    assert(s->pending_count < SIM_PENDING_MAX && "pending queue overflow");
    s->pending[s->pending_count++] = *p;
}

/* Drain outframes from one endpoint, schedule TX_COMPLETE for the sender
 * and (if the channel doesn't erase the frame) a FRAME delivery for the peer. */
static void drain_outframes_from(sim_t *s, sim_endpoint_t *sender,
                                 sim_endpoint_t *peer, uint64_t now_ms)
{
    sim_outframe_t of;
    int dir = (sender == s->a) ? 0 : 1;
    bool in_burst = false;   /* the last frame left its keydown open */
    while (sim_endpoint_take_outframe(sender, &of))
    {
        /* A frame of a burst: right behind the one before, in its keydown --
         * no TX_STARTED of its own, and TX_COMPLETE only after the last, as
         * the modem plays an action's frames (read_action_frames). */
        bool cont = in_burst;
        in_burst = of.burst_remaining > 0;
        if (cont && s->tx_end_ms[dir] > now_ms)
            now_ms = s->tx_end_ms[dir];

        /* A station plays its frames one after another: one queued while it
         * is still keyed goes out when the current one ends (on air the modem
         * keyed a DISCONNECT 42 ms after the frame it was queued behind),
         * not on top of it.  Only on the half-duplex medium, the model where
         * that timing decides whether frames collide. */
        uint64_t start_ms = now_ms;
        if (s->half_duplex && s->tx_end_ms[dir] > now_ms)
            start_ms = s->tx_end_ms[dir];
        now_ms = start_ms;

        uint32_t airtime = sim_channel_airtime_ms(of.mode, of.len);
        uint64_t tx_end  = now_ms + airtime;
        if (!mercury_mode_is_mfsk(of.mode)) s->non_mfsk[dir]++;

        if (s->carrier_sense && !cont)
        {
            sim_pending_t tx_go = {
                .fire_at_ms = now_ms,
                .target     = sender,
                .kind       = SIM_PENDING_TX_STARTED,
            };
            enqueue(s, &tx_go);
        }

        uint64_t over_end = tx_end;

        /* TX_COMPLETE back to sender at TX-end time (the burst's end). */
        if (!in_burst)
        {
            sim_pending_t tx_done = {
                .fire_at_ms = over_end,
                .target     = sender,
                .kind       = SIM_PENDING_TX_COMPLETE,
            };
            enqueue(s, &tx_done);
        }

        /* Half-duplex: does this transmission overlap one already on the air?
         *
         * Both directions are checked against the PEER's transmit window, and
         * the destruction is mutual and retroactive -- the peer's frame may
         * already be queued for delivery, so it has to be withdrawn.  A real
         * half-duplex station also hears nothing while keyed, which is the
         * same outcome for the frame that arrives during its own burst. */
        bool collided = false;
        if (s->half_duplex)
        {
            uint64_t peer_tx_end = s->tx_end_ms[dir ^ 1];
            if (peer_tx_end > now_ms)
            {
                collided = true;
                /* Withdraw any of the peer's in-flight frames whose own
                 * transmission overlaps ours. */
                for (int i = 0; i < s->pending_count; i++)
                {
                    if (s->pending[i].kind != SIM_PENDING_FRAME)
                        continue;
                    if (s->pending[i].target != sender)
                        continue;   /* not addressed to us */
                    if (s->pending[i].tx_end_ms > now_ms &&
                        s->pending[i].tx_start_ms < over_end)
                    {
                        s->pending[i] = s->pending[--s->pending_count];
                        i--;
                        s->collisions++;
                    }
                }
                s->collisions++;    /* ours is destroyed too */
            }
        }
        if (!cont) {
            s->tx_start_ms[dir] = now_ms; /* the whole keydown is on the air */
            s->tx_sense_from[dir] = mercury_mode_is_psk(of.mode) || sense_missed(s) ? UINT64_MAX : now_ms;
        }
        s->tx_end_ms[dir]   = over_end;

        /* Frame delivery to peer (may be erased, or destroyed by a collision). */
        uint64_t deliver_at = 0;
        if (!collided &&
            sim_channel_schedule(s->ch, now_ms, dir, of.mode, of.len, &deliver_at))
        {
            sim_pending_t frame_ev = {
                .fire_at_ms  = deliver_at,
                .target      = peer,
                .kind        = SIM_PENDING_FRAME,
                .mode        = of.mode,
                .frame_len   = of.len,
                .rx_snr      = stamp(s, dir), /* default 12 dB; sim_set_rx_snr models fades */
                .tx_start_ms = now_ms,
                .tx_end_ms   = tx_end,
            };
            memcpy(frame_ev.frame, of.buf, of.len);
            enqueue(s, &frame_ev);
        }
    }
}

/* A carousel keydown: its bursts one after another with their gaps, one
 * TX_STARTED/TX_COMPLETE pair, each burst its own channel draw, and the same
 * half-duplex collision rules as a single frame over the whole keydown. */
static void drain_keydown_from(sim_t *s, sim_endpoint_t *sender,
                               sim_endpoint_t *peer, uint64_t now_ms)
{
    static arq_keydown_t kd;
    if (!sim_endpoint_take_keydown(sender, &kd) || kd.n < 1)
        return;
    int dir = (sender == s->a) ? 0 : 1;
    if (s->half_duplex && s->tx_end_ms[dir] > now_ms)
        now_ms = s->tx_end_ms[dir];

    uint64_t start[ARQ_KEYDOWN_FRAMES], end[ARQ_KEYDOWN_FRAMES], t = now_ms;
    uint64_t sense_from = UINT64_MAX;
    for (int i = 0; i < kd.n; i++)
    {
        if (kd.f[i].mode >= 0 && kd.f[i].mode < SIM_MODES)
            s->mode_frames[kd.f[i].mode]++;
        if (!mercury_mode_is_mfsk(kd.f[i].mode) && kd.f[i].mode != SIM_MODE_PATTERN) s->non_mfsk[dir]++;
        if (i) t += kd.f[i].gap_ms;
        start[i] = t;
        if (sense_from == UINT64_MAX && !mercury_mode_is_psk(kd.f[i].mode)) sense_from = t;
        t += sim_channel_airtime_ms(kd.f[i].mode, kd.f[i].len);
        end[i] = t;
    }
    uint64_t over_end = t;

    if (s->carrier_sense)
    {
        sim_pending_t tx_go = { .fire_at_ms = now_ms, .target = sender, .kind = SIM_PENDING_TX_STARTED };
        enqueue(s, &tx_go);
    }
    sim_pending_t tx_done = { .fire_at_ms = over_end, .target = sender, .kind = SIM_PENDING_TX_COMPLETE };
    enqueue(s, &tx_done);

    bool collided = false;
    if (s->half_duplex && s->tx_end_ms[dir ^ 1] > now_ms)
    {
        collided = true;
        for (int i = 0; i < s->pending_count; i++)
        {
            if (s->pending[i].kind != SIM_PENDING_FRAME || s->pending[i].target != sender)
                continue;
            if (s->pending[i].tx_end_ms > now_ms && s->pending[i].tx_start_ms < over_end)
            {
                s->pending[i] = s->pending[--s->pending_count];
                i--;
                s->collisions++;
            }
        }
        s->collisions++;
    }
    s->tx_start_ms[dir] = now_ms;
    s->tx_end_ms[dir]   = over_end;
    s->tx_sense_from[dir] = sense_from != UINT64_MAX && sense_missed(s) ? UINT64_MAX : sense_from;
    if (collided)
        return;

    for (int i = 0; i < kd.n; i++)
    {
        uint64_t deliver_at = 0;
        if (!sim_channel_schedule(s->ch, start[i], dir, kd.f[i].mode, kd.f[i].len, &deliver_at))
            continue;
        sim_pending_t fe = {
            .fire_at_ms  = deliver_at,
            .target      = peer,
            .kind        = SIM_PENDING_FRAME,
            .frame_len   = kd.f[i].len,
            .rx_snr      = stamp(s, dir),
            .tx_start_ms = start[i],
            .tx_end_ms   = end[i],
            .car         = true,
            .mode        = kd.f[i].mode,
            .seed        = kd.crc_seed,
        };
        memcpy(fe.frame, kd.f[i].bytes, kd.f[i].len);
        enqueue(s, &fe);
    }
}

static void drain_all_outframes(sim_t *s, uint64_t now_ms)
{
    drain_outframes_from(s, s->a, s->b, now_ms);
    drain_outframes_from(s, s->b, s->a, now_ms);
    drain_keydown_from(s, s->a, s->b, now_ms);
    drain_keydown_from(s, s->b, s->a, now_ms);
}

/* Before an endpoint handles anything: if the peer's frame has been on the
 * air for at least acq_ms (and we are not keyed ourselves, which deafens a
 * half-duplex station), a decoder holds sync on it now. */
static void sense(sim_t *s, sim_endpoint_t *ep, uint64_t now_ms)
{
    if (!s->carrier_sense)
        return;
    int me = (ep == s->a) ? 0 : 1, peer = me ^ 1;
    bool keyed = s->tx_start_ms[me] <= now_ms && now_ms < s->tx_end_ms[me];
    arq_session_t *ss = sim_endpoint_session(ep);
    /* A carrier the ABORT give-up test forces on, in its own field: a
     * keydown of the caller's overwrites tx_sense_from/tx_end_ms, and the
     * forced busy channel must survive that (#700 review). */
    bool forced = s->forced_from[me] && now_ms >= s->forced_from[me];
    bool on = forced || (!keyed && s->tx_sense_from[peer] != UINT64_MAX &&
              s->tx_sense_from[peer] + s->acq_ms <= now_ms && now_ms < s->tx_end_ms[peer]);
    if (on)
        ss->last_rx_sync_ms = now_ms;
}

/* Every dispatch goes through here, so the hook sees each step. */
static void sim_dispatch(sim_t *s, arq_session_t *sess, const arq_event_t *ev)
{
    arq_fsm_dispatch(sess, ev);
    if (s->hook)
        s->hook(s, sess, ev->id, s->hook_ctx);
}

void sim_set_dispatch_hook(sim_t *s, sim_dispatch_hook_t hook, void *ctx)
{
    s->hook = hook;
    s->hook_ctx = ctx;
}

/* Fire one pending event. */
static void fire_pending(sim_t *s, sim_pending_t *p)
{
    sim_endpoint_set_active(p->target);
    sense(s, p->target, sim_clock_now());

    if (p->kind == SIM_PENDING_TX_STARTED)
    {
        arq_event_t ev = { .id = ARQ_EV_TX_STARTED };
        sim_dispatch(s, sim_endpoint_session(p->target), &ev);
        return;
    }

    if (p->kind == SIM_PENDING_TX_COMPLETE)
    {
        arq_event_t ev = { .id = ARQ_EV_TX_COMPLETE };
        sim_dispatch(s, sim_endpoint_session(p->target), &ev);
        return;
    }

    /* A carousel frame, as Mercury's receiver hears it: the control decoder
     * takes every DATAC16 frame, the payload decoder its bound mode and
     * the MFSK CALL listener the negotiated floor during ACCEPT fallback.
     * A frame counts only with the seed the station's decoders accept. */
    if (p->car && p->mode == SIM_MODE_PATTERN)
    {
        /* A pattern carries no seed, and the modem's detector reads the
         * capture whatever the payload decoder is bound to (modem.c, the
         * "3rd consumer"); the FSM decides whether one was due. */
        arq_session_t *rs = sim_endpoint_session(p->target);
        if (!arq_fsm_expect_pattern(rs, sim_clock_now()))
            return;
        /* ...and the seed keys the patterns (mfsk_pattern_set_session): a
         * station hears only those of its own session, or with none, the
         * station-wide ones. */
        if (p->seed != sim_endpoint_crc_seed(p->target))
            return;
        arq_event_t pev = { .id = ARQ_EV_RX_PATTERN, .pattern_break = p->frame[0] != 0 };
        sim_dispatch(s, rs, &pev);
        return;
    }
    if (p->car)
    {
        arq_session_t *rs = sim_endpoint_session(p->target);
        bool control = ARQ_MODE_IS_CONTROL(p->mode);
        if (p->seed != sim_endpoint_crc_seed(p->target) || p->seed == 0)
            return;
        bool listener = !control && p->mode != rs->peer_tx_mode;
        if (listener && p->mode != arq_fsm_accept_floor(rs))
            return;
        static arq_event_t cev;
        memset(&cev, 0, sizeof(cev));
        cev.id           = ARQ_EV_RX_CAROUSEL;
        cev.rx_frame_seed = p->seed;
        cev.mode         = p->mode;
        cev.from_control = control;
        cev.rx_listener_seed = listener ? p->seed : 0;
        cev.rx_snr       = p->rx_snr;
        cev.payload_len  = p->frame_len;
        memcpy(cev.payload, p->frame, p->frame_len);
        sim_dispatch(s, rs, &cev);
        return;
    }

    /* SIM_PENDING_FRAME */
    arq_event_t ev;
    bool ok = sim_translate_frame(p->frame, p->frame_len, p->rx_snr,
                                   sim_endpoint_call(p->target), &ev);
    if (ok)
    {
        /* The mode it came on, as the modem reports it: an ACCEPT answers on
         * the CALL's carrier (call_rx_mode), so with none the callee answered
         * an MFSK CALL on DATAC16 and no session connected below it. */
        ev.mode = p->mode;
        sim_dispatch(s, sim_endpoint_session(p->target), &ev);
    }
}

/* ======================================================================
 * Public API
 * ====================================================================== */

sim_t *sim_create(const sim_channel_cfg_t *chan_cfg,
                  const char *call_a, const char *call_b)
{
    sim_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->a  = sim_endpoint_create(call_a, call_b);
    s->b  = sim_endpoint_create(call_b, call_a);
    s->ch = sim_channel_create(chan_cfg);
    if (!s->a || !s->b || !s->ch) { sim_destroy(s); return NULL; }
    s->rx_snr_db = 12.0f;
    s->rx_snr_dir_db[0] = s->rx_snr_dir_db[1] = NAN;

    arq_timing_init(&s->timing);
    /* Register shared callbacks once; they read s_active for per-call context. */
    arq_fsm_set_callbacks(sim_endpoint_callbacks());
    arq_fsm_set_timing(&s->timing);

    /* Initialise virtual clock at 1000 ms so FSMs never see 0-time deadlines. */
    sim_clock_reset(1000);
    return s;
}

void sim_destroy(sim_t *s)
{
    if (!s) return;
    sim_endpoint_destroy(s->a);
    sim_endpoint_destroy(s->b);
    sim_channel_destroy(s->ch);
    free(s);
}

sim_endpoint_t *sim_a(sim_t *s) { return s->a; }
sim_endpoint_t *sim_b(sim_t *s) { return s->b; }

int sim_frames_in_flight(sim_t *s) { return s->pending_count; }

void sim_set_half_duplex(sim_t *s, bool on) { s->half_duplex = on; }
void sim_set_carrier_sense(sim_t *s, bool on, uint32_t acq_ms)
{
    s->carrier_sense = on;
    s->acq_ms        = acq_ms;
}
int  sim_collisions(sim_t *s)               { return s->collisions; }
int  sim_mode_frames(sim_t *s, int mode)
{
    return mode >= 0 && mode < SIM_MODES ? s->mode_frames[mode] : 0;
}
int  sim_non_mfsk_frames(sim_t *s, sim_endpoint_t *ep) { return s->non_mfsk[ep == s->a ? 0 : 1]; }
bool sim_keyed(sim_t *s, sim_endpoint_t *ep)
{
    int me = (ep == s->a) ? 0 : 1;
    uint64_t now = sim_clock_now();
    return s->tx_start_ms[me] <= now && now < s->tx_end_ms[me];
}

/* Fade controls: change channel loss and delivered-frame SNR mid-simulation
 * (a real fade degrades both — surviving frames also arrive weaker). */
void sim_set_per(sim_t *s, double per)      { sim_channel_set_per(s->ch, per); }
void sim_set_rx_snr(sim_t *s, float snr_db)
{
    s->rx_snr_db = snr_db;
    s->rx_snr_dir_db[0] = s->rx_snr_dir_db[1] = NAN;
}

/* Coherent SNR change: enables the channel's mode-aware cliff model AND
 * stamps the same SNR on delivered frames, so the FSM's SNR feedback agrees
 * with the channel physics (as on real HF). */
void sim_set_snr(sim_t *s, double snr_db)
{
    sim_channel_set_snr(s->ch, snr_db);
    s->rx_snr_db = (float)snr_db;
    s->rx_snr_dir_db[0] = s->rx_snr_dir_db[1] = NAN;
}

/* Each keydown that would be sensed goes unsensed whole with probability p,
 * on its own draws from seed (sense_missed). */
void sim_set_sense_miss(sim_t *s, double p, uint64_t seed)
{
    s->sense_miss = p;
    s->sense_miss_rng = seed ? seed : 0x9E3779B97F4A7C15ull;
}

/* A carrier the endpoint's decoder senses from from_ms and that never ends:
 * the "busy channel" arm of the ABORT give-up test. */
void sim_force_carrier(sim_t *s, int idx, uint64_t from_ms)
{
    s->forced_from[idx] = from_ms;
}

/* The same with its own SNR each way: dir 0 is A sending (A's CALLs, the
 * forward path), dir 1 B sending. */
void sim_set_snr_asym(sim_t *s, double snr_dir0_db, double snr_dir1_db)
{
    sim_channel_set_snr_asym(s->ch, snr_dir0_db, snr_dir1_db);
    s->rx_snr_db = (float)(snr_dir0_db < snr_dir1_db ? snr_dir0_db : snr_dir1_db);
    s->rx_snr_dir_db[0] = (float)snr_dir0_db;
    s->rx_snr_dir_db[1] = (float)snr_dir1_db;
}

void sim_set_fading(sim_t *s, double mean_snr_db, double doppler_hz)
{
    sim_channel_set_fading(s->ch, mean_snr_db, doppler_hz);
    s->rx_snr_db = (float)mean_snr_db;   /* stamped on frames: the mean */
    s->rx_snr_dir_db[0] = s->rx_snr_dir_db[1] = NAN;
}

void sim_set_return_mode_per(sim_t *s, int freedv_mode, double per)
{
    sim_channel_set_return_mode_per(s->ch, freedv_mode, per);
}

void sim_set_dir_mode_per(sim_t *s, int dir, int freedv_mode, double per)
{
    sim_channel_set_dir_mode_per(s->ch, dir, freedv_mode, per);
}

void sim_set_mode_per(sim_t *s, const sim_mode_per_t *table, int count,
                      float rx_snr_db)
{
    sim_channel_set_mode_per(s->ch, table, count);
    s->rx_snr_db = rx_snr_db;
    s->rx_snr_dir_db[0] = s->rx_snr_dir_db[1] = NAN;
}

void sim_inject(sim_t *s, sim_endpoint_t *ep, const arq_event_t *ev)
{
    sim_endpoint_set_active(ep);
    sense(s, ep, sim_clock_now());
    sim_dispatch(s, sim_endpoint_session(ep), ev);
    drain_all_outframes(s, sim_clock_now());
}

uint64_t sim_run_until_idle(sim_t *s, uint64_t max_ms)
{
    uint64_t start = sim_clock_now();

    for (;;)
    {
        uint64_t now = sim_clock_now();

        /* Drain any outframes generated by prior dispatches. */
        drain_all_outframes(s, now);

        /* Compute timeouts for both FSMs. */
        int ta = arq_fsm_timeout_ms(sim_endpoint_session(s->a), now);
        int tb = arq_fsm_timeout_ms(sim_endpoint_session(s->b), now);

        /* Idle: no pending events, no scheduled deadlines. */
        if (s->pending_count == 0 && ta == INT_MAX && tb == INT_MAX)
            break;

        /* Find the earliest next event among pending entries and FSM deadlines. */
        uint64_t next = UINT64_MAX;
        for (int i = 0; i < s->pending_count; i++)
            if (s->pending[i].fire_at_ms < next)
                next = s->pending[i].fire_at_ms;

        if (ta != INT_MAX) {
            uint64_t da = now + (uint64_t)ta;
            if (da < next) next = da;
        }
        if (tb != INT_MAX) {
            uint64_t db = now + (uint64_t)tb;
            if (db < next) next = db;
        }

        /* Enforce max_ms cap. */
        if (next == UINT64_MAX || next > start + max_ms) {
            sim_clock_set(start + max_ms);
            break;
        }

        sim_clock_set(next);
        now = sim_clock_now();

        /* Fire FSM deadline(s) at this time — process A first, then B. */
        int ta2 = arq_fsm_timeout_ms(sim_endpoint_session(s->a), now);
        if (ta2 != INT_MAX && ta2 <= 0)
        {
            arq_session_t *sa = sim_endpoint_session(s->a);
            sa->deadline_ms = UINT64_MAX;
            arq_event_t tev = { .id = sa->deadline_event };
            sim_endpoint_set_active(s->a);
            sense(s, s->a, now);
            sim_dispatch(s, sa, &tev);
            drain_all_outframes(s, now);
        }

        int tb2 = arq_fsm_timeout_ms(sim_endpoint_session(s->b), now);
        if (tb2 != INT_MAX && tb2 <= 0)
        {
            arq_session_t *sb = sim_endpoint_session(s->b);
            sb->deadline_ms = UINT64_MAX;
            arq_event_t tev = { .id = sb->deadline_event };
            sim_endpoint_set_active(s->b);
            sense(s, s->b, now);
            sim_dispatch(s, sb, &tev);
            drain_all_outframes(s, now);
        }

        /* Fire all pending events whose time has arrived. */
        int i = 0;
        while (i < s->pending_count)
        {
            if (s->pending[i].fire_at_ms <= now)
            {
                sim_pending_t p = s->pending[i];
                /* Remove by swap with last. */
                s->pending[i] = s->pending[--s->pending_count];
                fire_pending(s, &p);
                drain_all_outframes(s, now);
                /* Restart scan since new entries may have been added. */
                i = 0;
            }
            else
            {
                i++;
            }
        }
    }

    return sim_clock_now() - start;
}

const void *sim_timing(sim_t *s) { return &s->timing; }
