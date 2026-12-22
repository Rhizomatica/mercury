/* tests/sim/carousel_sim.c -- two carousel data planes (datalink_arq/carousel.c)
 * on the sim's channel; carousel_bench and test_carousel run it.
 *
 * Two carousel instances, each with what Mercury's runtime gives it: a
 * half-duplex medium, a control decoder that hears every DATAC16 frame and one
 * payload decoder that hears only the mode it is bound to, and carrier sense
 * (a decoder in sync from CS_ACQ_MS after the peer keys until CS_ACQ_MS after
 * its last frame ends).  Channel, airtime and guards are the sim's
 * (sim_channel.c and the ARQ mode table), as in ab_bench with SIM_CS=400.
 *
 * The session is connected when the run starts, as in ab_bench (the connect is
 * not measured): the callee's ACCEPT was the first poll.
 *
 *   CAR_TRACE=1  print every keydown
 *   CAR_MAX_LEVEL=n  cap the top rung at n
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "carousel_sim.h"
#include "modem_mfsk.h"            /* MERCURY_MODE_MFSK */
#include "modem_psk.h"             /* MERCURY_MODE_PSK3 */
#include "sim_channel.h"
#include "carousel.h"
#include "arq_protocol.h"
#include "freedv_api.h"

#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEAD_MS         110       /* tx delay + head silence (as carousel.c) */
#define TAIL_MS         200
#ifndef MFSK_CS_EXTRA_MS
#define MFSK_CS_EXTRA_MS 1000
#endif
#ifndef CS_ACQ_MS
#define CS_ACQ_MS       400       /* carrier sense: sync this long after keying */
#endif

/* ---- events ---------------------------------------------------------------- */
enum { EV_ARRIVE, EV_TXEND };
typedef struct {
    uint64_t t;
    int      type, st;             /* st = station the event is for */
    int      mode;
    size_t   len;
    uint8_t *bytes;
    uint64_t f_start, f_end;       /* EV_ARRIVE: the frame's air interval */
    bool     injected;             /* an explorer's spurious pattern: never a collision */
    bool     div;                  /* CAR_DIV: already delayed through the extra receiver */
} event_t;

#define MAXEV 4096
static event_t evq[MAXEV];
static int     nev;

static void push(event_t e)
{
    if (nev >= MAXEV) { fprintf(stderr, "event queue full\n"); exit(3); }
    evq[nev++] = e;
}
static int pop(event_t *e)
{
    if (!nev) return 0;
    int b = 0;
    for (int i = 1; i < nev; i++) if (evq[i].t < evq[b].t) b = i;
    *e = evq[b];
    evq[b] = evq[--nev];
    return 1;
}
static uint64_t next_event_time(void)
{
    uint64_t t = UINT64_MAX;
    for (int i = 0; i < nev; i++) if (evq[i].t < t) t = evq[i].t;
    return t;
}

/* CAR_DIV (below, at delivery): the extra receiver's delay and the error of
 * the age the modem reports for its frames. */
static bool      div_on;
static long long div_delay_ms, div_err_ms;
/* The age the modem reports: 0 on the main path (the sim delivers a frame as
 * it ends); through the extra receiver, the true age less the error. */
static uint32_t div_age(const event_t *e, uint64_t now)
{
    if (!e->div) return 0;
    long long a = (long long)(now - e->f_end) - div_err_ms;
    return a > 0 ? (uint32_t)a : 0;
}

/* ---- stations ------------------------------------------------------------- */
typedef struct {
    int      id;
    car_t    car;
    uint8_t  tx[CAR_SIM_BYTES];  size_t tx_len, tx_read;
    uint8_t  rx[CAR_SIM_BYTES + 64]; size_t rx_len;
    int      rx_mode;              /* the payload decoder's binding */
    uint64_t bound_at;             /* ...since */
    uint64_t tx_start, tx_end;     /* current/last keydown */
    /* The frames of that keydown, for CAR_CS_DECODABLE: a decoder syncs on a
     * frame only from its preamble, so only one it was bound to by then. */
    struct { uint64_t start; int mode; bool sync; } kd[CAR_KEYDOWN_MAX];
    int      kd_n;
    int      kd_no;               /* this keydown's index, for carousel_sim_force_unsensed */
    bool     turn_mine;           /* the last trace line was "turn: mine" (recv_fallbacks) */
    /* The last "rx round" line, for gated_probes: its smoothed SNR, and the
     * rungs it marked not allowed ('x'). */
    bool     round_snr_ok;
    float    round_snr;
    char     round_gp[160];
    /* CAR_NAV: the keydown's header pattern, heard by the peer or not, and
     * when the peer's detector reports it. */
    bool     nav_ok, nav_sent;
    uint64_t nav_from;
    uint64_t air_ms;               /* on the air, all keydowns */
    uint64_t max_kd_ms;   /* longest keydown, PTT on to off */
    uint64_t heard_at, silent_ms;  /* the peer last heard (frame or pattern); the longest gap */
    uint64_t app_last_ms, app_gap_ms;   /* the last delivery to the application; the longest gap between two */
    uint64_t poll_at;              /* my last poll above the floor (dark_polls) */
    int      dark_run;             /* ...polls in a row above it, nothing of the peer heard between */
} station_t;

static station_t S[2];
static sim_channel_t *ch;
static int collisions;
/* BUFFER's estimate (car_tx_inflight_unstopped) against what the peer really
 * has: the most bytes it ever counted as in beyond those delivered, and how
 * often a BREAK took bytes off it ahead of their poll. */
static size_t buffer_overclaim;
static int    buffer_break_drops;
static size_t buffer_unstopped_last[2];
static const int *spurious_idx;
static int spurious_n;
void carousel_sim_force_spurious_break(const int *kd_idx, int n) { spurious_idx = kd_idx; spurious_n = n; }
static const int *corrupt_idx;
static int corrupt_n;
void carousel_sim_force_corrupt(const int *frame_idx, int n) { corrupt_idx = frame_idx; corrupt_n = n; }
/* carousel_sim_force_losses: an explorer's choice of lost frames. */
static const int *force_idx;
static int force_n = -1;
static int frame_no;
static const int *unsensed_idx;
static int unsensed_n;
static int keydown_no;
static int kd_overlaps, kd_unexplained;
static int non_mfsk[2];   /* frames each station keyed on another mode than MFSK */
static int rung7_frames;  /* frames keyed on 64-QAM, rung 7 */
void carousel_sim_force_unsensed(const int *kd_idx, int n) { unsensed_idx = kd_idx; unsensed_n = n; }
static bool unsensed(int kd)
{
    for (int i = 0; i < unsensed_n; i++)
        if (unsensed_idx[i] == kd) return true;
    return false;
}
void carousel_sim_force_losses(const int *frame_idx, int n) { force_idx = frame_idx; force_n = n; }
/* Is this frame delivered?  The channel model's answer, or the explorer's. */
static bool spurious_kd(int kd)
{
    for (int i = 0; i < spurious_n; i++)
        if (spurious_idx[i] == kd) return true;
    return false;
}
static bool deliver(uint64_t t, int dir, int mode, uint64_t *d)
{
    int k = frame_no++;
    if (spurious_kd(S[dir].kd_no)) return false;   /* faded: a foreign BREAK answers it */
    if (force_n < 0) return sim_channel_schedule(ch, t, dir, mode, 0, d);
    for (int i = 0; i < force_n; i++)
        if (force_idx[i] == k) return false;
    *d = t + sim_channel_airtime_ms(mode, 0);
    return true;
}
static int bad_frames;
static int slot_breaches;              /* S's keydowns outside the slot M's log holds */
static uint64_t now_ms;
static bool trace;
static double snr_now = 12.0;          /* the SNR stamped on delivered frames */
static bool cs_decodable;              /* CAR_CS_DECODABLE: carrier sense needs a decodable frame */
/* CAR_NOISE=from_ms:len_ms[:kind]: the caller's carrier sense reads busy all
 * that while, peer or not, by that sign: pre (default) a caught preamble --
 * QRM that keeps looking like the start of a frame (on air, N3JXB
 * 2026-11-16: 116 s held, then link lost) -- nav a NAV header, sync a
 * decoder in sync, busy the energy detector: another station on the air. */
static uint64_t noise_from, noise_len;
static int noise_kind = CAR_KEYED_PREAMBLE;
static int nav_mode;                   /* CAR_NAV: 0 off, 1 modelled header, 2 always heard */
static uint32_t nav_air;               /* CAR_NAV_AIR: the header's lead, header + gap */
static bool fsk;                       /* CAR_FSK_LADDER */
static float sim_fade_db;
/* CAR_SNR_BIAS: the estimate as the bench read it at 10 %: DATAC15, DATAC4 and
 * DATAC16 frames about 3.5 dB below DATAC3 and DATAC1 on the same link. */
static bool snr_biased;
static bool asym;                                      /* an asym:A:B channel */
/* CAR_TXEND_LATE_MS: a station learns its keydown has ended this long after
 * its audio left the air -- as Mercury does, at TX_COMPLETE, once the sound
 * card has played out its buffer (on air, KG9NI: ~0.25 s).  Its peer, which
 * dates the end from its decode, sees it on time. */
static uint64_t txend_late_ms;
static double snr_dir[2];                              /* its SNR, by sender */
/* Never exactly 0.0: car_on_frame takes that for "no estimate", which a
 * decoded frame always has -- at 0 dB (cliff:0, fade:0) the sim ran with no
 * SNR at all.  The control mode's offset is the channel's: this asks the
 * channel what such a frame reads. */
static double frame_snr(const station_t *rx, uint64_t f_start, int mode)
{
    double snr = sim_channel_mode_snr_db(ch, f_start, rx->id ^ 1, mode,
                                         asym ? snr_dir[rx->id ^ 1] : snr_now);
    return snr == 0.0 ? 0.001 : snr;
}
/* CAR_SNR_OFFSET=<dB>: every estimate reads that much off, as a receiver
 * whose estimate reads low (on air estacao2 read 5-7 dB on every mode where
 * DATAC17, rated 7 dB, delivered all its frames).  The control mode's offset
 * (CAR_CTL_SNR_OFFSET) is the channel's, applied where the channel judges and
 * reports its frames. */
static double snr_offset;
static double snr_bias(int mode)
{
    double b = snr_offset;
    if (snr_biased && (mode == FREEDV_MODE_DATAC15 || mode == FREEDV_MODE_DATAC4 || mode == ARQ_CONTROL_MODE))
        b -= 3.5;
    return b;
}
static double step_from, step_to, step_at_s = -1.0;   /* a step:A:B:T channel */
static bool ctl_step;                                  /* ctlloss:A:B:P:T: the step ends the loss */
static double step_back = NAN;                         /* stepa: the way back, this much better */

/* What the delivered frames' estimates read: the control frames' and the
 * data frames', so a run can say how far apart the two read (#501's knob). */
static double ctl_snr_sum, data_snr_sum;
static int ctl_snr_n, data_snr_n;
static void note_snr(int mode, double snr)
{
    if (ARQ_MODE_IS_CONTROL(mode)) { ctl_snr_sum += snr; ctl_snr_n++; }
    else                          { data_snr_sum += snr; data_snr_n++; }
}

/* The detector reports a pattern this long after it ends (0.23-0.24 s on air,
 * Pi 4); a poll, by contrast, is decoded as it ends. */
/* CAR_TRACE_OVERLAP: one line per keydown that starts while the peer is on
 * the air -- why it was not sensed. */
static void overlap_diag(const station_t *s, const station_t *peer, const char *what)
{
    if (!getenv("CAR_TRACE_OVERLAP")) return;
    int sync = 0, ctl = 0;
    for (int i = 0; i < peer->kd_n; i++) {
        if (peer->kd[i].sync) sync++;
        if (ARQ_MODE_IS_CONTROL(peer->kd[i].mode)) ctl++;
    }
    printf("OVERLAP t=%.1f %c keys %s %.1f s into %c's keydown (%.1f s long, %d frames, %d ctl, %d syncable)"
           " peer_nav=%s nav_from=%+.1f listener rx_mode=%d bound=%+.1f snr=%.1f\n",
           now_ms / 1000.0, 'A' + s->id, what, (now_ms - peer->tx_start) / 1000.0, 'A' + peer->id,
           (peer->tx_end - peer->tx_start) / 1000.0, peer->kd_n, ctl, sync,
           peer->nav_ok ? "heard" : peer->nav_sent ? "missed" : "none",
           peer->nav_sent ? ((double)peer->nav_from - (double)now_ms) / 1000.0 : 0.0,
           s->rx_mode, ((double)s->bound_at - (double)peer->tx_start) / 1000.0, frame_snr(s, now_ms, ARQ_CONTROL_MODE));
}

#ifndef SIM_PATTERN_DETECT_MS
#define SIM_PATTERN_DETECT_MS 240
#endif
/* The turn rules from outside (docs/CAROUSEL-TURNS.md): the callee is on the
 * air only inside a slot the caller's log still holds -- start and end, as
 * the keydown really is.  The caller keys clear of every such slot, so this
 * is NoOverlap whatever the channel lets either end hear.  Station 0 is the
 * caller. */
static void check_slot(const station_t *s)
{
    if (s->id == 0) return;
    if (!car_slot_reserved(&S[0].car, s->tx_start, s->tx_end)) {
        slot_breaches++;
        if (trace) printf("%9.1f B OUT OF SLOT: %.1f-%.1f\n", now_ms / 1000.0,
                          s->tx_start / 1000.0, s->tx_end / 1000.0);
    }
}

static int mode_keyed[CAR_NLEVELS];   /* data frames keyed, by rung (car_sim_result_t.level_frames) */

static void io_keydown(void *ctx, const car_frame_t *fr, int n)
{
    station_t *s = ctx, *peer = &S[s->id ^ 1];
    /* CAR_NAV: the keydown opens with a header pattern, heard (or not) as a
     * pattern is, after which the peer counts as keyed until the keydown ends. */
    bool nav = nav_mode && car_wants_nav(&s->car);
    uint64_t t = now_ms + HEAD_MS + (nav ? nav_air : 0);
    s->nav_ok = false;
    s->nav_sent = nav;
    if (nav) {
        uint64_t th = now_ms + HEAD_MS, d;
        uint64_t hair = sim_channel_airtime_ms(SIM_MODE_PATTERN, 0);
        bool peer_keyed_then = peer->tx_end > th && peer->tx_start < th + hair;
        s->nav_ok = !peer_keyed_then &&
                    (nav_mode == 2 || sim_channel_schedule(ch, th, s->id, SIM_MODE_PATTERN, 0, &d));
        s->nav_from = th + hair + SIM_PATTERN_DETECT_MS;
    }
    if (peer->tx_end > now_ms) {                  /* keyed while the peer is on the air */
        kd_overlaps++;
        if (!unsensed(peer->kd_no)) kd_unexplained++;
        overlap_diag(s, peer, n && ARQ_MODE_IS_CONTROL(fr[0].mode) ? "ctl" : "data");
    }
    s->tx_start = now_ms;
    s->kd_n = 0;
    s->kd_no = keydown_no++;
    if (trace) printf("%9.1f %c keys:", now_ms / 1000.0, 'A' + s->id);
    for (int i = 0; i < n; i++) {
        /* The modem refuses a frame that does not fill its mode (modem.c,
         * send_modulated_keydown): a keydown with one never goes out. */
        const arq_mode_timing_t *tm = arq_protocol_mode_timing(fr[i].mode);
        if (tm && fr[i].len != (size_t)tm->payload_bytes) {
            bad_frames++;
            if (trace) printf("%9.1f %c BAD FRAME %d: %zu bytes for mode %d\n", now_ms / 1000.0,
                              'A' + s->id, i, (size_t)fr[i].len, fr[i].mode);
        }
        if (i) t += fr[i].gap_ms;
        if (!mercury_mode_is_mfsk(fr[i].mode)) non_mfsk[s->id]++;
        for (int lv = 0; lv < CAR_NLEVELS; lv++)
            if (!ARQ_MODE_IS_CONTROL(fr[i].mode) && car_session_level_mode(&s->car, lv) == fr[i].mode) {
                mode_keyed[lv]++;
                break;
            }
        if (fr[i].mode == FREEDV_MODE_QAM64C2 || fr[i].mode == FREEDV_MODE_QAM64C2W) rung7_frames++;
        uint64_t air = sim_channel_airtime_ms(fr[i].mode, 0), d;
        if (trace) {
            static const char *K[] = { "poll", "handover", "status", "?" };
            if (ARQ_MODE_IS_CONTROL(fr[i].mode)) printf(" %s", K[fr[i].bytes[0] >> 6]);
            else printf(" data(%d)", fr[i].mode);
        }
        /* A decoder syncs on what it could decode above its cliff, even when
         * this frame is then lost (see io_peer_keyed). */
        s->kd[s->kd_n].start = t; s->kd[s->kd_n].mode = fr[i].mode;
        s->kd[s->kd_n].sync = sim_channel_syncable(ch, t, s->id, fr[i].mode);
        s->kd_n++;
        if (deliver(t, s->id, fr[i].mode, &d)) {
            uint8_t *b = malloc(fr[i].len);
            memcpy(b, fr[i].bytes, fr[i].len);
            /* An explorer's corrupt frame that passed its CRC: one byte flipped. */
            for (int j = 0; j < corrupt_n; j++)
                if (corrupt_idx[j] == frame_no - 1) {
                    /* CAR_CORRUPT_POS: which byte (default the middle) */
                    const char *ps = getenv("CAR_CORRUPT_POS");
                    size_t pos = ps ? (size_t)atoi(ps) % fr[i].len : fr[i].len / 2;
                    b[pos] ^= 0x5A;
                }
            event_t e = { .t = t + air, .type = EV_ARRIVE, .st = peer->id, .mode = fr[i].mode,
                          .len = fr[i].len, .bytes = b, .f_start = t, .f_end = t + air };
            push(e);
        }
        t += air;
    }
    s->tx_end = t + TAIL_MS;
    s->air_ms += s->tx_end - s->tx_start;
    if (s->tx_end - s->tx_start > s->max_kd_ms) s->max_kd_ms = s->tx_end - s->tx_start;
    if (trace) printf("  until %.1f\n", s->tx_end / 1000.0);
    check_slot(s);
    event_t e = { .t = s->tx_end + txend_late_ms, .type = EV_TXEND, .st = s->id };
    push(e);
}

static void io_bind_rx(void *ctx, int mode)
{
    station_t *s = ctx;
    if (mode != s->rx_mode) { s->rx_mode = mode; s->bound_at = now_ms; }
}
static int recv_fallbacks;
static int floor_blind;
static int app_wait_says;              /* "tx: my application's data waits for" lines */
static int gated_probes;
static int dark_polls;
static uint64_t slot_hold_ms;            /* the longest "held N ms, clear of the peer's slots" */
static int one_frame_kills;
static int over_scored;
static int under_scored;
/* Did the last "rx round" line mark rung lv not allowed?  Its gp list reads
 * " 0:5/0.83 2:4/0.87 3:0/0.00x". */
static bool round_marked_out(const station_t *s, int lv)
{
    char key[16];
    snprintf(key, sizeof key, " %d:", lv);
    const char *p = strstr(s->round_gp, key);
    if (!p) return false;
    p += strlen(key);
    while (*p && *p != ' ') p++;
    return p[-1] == 'x';
}
static int done_polls, done_heard, floor_continues;
static void io_trace(void *ctx, const char *line)
{
    station_t *s = ctx;
    if (!strcmp(line, "rx -> done")) done_polls++;
    if (!strncmp(line, "tx polled lv=", 13) && strstr(line, " n=0 ")) done_heard++;
    if (!strncmp(line, "tx: no answer -- continuing (", 29)) floor_continues++;
    /* the fall-back to ok_lv taken as the turn passes (m_decide_recv, #448) is
     * traced right after "turn: mine"; m_decide_send's is not */
    if (s->turn_mine && !strncmp(line, "tx: no answer on lv=", 20) && strstr(line, "back to")) recv_fallbacks++;
    if (!strncmp(line, "tx: no answer -- continuing", 27)) floor_blind++;   /* #529 */
    /* A poll naming a rung the last round left out and the SNR gates: a
     * re-probe the SNR forbids (on air 2026-11-05: DATAC3 at -4.2 dB). */
    if (!strncmp(line, "rx round lv=", 12)) {
        const char *p = strstr(line, " snr=");
        const char *g = strstr(line, "gp[lv:B/s/deliv]");
        s->round_snr_ok = p && g;
        if (s->round_snr_ok) {
            char *end;
            s->round_snr = strtof(p + 5, &end);
            s->round_snr_ok = *end != '?';
            snprintf(s->round_gp, sizeof s->round_gp, "%s", g + 16);
        }
        /* one frame, none heard: one loss, and no rung has a dead verdict at
         * one loss outside the dark rule */
        if (g && strstr(line, " seen=0/1 ")) {
            snprintf(s->round_gp, sizeof s->round_gp, "%s", g + 16);
            if (round_marked_out(s, atoi(line + 12))) one_frame_kills++;
        }
    } else if (!strncmp(line, "rx: the round's tail unheard -- scored as ", 42)) {
        /* ...as more frames than the peer's keydown carried: frames never
         * sent, scored as lost (#507: the size of a poll before a "done";
         * #516: a round shorter than asked) -- or fewer: lost ones unscored */
        const station_t *p = &S[s->id ^ 1];
        int data = 0;
        for (int i = 0; i < p->kd_n; i++)
            if (!ARQ_MODE_IS_CONTROL(p->kd[i].mode) && p->kd[i].mode != SIM_MODE_PATTERN) data++;
        if (atoi(line + 42) > data) over_scored++;
        if (atoi(line + 42) < data) under_scored++;
    } else if (!strncmp(line, "rx -> poll lv=", 14) && s->round_snr_ok) {
        int lv = atoi(line + 14);
        if (lv > 0 && round_marked_out(s, lv) && s->round_snr < car_rung_gate_db(&s->car, lv)) gated_probes++;
    }
    /* Polls above the floor in a row with nothing of the peer heard between
     * them, the asks again included: on air (NW8L, IONOS MPP +5 -> -5 dB)
     * seven, DATAC3 and DATAC4, before the watchdog ended the session. */
    int plv = !strncmp(line, "rx -> poll lv=", 14) ? atoi(line + 14)
            : !strncmp(line, "rx round lv=", 12) && strstr(line, "unheard: asking again") ? atoi(line + 12) : 0;
    if (plv > 0) {
        s->dark_run = s->poll_at && s->heard_at < s->poll_at ? s->dark_run + 1 : 1;
        s->poll_at = now_ms;
        if (s->dark_run > dark_polls) dark_polls = s->dark_run;
    }
    static const char held[] = "tx: held ";
    if (!strncmp(line, held, sizeof held - 1) && strstr(line, "clear of the peer's slots")) {
        uint64_t ms = strtoull(line + sizeof held - 1, NULL, 10);
        if (ms > slot_hold_ms) slot_hold_ms = ms;
    }
    static const char said[] = "tx: my application's data waits for ";
    if (!strncmp(line, said, sizeof said - 1)) app_wait_says++;
    s->turn_mine = !strncmp(line, "turn: mine", 10);
    if (trace) printf("%9.1f %c   %s\n", now_ms / 1000.0, 'A' + ((station_t *)ctx)->id, line);
}

/* A pattern: 0.64 s on the air, detected ~10 dB below DATAC16. */
static void io_pattern(void *ctx, int kind)
{
    station_t *s = ctx, *peer = &S[s->id ^ 1];
    uint64_t t = now_ms + HEAD_MS, d;
    uint64_t air = sim_channel_airtime_ms(SIM_MODE_PATTERN, 0);
    if (peer->tx_end > now_ms) {                  /* keyed while the peer is on the air */
        kd_overlaps++;
        if (!unsensed(peer->kd_no)) kd_unexplained++;
        overlap_diag(s, peer, "pattern");
    }
    s->tx_start = now_ms;
    s->kd_n = 0;
    s->nav_ok = false; s->nav_sent = false;
    s->kd_no = keydown_no++;
    if (trace) printf("%9.1f %c keys: pattern %s\n", now_ms / 1000.0, 'A' + s->id, kind ? "BREAK" : "ACK");
    if (deliver(t, s->id, SIM_MODE_PATTERN, &d)) {
        s->kd[0].start = t; s->kd[0].mode = SIM_MODE_PATTERN; s->kd[0].sync = true;
        s->kd_n = 1;
        event_t e = { .t = t + air + SIM_PATTERN_DETECT_MS, .type = EV_ARRIVE, .st = peer->id, .mode = SIM_MODE_PATTERN,
                      .len = (size_t)kind, .bytes = NULL, .f_start = t, .f_end = t + air };
        push(e);
    }
    s->tx_end = t + air + TAIL_MS;
    check_slot(s);
    event_t e = { .t = s->tx_end + txend_late_ms, .type = EV_TXEND, .st = s->id };
    push(e);
}

static int io_peer_keyed(void *ctx)
{
    const station_t *l = ctx, *p = &S[l->id ^ 1];
    if (l->id == 0 && noise_len && now_ms >= noise_from && now_ms < noise_from + noise_len)
        return noise_kind;
    /* CAR_CS_DECODABLE: carrier sense is a decoder in sync, so a keydown the
     * listener cannot decode is not sensed (on air: a DATAC1 probe at 4.5 dB,
     * and patterns, which no OFDM decoder syncs on) -- nor the part of it
     * before the first frame it can (on air: a floor frame behind a control
     * frame the listener cannot decode).  The control decoder always runs;
     * the payload decoder syncs on a frame only if bound to its mode by the
     * frame's preamble, and a pattern only when that is MFSK: rebound to the
     * floor mid-frame, on air, it missed that frame (car23 at 3 %). */
    if (p->tx_end && unsensed(p->kd_no)) return false;   /* an explorer's sensing failure */
    if (nav_mode && p->nav_ok && p->tx_end && now_ms >= p->nav_from && now_ms < p->tx_end - TAIL_MS + CS_ACQ_MS)
        return CAR_KEYED_NAV;                            /* its NAV header was heard */
    uint64_t from = p->tx_start;
    if (cs_decodable) {
        from = UINT64_MAX;
        for (int i = 0; i < p->kd_n && from == UINT64_MAX; i++) {
            int m = p->kd[i].mode;
            bool bound = l->bound_at <= p->kd[i].start;
            if (!p->kd[i].sync) continue;
            if (m == SIM_MODE_PATTERN) {
                if (mercury_mode_is_mfsk(l->rx_mode) && bound) from = p->kd[i].start;
            } else if (ARQ_MODE_IS_CONTROL(m) || (m == l->rx_mode && bound)) {
                /* The MFSK preamble search takes longer to be sure: under a
                 * second at -7 dB (test_mfsk_modem), more near its floor. */
                from = p->kd[i].start + (mercury_mode_is_mfsk(m) ? MFSK_CS_EXTRA_MS : 0);
            }
        }
        if (from == UINT64_MAX) return false;
    }
    return p->tx_end && from + CS_ACQ_MS <= now_ms && now_ms < p->tx_end - TAIL_MS + CS_ACQ_MS;
}

static size_t io_tx_read(void *ctx, uint8_t *buf, size_t max)
{
    station_t *s = ctx;
    size_t n = s->tx_len - s->tx_read;
    if (n > max) n = max;
    memcpy(buf, s->tx + s->tx_read, n);
    s->tx_read += n;
    return n;
}
static size_t io_tx_pending(void *ctx) { station_t *s = ctx; return s->tx_len - s->tx_read; }

static void io_deliver(void *ctx, const uint8_t *buf, size_t len)
{
    station_t *s = ctx;
    if (trace) printf("%9.1f %c delivered %zu (total %zu)\n", now_ms / 1000.0, 'A' + s->id, len, s->rx_len + len);
    if (s->rx_len + len > sizeof(s->rx)) len = sizeof(s->rx) - s->rx_len;
    memcpy(s->rx + s->rx_len, buf, len);
    s->rx_len += len;
    if (s->app_last_ms && now_ms - s->app_last_ms > s->app_gap_ms) s->app_gap_ms = now_ms - s->app_last_ms;
    s->app_last_ms = now_ms;
}

/* ---- run ------------------------------------------------------------------ */
#define CHAT_REPLY_MS (getenv("CAR_CHAT_REPLY_MS") ? (uint64_t)atoi(getenv("CAR_CHAT_REPLY_MS")) : 200)

/* ---- application traffic ---------------------------------------------------
 * A script of messages, each written by one end: a gap after the one before it
 * was delivered, when the other end wrote that one (it is read first), or
 * after it was written, when the same end did (the operator types on).
 *
 *   CAR_CHAT=<exchanges>:<bytes>   request/response, as UUCP's: A, B, A, ...
 *                                  CAR_CHAT_REPLY_MS apart (default 200)
 *   CAR_SCRIPT=A30,B30,A5632+200,B20   these messages, +<gap ms> each (default
 *                                  CAR_CHAT_REPLY_MS; the first, 0)
 *   CAR_KBD=<lines>:<bytes>:<think s>[:<same %>]   keyboard to keyboard: lines
 *                                  of bytes/2..3*bytes/2, the next by the same
 *                                  end <same %> of the time (default 30), each
 *                                  after an exponential think time
 *   CAR_PACE=<bytes>:<ms>          an application that writes at most this
 *                                  much this often (uucpd: 4096:1000)
 */
typedef struct {
    int      side;
    size_t   bytes, put, end;     /* end: the writer's bytes through this one */
    uint64_t gap_ms, due, written, delivered;
    bool     armed;
} smsg_t;
static smsg_t sc[CAR_SIM_MSGS];
static int sc_n, sc_k;            /* messages; the next to write */
static size_t pace_bytes;
static uint64_t pace_ms;

static uint64_t sc_rand(uint64_t *x)   /* splitmix64 */
{
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static bool sc_add(int side, size_t bytes, uint64_t gap)
{
    if (sc_n >= CAR_SIM_MSGS || !bytes) return false;
    size_t end = bytes;
    for (int k = sc_n - 1; k >= 0; k--) if (sc[k].side == side) { end += sc[k].end; break; }
    if (end > CAR_SIM_BYTES) return false;
    sc[sc_n++] = (smsg_t){ .side = side, .bytes = bytes, .end = end, .gap_ms = gap };
    return true;
}
/* The script for this run, from the environment; false: none (a transfer). */
static bool sc_parse(uint64_t seed)
{
    sc_n = sc_k = 0;
    pace_bytes = 0; pace_ms = 0;
    const char *e;
    uint64_t reply = CHAT_REPLY_MS;
    bool ok = true;
    int n, b;
    if ((e = getenv("CAR_PACE"))) {
        unsigned long pb = 0, pm = 0;
        if (sscanf(e, "%lu:%lu", &pb, &pm) == 2 && pb && pm) { pace_bytes = pb; pace_ms = pm; }
    }
    if ((e = getenv("CAR_SCRIPT"))) {
        for (const char *p = e; *p && ok; ) {
            int side = *p == 'A' ? 0 : *p == 'B' ? 1 : -1;
            char *q;
            unsigned long by = strtoul(p + 1, &q, 10), gap = sc_n ? reply : 0;
            if (*q == '+') gap = strtoul(q + 1, &q, 10);
            ok = side >= 0 && sc_add(side, by, gap) && (*q == ',' || !*q);
            p = *q ? q + 1 : q;
        }
    } else if ((e = getenv("CAR_KBD"))) {
        double think = 0; int same = 30;
        uint64_t x = seed * 0x5851F42D4C957F2DULL + 1;
        ok = sscanf(e, "%d:%d:%lf:%d", &n, &b, &think, &same) >= 3 && n > 0 && b > 1 && think >= 0;
        for (int k = 0, side = 0; ok && k < n; k++) {
            if (k && (int)(sc_rand(&x) % 100) >= same) side ^= 1;
            size_t by = (size_t)(b / 2 + (int)(sc_rand(&x) % (uint64_t)(b + 1)));
            double u = ((sc_rand(&x) >> 11) + 0.5) / 9007199254740992.0;
            double t = -log(u) * think;
            if (t > 5 * think) t = 5 * think;
            ok = sc_add(side, by, k ? (uint64_t)(t * 1000.0) : 0);
        }
    } else if ((e = getenv("CAR_CHAT"))) {
        ok = sscanf(e, "%d:%d", &n, &b) == 2 && n > 0 && b > 0;
        for (int k = 0; ok && k < 2 * n; k++) ok = sc_add(k & 1, (size_t)b, k ? reply : 0);
    } else
        return false;
    if (!ok) {
        fprintf(stderr, "traffic script ignored (%s): at most %d messages, %d bytes each way\n",
                getenv("CAR_SCRIPT") ? "CAR_SCRIPT" : getenv("CAR_KBD") ? "CAR_KBD" : "CAR_CHAT",
                CAR_SIM_MSGS, CAR_SIM_BYTES);
        sc_n = 0;
    }
    return sc_n > 0;
}
static uint64_t sc_next(void)
{
    return sc_k < sc_n && sc[sc_k].armed ? sc[sc_k].due : UINT64_MAX;
}
/* Mark deliveries, then write what is due. */
static void sc_step(uint64_t now)
{
    for (int k = 0; k < sc_k; k++) {
        smsg_t *m = &sc[k];
        if (m->put == m->bytes && !m->delivered && S[m->side ^ 1].rx_len >= m->end) {
            m->delivered = now;
            if (trace) printf("%9.1f %c's message %d delivered (%.1f s)\n", now / 1000.0, 'A' + m->side,
                              k + 1, (now - m->written) / 1000.0);
        }
    }
    if (sc_k >= sc_n) return;
    smsg_t *m = &sc[sc_k];
    if (!m->armed) {
        const smsg_t *p = sc_k ? &sc[sc_k - 1] : NULL;
        if (!p) { m->armed = true; m->due = m->gap_ms; }
        else if (p->side == m->side ? p->put == p->bytes : p->delivered != 0) {
            m->armed = true;
            m->due = (p->side == m->side ? p->written : p->delivered) + m->gap_ms;
            if (m->due < now) m->due = now;
        }
    }
    if (!m->armed || now < m->due) return;
    size_t c = m->bytes - m->put;
    if (pace_bytes && c > pace_bytes) c = pace_bytes;
    if (!m->put) m->written = now;
    m->put += c;
    S[m->side].tx_len += c;
    if (trace) printf("%9.1f %c app writes %zu (message %d, %zu bytes)\n", now / 1000.0, 'A' + m->side, c,
                      sc_k + 1, m->bytes);
    if (m->put < m->bytes) m->due = now + pace_ms;
    else sc_k++;
}
static bool sc_done(void)
{
    for (int k = 0; k < sc_n; k++) if (!sc[k].delivered) return false;
    return true;
}

/* The channel a run uses, by name (see carousel_sim_run); *snr_out gets the
 * SNR the ends are told at connect.  Also used for bounds. */
sim_channel_t *carousel_sim_channel(uint64_t seed, const char *chan, double *snr_out)
{
    sim_channel_cfg_t cfg = { .seed = seed, .per = 0.02, .guard_ms = 150 };
    sim_channel_t *ch = sim_channel_create(&cfg);
    static const sim_mode_per_t NVIS[] = {
        { FREEDV_MODE_DATAC15, 0.20 }, { FREEDV_MODE_DATAC16, 0.20 },
        { FREEDV_MODE_DATAC13, 0.30 }, { FREEDV_MODE_DATAC14, 0.30 },
        { FREEDV_MODE_DATAC4,  0.45 }, { FREEDV_MODE_DATAC3,  0.67 },
        { FREEDV_MODE_DATAC1,  0.89 }, { FREEDV_MODE_DATAC17, 0.93 },
        { FREEDV_MODE_QAM16C2, 0.95 },
        /* PSK3, measured as the others (psk_sweep psk3 80 12 12 1 itur-mdv):
         * 76/80 delivered, where DATAC4 delivers 56/80 and DATAC3 28/80. */
        { MERCURY_MODE_PSK3,   0.05 },
    };
    double snr_db = 12.0;
    if (!strncmp(chan, "fade:", 5)) {
        double m = 0, d = 0.5;
        sscanf(chan + 5, "%lf:%lf", &m, &d);
        sim_channel_set_fading(ch, m, d);
        snr_db = m;
    }
    else if (!strncmp(chan, "awgn:", 5)) sim_channel_set_per(ch, atof(chan + 5));
    else if (!strncmp(chan, "cliff:", 6)) {   /* cliff:S, or cliff:S:P: P of the frames above it lost too */
        double per;
        sim_channel_set_snr(ch, atof(chan + 6)); snr_db = atof(chan + 6);
        if (sscanf(chan + 6, "%*f:%lf", &per) == 1) sim_channel_set_per(ch, per);
    }
    else if (!strncmp(chan, "step:", 5)) {   /* step:A:B:T  A dB, then B dB from T s on */
        sscanf(chan + 5, "%lf:%lf:%lf", &step_from, &step_to, &step_at_s);
        sim_channel_set_snr(ch, step_from); snr_db = step_from;
    }
    else if (!strncmp(chan, "stepa:", 6)) {  /* stepa:A:B:T:D  step:A:B:T from A to B, D dB better back */
        sscanf(chan + 6, "%lf:%lf:%lf:%lf", &step_from, &step_to, &step_at_s, &step_back);
        snr_dir[0] = step_from; snr_dir[1] = step_from + step_back;
        sim_channel_set_snr_asym(ch, snr_dir[0], snr_dir[1]);
        asym = true;
        snr_db = step_from;
    }
    else if (!strncmp(chan, "asym:", 5)) {   /* asym:A:B  A dB from A to B, B dB back */
        sscanf(chan + 5, "%lf:%lf", &snr_dir[0], &snr_dir[1]);
        sim_channel_set_snr_asym(ch, snr_dir[0], snr_dir[1]);
        asym = true;
        snr_db = snr_dir[0] < snr_dir[1] ? snr_dir[0] : snr_dir[1];
    }
    else if (!strncmp(chan, "ctlloss:", 8)) {   /* ctlloss:A:B:P[:T]  asym:A:B, and P of B's DATAC16
                                                 * lost; from T s on, A dB both ways and none lost */
        double p = 0, t = -1.0;
        sscanf(chan + 8, "%lf:%lf:%lf:%lf", &snr_dir[0], &snr_dir[1], &p, &t);
        if (t >= 0) { step_at_s = t; step_to = snr_dir[0]; step_back = 0.0; ctl_step = true; }
        sim_channel_set_snr_asym(ch, snr_dir[0], snr_dir[1]);
        sim_channel_set_return_mode_per(ch, FREEDV_MODE_DATAC16, p);
        asym = true;
        snr_db = snr_dir[0] < snr_dir[1] ? snr_dir[0] : snr_dir[1];
    }
    else if (!strncmp(chan, "doppler:", 8)) {   /* doppler:S  read at S dB both ways, and no OFDM
                                                 * frame decodes (a Doppler spread); MFSK,
                                                 * MFSK2K and PSK3 do */
        static const sim_mode_per_t OFDM_LOST[] = {
            { FREEDV_MODE_DATAC16, 1.0 }, { FREEDV_MODE_DATAC13, 1.0 }, { FREEDV_MODE_DATAC14, 1.0 },
            { FREEDV_MODE_DATAC15, 1.0 }, { FREEDV_MODE_DATAC4, 1.0 },  { FREEDV_MODE_DATAC3, 1.0 },
            { FREEDV_MODE_DATAC1, 1.0 },  { FREEDV_MODE_DATAC17, 1.0 }, { FREEDV_MODE_QAM16C2, 1.0 },
        };
        sim_channel_set_mode_per(ch, OFDM_LOST, (int)(sizeof(OFDM_LOST) / sizeof(OFDM_LOST[0])));
        snr_db = atof(chan + 8);
    }
    else if (!strcmp(chan, "nvis")) {
        sim_channel_set_mode_per(ch, NVIS, (int)(sizeof(NVIS) / sizeof(NVIS[0])));
        snr_db = 10.0;
    }
    else if (!strncmp(chan, "nvisa:", 6)) {  /* nvisa:B  nvis, and only B dB back (#397) */
        sim_channel_set_mode_per(ch, NVIS, (int)(sizeof(NVIS) / sizeof(NVIS[0])));
        snr_dir[0] = 10.0; snr_dir[1] = atof(chan + 6);
        sim_channel_set_snr_asym(ch, snr_dir[0], snr_dir[1]);
        sim_channel_set_return_snr(ch, snr_dir[1]);
        asym = true;
        snr_db = snr_dir[1] < snr_dir[0] ? snr_dir[1] : snr_dir[0];
    }
    if (snr_out) *snr_out = snr_db;
    return ch;
}

/* s heard its peer at now_ms: the silence the FSM's lost-peer watchdog counts. */
static void heard(station_t *s)
{
    if (now_ms - s->heard_at > s->silent_ms) s->silent_ms = now_ms - s->heard_at;
    s->heard_at = now_ms;
}

void carousel_sim_run(uint64_t seed, const char *chan, bool bidir, uint64_t limit_ms, car_sim_result_t *res)
{
    trace = getenv("CAR_TRACE") != NULL;
    div_on = getenv("CAR_DIV") && sscanf(getenv("CAR_DIV"), "%lld:%lld", &div_delay_ms, &div_err_ms) == 2;
    asym = false; step_back = NAN; ctl_step = false;
    txend_late_ms = getenv("CAR_TXEND_LATE_MS") ? (uint64_t)atoll(getenv("CAR_TXEND_LATE_MS")) : 0;
    cs_decodable = getenv("CAR_CS_DECODABLE") != NULL;
    noise_from = noise_len = 0;
    noise_kind = CAR_KEYED_PREAMBLE;
    if (getenv("CAR_NOISE")) {
        unsigned long long f = 0, l = 0;
        char kind[8] = "";
        if (sscanf(getenv("CAR_NOISE"), "%llu:%llu:%7s", &f, &l, kind) >= 2) { noise_from = f; noise_len = l; }
        noise_kind = !strcmp(kind, "nav") ? CAR_KEYED_NAV : !strcmp(kind, "sync") ? CAR_KEYED_SYNC
                   : !strcmp(kind, "busy") ? CAR_KEYED_BUSY : CAR_KEYED_PREAMBLE;
    }
    nav_mode = getenv("CAR_NAV") ? (strcmp(getenv("CAR_NAV"), "perfect") ? 1 : 2) : 0;
    nav_air = !nav_mode ? 0 : getenv("CAR_NAV_AIR") ? (uint32_t)atoi(getenv("CAR_NAV_AIR")) : 700;
    car_set_nav_ms(nav_air);
    car_set_short_rung(!(getenv("CAR_SHORT") && !strcmp(getenv("CAR_SHORT"), "0")));   /* A/B */
    car_set_rung7(getenv("CAR_RUNG7") && strcmp(getenv("CAR_RUNG7"), "0"));   /* [arq] rung7, off */
    /* [arq] deaf_mfsk_keep, off */
    car_set_deaf_mfsk_keep(getenv("CAR_DEAF_MFSK_KEEP") && strcmp(getenv("CAR_DEAF_MFSK_KEEP"), "0"));
    /* CAR_FSK_LADDER=1: both ends on the FSK ladder ([arq] fsk_ladder, off).
     * Its climbs read the in-frame SNR spread, here the real modem's median
     * (utils/mfsk_burst_file: 0.2-0.36 dB on white noise, 1.2-1.75 under
     * Watterson fading); SIM_FADE overrides. */
    fsk = getenv("CAR_FSK_LADDER") && strcmp(getenv("CAR_FSK_LADDER"), "0");
    sim_fade_db = !strncmp(chan, "fade:", 5) || !strncmp(chan, "nvis", 4) ? 1.5f : 0.3f;
    if (getenv("SIM_FADE")) sim_fade_db = (float)atof(getenv("SIM_FADE"));
    car_set_steady_climb(getenv("CAR_STEADY_CLIMB") && strcmp(getenv("CAR_STEADY_CLIMB"), "0"));   /* [arq] steady_climb, off */
    car_set_nav_below_db(getenv("CAR_NAV_BELOW") ? (float)atof(getenv("CAR_NAV_BELOW")) : 99.0f);
    car_set_nav_loss(getenv("CAR_NAV_LOSS") ? atof(getenv("CAR_NAV_LOSS")) : 0.3);
    snr_biased = getenv("CAR_SNR_BIAS") != NULL;
    snr_offset = getenv("CAR_SNR_OFFSET") ? atof(getenv("CAR_SNR_OFFSET")) : 0.0;
    /* CAR_CTL_SNR_OFFSET=<dB>: the control frames' estimate reads that much
     * off, and only theirs (#501).  0: as the channel reads. */
    double ctl_snr_offset = getenv("CAR_CTL_SNR_OFFSET") ? atof(getenv("CAR_CTL_SNR_OFFSET")) : 0.0;
    nev = 0;
    collisions = 0;
    buffer_overclaim = 0; buffer_break_drops = 0;
    buffer_unstopped_last[0] = buffer_unstopped_last[1] = 0;
    done_polls = done_heard = floor_continues = 0;
    memset(mode_keyed, 0, sizeof(mode_keyed));
    recv_fallbacks = 0;
    floor_blind = 0;
    app_wait_says = 0;
    gated_probes = 0;
    dark_polls = 0;
    slot_hold_ms = 0;
    one_frame_kills = 0;
    over_scored = 0;
    under_scored = 0;
    bad_frames = 0;
    slot_breaches = 0;
    frame_no = 0;
    non_mfsk[0] = non_mfsk[1] = 0;
    rung7_frames = 0;
    keydown_no = 0;
    kd_overlaps = 0;
    kd_unexplained = 0;
    ctl_snr_sum = data_snr_sum = 0.0;
    ctl_snr_n = data_snr_n = 0;
    memset(S, 0, sizeof(S));

    double snr_db = 12.0;                  /* what the sim stamps on frames */
    ch = carousel_sim_channel(seed, chan, &snr_db);
    sim_channel_set_ctl_snr_offset(ch, ctl_snr_offset);
    snr_now = snr_db;
    if (getenv("CAR_NOHINT")) snr_db = -99.0;

    for (int i = 0; i < 2; i++) {
        station_t *s = &S[i];
        s->id = i;
        car_io_t io = { .keydown = io_keydown, .bind_rx = io_bind_rx, .peer_keyed = io_peer_keyed,
                        .tx_read = io_tx_read, .tx_pending = io_tx_pending, .deliver = io_deliver,
                        .pattern = getenv("CAR_NOPATTERN") ? NULL : io_pattern,
                        .trace = io_trace, .ctx = s };
        /* CAR_KEYDOWN_A, CAR_KEYDOWN_B: that station's keydowns held to so
         * many ms (arq:max_keydown_s), its peer's not unless set too */
        const char *kd = getenv(i ? "CAR_KEYDOWN_B" : "CAR_KEYDOWN_A");
        if (kd) io.max_keydown_ms = (uint32_t)atoi(kd);
        /* What each end hears, and what its peer hears of it. */
        double hears = asym ? snr_dir[i ^ 1] : snr_db, heard = asym ? snr_dir[i] : snr_db;
        hears += snr_offset; heard += snr_offset;   /* the connect estimate reads off too */
        /* ...and the connect hint is a control-mode reading too: on the air it
         * is the SNR field of the peer's ACCEPT, a DATAC16 frame, so with
         * CAR_CTL_SNR_OFFSET it reads low by the same bias and the session
         * starts below where the data modes would put it (#501: the slow
         * climb at session start on MPD). */
        hears += ctl_snr_offset; heard += ctl_snr_offset;
        if (getenv("CAR_NOHINT")) hears = heard = -99.0;
        /* CAR_MFSK_TX=A, B or AB: that station transmits only MFSK, and both
         * ends know it from the connect (arq_fsm.c); a, b: its peer does not */
        const char *mt = getenv("CAR_MFSK_TX");
        bool mine = mt && (strchr(mt, 'A' + i) || strchr(mt, 'a' + i)), peers = mt && strchr(mt, 'B' - i);
        bool known = mt && strchr(mt, 'A' + i);   /* ...and the peer knows it */
        /* CAR_MFSK_CONNECT: both directions start on the floor (arq_fsm.c) */
        bool mfsk_connect = getenv("CAR_MFSK_CONNECT") != NULL;
        int bw = getenv("CAR_BW") ? atoi(getenv("CAR_BW")) : 2300;
        car_init(&s->car, &io, peers || mfsk_connect ? 0 : car_bw_start_level(bw, (float)hears, fsk),
                 known || mfsk_connect ? 0 : car_bw_start_level(bw, (float)heard, fsk));
        /* CAR_MFSK_CONNECT: the connect got through on MFSK only, whatever
         * the SNR (a scanning callee away for the fast CALLs), so each end
         * starts deaf to the other's control, as arq_fsm.c seeds it, and the
         * readings make that deaf by evidence (CAR_DEAF_HARD).  Otherwise the
         * sim's connect frames go on the control mode (arq_fsm.c, connect_deaf). */
        float line = arq_protocol_connect_deaf_db(ARQ_CONTROL_MODE, NULL);
        car_seed_ctl_deaf(&s->car, peers ? CAR_DEAF_MFSK_TX : mfsk_connect || hears < line,
                          mine ? CAR_DEAF_MFSK_TX : mfsk_connect || heard < line);
        if (!getenv("CAR_NOHINT")) car_seed_snr(&s->car, (float)hears, (float)heard);   /* as arq_fsm.c's car_start */
        /* CAR_COMP=1: payload compression on (#506).  The harness has no
         * config file, so the knob stands in for [compression]: both ends
         * on, the negotiation said yes. */
        if (getenv("CAR_COMP")) car_set_comp(&s->car, strcmp(getenv("CAR_COMP"), "0") != 0);
        /* CAR_BW=500 or 2750: that bandwidth's ladder (car_set_bandwidth);
         * CAR_DEEP=1: a wider session connected on the 500 Hz MFSK, its floor */
        if (getenv("CAR_BW") || getenv("CAR_DEEP") || fsk) {
            car_set_max_level(&s->car, car_max_level_for_bw(bw));
            car_set_ladder(&s->car, bw, getenv("CAR_DEEP") ? MERCURY_MODE_MFSK_N32 : arq_floor_mode(bw), fsk);
        }
        /* CAR_MAX_LEVEL=n: no rung above n (a test written for the ladder
         * before rung 7 keeps its frame order with 6). */
        if (getenv("CAR_MAX_LEVEL")) car_set_max_level(&s->car, atoi(getenv("CAR_MAX_LEVEL")));
        s->rx_mode = -1;
    }
    for (int i = 0; i < CAR_SIM_BYTES; i++) {
        S[0].tx[i] = (uint8_t)((i * 13 + 7) & 0xFF);
        S[1].tx[i] = (uint8_t)((i * 29 + 3) & 0xFF);
    }
    /* CAR_RANDOM_PAYLOAD=1: payload that does not compress, so the stored
     * fallback (#506) is the path -- the block goes out as it came, tagged
     * 0, and the session is the one without compression. */
    if (getenv("CAR_RANDOM_PAYLOAD")) {
        uint64_t x = 20261112u;
        for (int i = 0; i < CAR_SIM_BYTES; i++) {
            S[0].tx[i] = (uint8_t)(sc_rand(&x) >> 24);
            S[1].tx[i] = (uint8_t)(sc_rand(&x) >> 24);
        }
    }
    /* CAR_PROSE_PAYLOAD=1: English-like text, words drawn from a common-word
     * bag (~2.7x at zstd -3) -- not the pattern payload, which compresses
     * ~100x and fits any block's trial whatever the depth.  This is the bulk
     * arm (#506): the whole transfer sits in the buffer when the first block
     * opens, the depth a real transfer runs at. */
    if (getenv("CAR_PROSE_PAYLOAD") || getenv("CAR_MIXED_PAYLOAD")) {
        static const char *words[] = {
            "the", "of", "and", "to", "in", "a", "is", "that", "it", "was",
            "for", "on", "are", "with", "as", "this", "be", "at", "have",
            "from", "or", "one", "had", "by", "word", "but", "not", "what",
            "all", "were", "we", "when", "your", "can", "said", "there",
            "use", "each", "which", "she", "do", "how", "their", "if",
            "will", "up", "other", "about", "out", "many", "then", "them",
            "these", "so", "some", "her", "would", "make", "like", "him",
            "into", "time", "has", "look", "two", "more", "write", "go",
            "see", "number", "no", "way", "could", "people", "my", "than",
            "first", "water", "been", "call", "who", "oil", "its", "now",
            "find", "long", "down", "day", "did", "get", "come", "made",
            "may", "part", "over", "new", "sound", "take", "only", "little",
        };
        uint64_t x = 20261114u;
        for (int s = 0; s < 2; s++) {
            size_t pos = 0;
            while (pos < CAR_SIM_BYTES) {
                int n = 4 + (int)(sc_rand(&x) % 8);      /* words in a sentence */
                for (int w = 0; w < n && pos < CAR_SIM_BYTES; w++) {
                    const char *wd = words[sc_rand(&x) % (sizeof words / sizeof *words)];
                    size_t wl = strlen(wd);
                    if (pos + wl + 2 > CAR_SIM_BYTES) { pos = CAR_SIM_BYTES; break; }
                    memcpy(S[s].tx + pos, wd, wl);
                    pos += wl;
                    S[s].tx[pos++] = w == n - 1 ? '.' : ' ';
                }
            }
        }
    }
    /* CAR_MIXED_PAYLOAD=1: that text with incompressible stretches in it
     * (an attachment in a message), so stored blocks come between compressed
     * ones -- the case a model that carries across blocks has to keep in
     * step through: the receiver must feed what was stored through its own
     * model, or every compressed block after the first stored one decodes
     * to garbage. */
    if (getenv("CAR_MIXED_PAYLOAD")) {
        uint64_t x = 20261120u;
        for (int s = 0; s < 2; s++)
            for (int i = 0; i < CAR_SIM_BYTES; i++)
                if ((i >= 1200 && i < 4200) || (i >= 6000 && i < 7000))
                    S[s].tx[i] = (uint8_t)(sc_rand(&x) >> 24);
    }
    /* CAR_PAYLOAD_FILE=<path>: the first CAR_SIM_BYTES of a real file, in both
     * directions (a short file is repeated): the ratio and airtime of what
     * a mailbox or a log holds, not of a synthetic payload (#506). */
    if (getenv("CAR_PAYLOAD_FILE")) {
        FILE *pf = fopen(getenv("CAR_PAYLOAD_FILE"), "rb");
        if (pf) {
            size_t got = fread(S[0].tx, 1, CAR_SIM_BYTES, pf);
            fclose(pf);
            for (size_t i = got; got && i < CAR_SIM_BYTES; i++) S[0].tx[i] = S[0].tx[i - got];
            memcpy(S[1].tx, S[0].tx, CAR_SIM_BYTES);
        }
    }
    S[0].tx_len = CAR_SIM_BYTES;
    S[1].tx_len = bidir ? CAR_SIM_BYTES : 0;
    /* A script of messages (CAR_CHAT, CAR_SCRIPT, CAR_KBD), or one transfer.
     * The first message, at 0, is there when the session starts. */
    bool script = sc_parse(seed);
    if (script) {
        S[0].tx_len = S[1].tx_len = 0;
        sc_step(0);
    }

    now_ms = 0;
    car_start_receiver(&S[1].car, 0);
    car_start_sender(&S[0].car, 0);

    uint64_t done_ms = 0, confirm_ms = 0;
    bool wait_confirm = getenv("CAR_CONFIRM") != NULL;
    for (;;) {
        uint64_t t = next_event_time();
        for (int i = 0; i < 2; i++) {
            uint64_t d = car_next_deadline(&S[i].car);
            if (d < t) t = d;
        }
        if (script && sc_next() < t) t = sc_next();
        if (t == UINT64_MAX || t > limit_ms) break;
        now_ms = t;
        if (step_at_s >= 0 && now_ms >= (uint64_t)(step_at_s * 1000.0)) {
            if (!isnan(step_back)) {
                snr_dir[0] = step_to; snr_dir[1] = step_to + step_back;
                sim_channel_set_snr_asym(ch, snr_dir[0], snr_dir[1]);
                if (ctl_step) sim_channel_set_return_mode_per(ch, -1, 0.0);
            } else {
                sim_channel_set_snr(ch, step_to); snr_now = step_to;
            }
            step_at_s = -1.0;
        }
        event_t e;
        while (nev && next_event_time() <= now_ms && pop(&e)) {
            station_t *s = &S[e.st];
            /* CAR_DIV=delay:err (ms): the callee (B) hears every frame through
             * a receive-diversity extra receiver (docs/RX-DIVERSITY.md) --
             * delay ms after it ended -- and its modem reports an age that is
             * err ms short of the truth (the delay misestimated), so the
             * carousel takes the frame to have ended err ms after it did.
             * Patterns are the main radio's only.  The explorer sweeps err
             * to find how far a delay estimate may be off. */
            if (div_on && e.type == EV_ARRIVE && e.st == 1 && !e.div && !e.injected &&
                e.mode != SIM_MODE_PATTERN) {
                e.div = true;
                e.t += div_delay_ms;
                push(e);
                continue;
            }
            if (e.type == EV_TXEND) {
                car_on_tx_done(&s->car, now_ms);
                /* An explorer's spurious BREAK, heard 1.2 s after this keydown:
                 * a detector false alarm, or another station's pattern. */
                if (spurious_kd(s->kd_no)) {
                    event_t b = { .t = now_ms + 1200, .type = EV_ARRIVE, .st = s->id,
                                  .mode = SIM_MODE_PATTERN, .len = CAR_PATTERN_BREAK,
                                  .f_start = now_ms + 560, .f_end = now_ms + 1200, .injected = true };
                    push(b);
                }
                continue;
            }
            /* half duplex: a station hears nothing while it transmits */
            if (s->tx_end > e.f_start && s->tx_start < e.f_end && s->tx_end) {
                if (e.injected) { free(e.bytes); continue; }
                collisions++;
                if (trace) printf("%9.1f COLLISION at %c\n", now_ms / 1000.0, 'A' + s->id);
            } else if (e.mode == SIM_MODE_PATTERN) {
                if (!getenv("CAR_NOPATTERN_RX")) {
                    heard(s);
                    car_on_pattern(&s->car, now_ms, (int)e.len);
                }
            } else if (ARQ_MODE_IS_CONTROL(e.mode)) {
                heard(s);
                float snr = (float)(frame_snr(s, e.f_start, e.mode) + snr_bias(e.mode));
                note_snr(e.mode, snr);
                car_on_frame(&s->car, now_ms, e.bytes, e.len, e.mode, true, snr, div_age(&e, now_ms));
            } else if (e.mode == s->rx_mode && (!cs_decodable || s->bound_at <= e.f_start)) {
                heard(s);
                float snr = (float)(frame_snr(s, e.f_start, e.mode) + snr_bias(e.mode));
                note_snr(e.mode, snr);
                if (fsk) car_note_fade(&s->car, e.mode, false, sim_fade_db);
                car_on_frame(&s->car, now_ms, e.bytes, e.len, e.mode, false, snr, div_age(&e, now_ms));
            }
            free(e.bytes);
        }
        if (script) {
            size_t len[2] = { S[0].tx_len, S[1].tx_len };
            sc_step(now_ms);
            for (int i = 0; i < 2; i++) if (S[i].tx_len != len[i]) car_on_app_data(&S[i].car, now_ms);
        }
        for (int i = 0; i < 2; i++) car_on_time(&S[i].car, now_ms);
        for (int i = 0; i < 2; i++) {
            size_t inflight = car_tx_inflight(&S[i].car), shown = car_tx_inflight_unstopped(&S[i].car);
            size_t in = S[i].tx_read - shown, have = S[i ^ 1].rx_len;
            if (in > have && in - have > buffer_overclaim) buffer_overclaim = in - have;
            if (shown < inflight && shown < buffer_unstopped_last[i]) buffer_break_drops++;
            buffer_unstopped_last[i] = shown;
        }
        if (car_failed(&S[0].car) || car_failed(&S[1].car)) break;   /* the session ends */
        /* Done when everything has arrived and been checked: data reaches the
         * application ahead of its block's check, and a corrupt piece in a
         * block whose check piece had not come yet passed as a completed
         * transfer. */
        if (!done_ms && S[1].rx_len >= S[0].tx_len && S[0].rx_len >= S[1].tx_len &&
            car_rx_verified(&S[0].car) && car_rx_verified(&S[1].car) &&
            (!script || sc_done())) {
            done_ms = now_ms;
            if (!wait_confirm) break;
        }
        /* CAR_CONFIRM: ...and each sender knows it (its blocks retired). */
        if (done_ms && wait_confirm &&
            car_tx_inflight(&S[0].car) == 0 && S[0].tx_read == S[0].tx_len &&
            car_tx_inflight(&S[1].car) == 0 && S[1].tx_read == S[1].tx_len) { confirm_ms = now_ms; break; }
    }
    while (nev) { event_t e; pop(&e); free(e.bytes); }

    res->a2b = S[1].rx_len;
    res->b2a = S[0].rx_len;
    res->intact = !memcmp(S[1].rx, S[0].tx, S[1].rx_len < S[0].tx_len ? S[1].rx_len : S[0].tx_len) &&
                  !memcmp(S[0].rx, S[1].tx, S[0].rx_len < S[1].tx_len ? S[0].rx_len : S[1].tx_len);
    res->done_ms = done_ms;
    res->confirm_ms = confirm_ms;
    res->done_polls = done_polls; res->done_heard = done_heard;
    res->floor_continues = floor_continues;
    memcpy(res->level_frames, mode_keyed, sizeof(mode_keyed));
    res->air_ms[0] = S[0].air_ms; res->air_ms[1] = S[1].air_ms;
    res->max_kd_ms[0] = S[0].max_kd_ms; res->max_kd_ms[1] = S[1].max_kd_ms;
    now_ms = confirm_ms ? confirm_ms : done_ms ? done_ms : limit_ms;   /* ...and the silence still running */
    for (int i = 0; i < 2; i++) { heard(&S[i]); res->silent_ms[i] = S[i].silent_ms; res->app_gap_ms[i] = S[i].app_gap_ms; }
    for (int i = 0; i < 2; i++) car_set_comp(&S[i].car, false);   /* a compressing session's models (#506) */
    res->msgs = script ? sc_n : 0;
    for (int k = 0; k < res->msgs; k++)
        res->msg_delay_ms[k] = sc[k].delivered ? sc[k].delivered - sc[k].written : UINT64_MAX;
    res->collisions = collisions;
    res->buffer_overclaim = buffer_overclaim;
    res->buffer_break_drops = buffer_break_drops;
    res->frames = frame_no;
    res->non_mfsk[0] = non_mfsk[0]; res->non_mfsk[1] = non_mfsk[1];
    res->rung7_frames = rung7_frames;
    res->keydowns = keydown_no;
    res->kd_overlaps = kd_overlaps;
    res->recv_fallbacks = recv_fallbacks;
    res->floor_blind = floor_blind;
    res->app_wait_says = app_wait_says;
    res->gated_probes = gated_probes;
    res->dark_polls = dark_polls;
    res->slot_hold_ms = slot_hold_ms;
    res->one_frame_kills = one_frame_kills;
    res->over_scored = over_scored;
    res->under_scored = under_scored;
    res->kd_unexplained = kd_unexplained;
    res->failed = car_failed(&S[0].car) ? car_failed(&S[0].car) : car_failed(&S[1].car);
    res->bad_frames = bad_frames;
    res->overruns = car_overruns(&S[0].car) + car_overruns(&S[1].car) + slot_breaches;
    /* What the delivered frames' estimates read, each way round: the control
     * frames' and the data frames' (CAR_CTL_SNR_OFFSET). */
    res->ctl_snr_db  = ctl_snr_n  ? ctl_snr_sum  / ctl_snr_n  : NAN;
    res->data_snr_db = data_snr_n ? data_snr_sum / data_snr_n : NAN;
    res->ctl_frames  = ctl_snr_n;
    res->data_frames = data_snr_n;
    /* No timer either side, and nobody on the air: a station keyed when the
     * run ends arms its timers only as the keydown ends (a 27 s BW500 floor
     * frame often straddles the limit). */
    res->stalled = !done_ms && car_next_deadline(&S[0].car) == UINT64_MAX &&
                   car_next_deadline(&S[1].car) == UINT64_MAX &&
                   S[0].tx_end <= now_ms && S[1].tx_end <= now_ms;
    sim_channel_destroy(ch);
}
