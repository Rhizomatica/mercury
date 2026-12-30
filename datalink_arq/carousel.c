/* datalink_arq/carousel.c -- the carousel data plane (see carousel.h)
 *
 * The design was chosen on tests/sim/carousel_bench.c, which runs this module;
 * tests/sim/README.md has the measurements behind each choice.
 *
 * Wire formats:
 *
 *   DATA, in a payload mode, filling the frame:
 *     b0  frames left in the round (4) | data not yet cut into blocks (1) |
 *         the slot it went in (3: 0 for M's own rounds, docs/CAROUSEL-TURNS.md)
 *     b1  poll id (4) | highest block opened, mod 16 (4)
 *     then segments, one per block: 4 bytes
 *         block id mod 16 (4) | K - 1 (7) | piece count (6) | first piece
 *         index (8) | pad bytes in the block's last data piece (5) | in the
 *         FIRST segment header only: anchored on a pattern (1), control-deaf
 *         (1), else 0 0
 *       and count pieces with consecutive indices (mod 256).  A zero count
 *       ends the frame.  (The first header is always there: a payload mode
 *       frame holds at least FRAME_HDR + SEG_HDR bytes.)
 *     The first frame of a round both ways in one exchange may open with an
 *     INLINE POLL instead: a segment header whose K - 1 is 127 (no block has
 *     more than CAR_MAX_K pieces), its first-header flags as above, and then
 *     the poll's CAR_POLL_BYTES bytes as below.
 *   POLL / REQ / STATUS, CAR_POLL_BYTES, in the control mode -- or on
 *   MFSK behind a byte CTL_FLOOR_MARK when the peer is control-deaf:
 *     b0  type (2) | has data (1) | poll id (4) | control-deaf (1)
 *     b1  level (3) | frames asked for (4) | SNR bit 0
 *     b2  loss (4) | window base, mod 16 (4)
 *     b3..b9   pieces each block from the base still needs, 7 bits each
 *              (127: none seen)
 *     b10 the first data piece missing from the base block (255: none)
 *     b11 SNR bits 5-3 (3) | handover round's level (3) | SNR bits 2-1 (2)
 *         (the SNR the sender hears the peer at: dB + 24, 0..62; 63 none)
 *     b12 handover round's frames (4) | its id (4)
 *     b13 highest block opened (4) | data not yet cut (1) | 0 (3)
 *   The session id costs no bytes: the modem seeds the frame CRC with it.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "carousel.h"
#include "car_comp.h"
#include "defines_modem.h"
#include "arq.h"                   /* ARQ_BANDWIDTH_* */
#include "arq_protocol.h"
#include "freedv_api.h"
#include "modem_mfsk.h"            /* MERCURY_MODE_MFSK */
#include "modem_psk.h"             /* MERCURY_MODE_PSK3 */
_Static_assert(ARQ_CONTROL_MODE_FAST == MERCURY_MODE_PSKC, "the short control frame is one mode");

#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ---- parameters ---------------------------------------------------------- *
 * Data pieces per block (CAR_MAX_K): K + repair <= 256, so K is kept well
 * under it.  A sender that only knows HOW MANY pieces the receiver lacks --
 * not which -- must send pieces it has never sent, or it may resend ones the
 * receiver already has; at K = 255 there was one repair piece, and after a few
 * lost rounds the indices wrapped and rounds delivered nothing new. */
#define FRAME_HDR        2
#define SEG_HDR          4
/* An inline poll: a segment header marked by K - 1 = 127, then the poll. */
#define CTL_SEG_K1       127
#define INLINE_CTL       (SEG_HDR + CAR_POLL_BYTES)
#define FB_UNSEEN        255
#define SLOW_RUNG_FRAMES 3        /* round cap on the two slowest rungs      */
/* With both sides holding data, a turn ends at the first round after
 * TURN_QUANTUM_MS that completed a block, and at TURN_CAP_MS at the latest.
 * Applications time out on silence: NNCP drops a peer after two 60 s ping
 * intervals without a byte, and 120/240 s turns left one side silent past
 * that on most low-SNR runs, where 30/45 s cost nothing measurable. */
#ifndef TURN_QUANTUM_MS
#define TURN_QUANTUM_MS  30000
#endif
#ifndef TURN_CAP_MS
#define TURN_CAP_MS      45000
#endif
#ifndef MAX_KEYDOWN_MS
#define MAX_KEYDOWN_MS   30000    /* airtime cap per round                  */
#endif
/* A station may hold its own rounds shorter (arq:max_keydown_s): what it asks
 * for and what it sends.  vARIM aborts a transfer when PTT stays on for about
 * 20 s, and a 7-frame DATAC3 round is 25 s (#445).  What it accepts, and how
 * long it waits for a peer's round, stay at MAX_KEYDOWN_MS: the peer may not
 * hold its rounds short.  A receiver learns a round's length from its frames
 * (rx_frame: m->left), so a round shorter than asked is not counted as loss.
 * The cap is on the whole keydown: a round behind a control frame is held
 * shorter by the control frame (behind_ctl_n).  Each session takes the
 * station's at car_init, unless its car_io_t names one (c->io.max_keydown_ms). */
static uint32_t clamp_keydown_ms(uint32_t ms) { return ms && ms < MAX_KEYDOWN_MS ? ms : MAX_KEYDOWN_MS; }
static uint32_t g_max_keydown_ms = MAX_KEYDOWN_MS;
void car_set_max_keydown_ms(uint32_t ms) { g_max_keydown_ms = clamp_keydown_ms(ms); }
/* NAV headers (car_set_nav_ms) are not sent inside a session: the turn rules
 * (docs/CAROUSEL-TURNS.md) keep the two ends off each other without carrier
 * sense, and a header was 0.7 s of air on every keydown below 0 dB, and a
 * longer wait on every lost answer, for nothing.  The setters stay, for a
 * station that warns third parties. */
static uint32_t g_nav_ms;
void car_set_nav_ms(uint32_t ms) { g_nav_ms = ms; }

/* Small backlogs on the shortest rung (#384).  A poll names the rung for the
 * whole round, and the best rung for goodput is the wrong one for a short
 * message: a 40-byte request/response went out in one 7.4 s DATAC17 frame
 * where one DATAC3 frame, 3.8 s, holds it.  So each end says in its control
 * frames roughly how much it holds (BL_*, bits 0-1 of byte 13, with bit 2
 * saying it speaks this), and a poll for a small backlog takes the rung, at
 * or below the chosen one, whose round carrying it is shortest.  Bits an
 * older peer leaves zero: it is never asked to do anything new. */
static bool g_short_rung = true;
void car_set_short_rung(bool on) { g_short_rung = on; }

/* Payload compression (#506).  On: a block's payload compresses through
 * the session's stream before its check, and a block whose compression did
 * not pay for itself is stored as it came -- the segment header's bit says
 * which, and the stored path leaves the session stream untouched, so both
 * ends stay in sync.  The peer's decompressor runs one stream per
 * direction, fed in block order, which the window already guarantees.
 * Off frees the streams. */
/* How much of the application's bytes one block may carry when they are
 * compressed (#506).  A compressed block holds more of them than the wire
 * does -- the window counts blocks, so without this the in-flight bytes
 * would fall with the compression and the session would get slower. */
#define CAR_COMP_READ_MAX (8 * CAR_MAX_K * CAR_PIECE)

/* A compressed block is a tag byte (1) and a run of segments, each [length u16 LE]
 * and then that many bytes, car_comp_encode's output (a raw count and the coder's
 * bytes).  CAR_SEG_ROOM is what one segment's coded bytes may fill, its raw count
 * included: 192 is the knee of the cost (3.4-3.7 % more wire bytes than a flush
 * per block on text and an executable, 8 % at 96).  CAR_SEG_MIN is the least room
 * worth a segment: its count, a few coder bytes and the flush. */
#ifndef CAR_SEG_ROOM
#define CAR_SEG_ROOM 192
#endif
#define CAR_SEG_HDR  2
#define CAR_SEG_MIN  12

bool car_set_comp(car_t *c, bool on)
{
    if (!c) return true;
    if (on == c->comp) return true;
    car_comp_free(c->comp_cs);
    c->comp_cs = on ? car_comp_open() : NULL;
    car_comp_free(c->comp_ds);
    c->comp_ds = on ? car_comp_open() : NULL;
    free(c->comp_buf);
    c->comp_buf = NULL; c->comp_len = c->comp_pos = 0;
    free(c->comp_app);
    c->comp_app = NULL;
    if (on) {
        c->comp_buf = malloc(CAR_COMP_READ_MAX);
        c->comp_app = malloc(CAR_COMP_READ_MAX);
        if (!c->comp_buf || !c->comp_app || !c->comp_cs || !c->comp_ds) {
            /* Allocation failed.  The peer took the offer and will compress,
             * so running plain here would hand the host garbage with no error:
             * the session must fail (car_failed), not fall back quietly. */
            free(c->comp_buf); c->comp_buf = NULL;
            free(c->comp_app); c->comp_app = NULL;
            car_comp_free(c->comp_cs); c->comp_cs = NULL;
            car_comp_free(c->comp_ds); c->comp_ds = NULL;
            c->comp = false;
            c->failed = "could not allocate the compression models";
            return false;
        }
    }
    c->comp = on;
    return true;
}
enum { BL_NONE, BL_SMALL, BL_MEDIUM, BL_LARGE };
#define BL_SMALL_BYTES  90    /* one DATAC3 frame's pieces, with the check and a margin */
#define BL_MEDIUM_BYTES 460   /* ...one DATAC1 frame's */
#define SHORT_RUNG_FAILING 0.6 /* a rung delivering less is no place for a small message */
static float g_nav_below_db = 99.0f;
static double g_nav_loss = 0.3;
void car_set_nav_below_db(float db) { g_nav_below_db = db; }
void car_set_nav_loss(double loss) { g_nav_loss = loss; }
bool car_wants_nav(const car_t *c) { (void)c; return false; }
static uint32_t nav_lead(const car_t *c) { (void)c; return 0; }
#define HEAD_MS          (110 + nav_lead(c))
#define TAIL_MS          200
#define GUARD_MS         ARQ_CHANNEL_GUARD_MS
#define ISS_GUARD_MS     ARQ_ISS_POST_ACK_GUARD_MS
#define CHAIN_GAP_MS     ARQ_ACK_DATA_GAP_MS   /* poll -> first burst, one keydown */
/* Between the bursts of a round (utils/burst_train_probe).  With no gap the
 * payload decoder misses bursts after the first: DATAC15 decoded 72/120 at
 * -5 dB AWGN against 120/120 alone, and DATAC3 and QAM16C2 lost frames under
 * fading.  At 100 ms every mode matched isolated bursts, except QAM16C2 on
 * ITU moderate fading, which still lost 6 % (297/360 against 316) and needs
 * 200 ms (324/328).  Gap is airtime: 200 ms everywhere cost up to 7 % on the
 * sim's 8 dB fading channel. */
#define RESEND_RUN       2        /* pieces repeated from the receiver's gap */
#define WINDOW_MARGIN_MS 1000     /* a round that never came: re-poll after this */
#define SENSE_MS         1400     /* after keying, the sender is heard by now */
#define CARRIER_CHECK_MS 250      /* carrier re-checked this often */
#define SENDER_SILENCE_MS 90000   /* sender heard no poll this long: nudge  */
/* The floor.  A real poll every FLOOR_POLL_EVERY rounds gives link adaptation
 * a chance to climb; a sender that heard nothing FLOOR_SILENT_MAX rounds in a
 * row stops streaming and waits to be polled.  A sender that missed the
 * pattern continues this much later than one that heard it, and the
 * receiver's round window allows for it. */
#define FLOOR_POLL_EVERY  4
/* Deep below the floor's exit (ARQ_SNR_MIN_DATAC15_DB) a poll cannot take the
 * session off it, and on air the poll was half the floor's idle air (a 9-15 s
 * gap where a pattern round takes 3.1 s): poll only every FLOOR_POLL_EVERY_DEEP
 * rounds there. */
#define FLOOR_DEEP_DB          3.0f
#define FLOOR_POLL_EVERY_DEEP 12
#define FLOOR_SILENT_MAX  6
/* After an unconfirmed fall-back onto the floor (fell_back): S may have
 * confirmed the rung above and stayed there, deaf to my floor rounds, so
 * after this many silent ones I ask instead (#529; specs/rungs
 * FloorFallback: at most FLOOR_SILENT_FB + 1 rounds sent where S does not
 * listen, against up to 7 at FLOOR_SILENT_MAX).  floor_silent counts every
 * silent floor round since I last heard S, so at 1 a floor that was
 * already silent once means I ask right after the fall-back.  The sim
 * A/B: make -B carousel_bench CC="gcc -DFLOOR_SILENT_FB=6". */
#ifndef FLOOR_SILENT_FB
#define FLOOR_SILENT_FB   1
#endif
#define FLOOR_LATE_MS     9000
#define PATTERN_AIR_MS    640
/* After a pattern above the floor the sender keys later than after a poll:
 * it detects the pattern ~0.25 s after it ends, where a poll is decoded as
 * it ends.  Sensed at SENSE_MS alone, the round had been on the air 0.8 s
 * and its preamble not yet found: on air the receiver took the sender for
 * one that missed the pattern and re-polled over its round. */
/* And an OFDM round is sensed only once its preamble is acquired: at 1 s
 * more, on air, a DATAC3 round at 4.5 dB, which decoded, was still unsensed
 * 1.7 s in.  (Waiting for the round's first frame to decode instead cost the
 * fast rungs a lost poll's worth -- 7.4 s frames on DATAC17 -- in the sim.) */
#define PATTERN_SENSE_EXTRA_MS 2000
/* An MFSK round is answered later than an OFDM one: on the real modems the
 * last frame decoded ~3.7 s after the sender unkeyed, and a pattern keyed
 * after it ended 5.6 s after the round -- past the 5.75 s the sender waited,
 * so it continued on silence over the answer.  And its carrier is found
 * later: a receiver that checked at SENSE_MS saw nothing yet and polled again
 * on top of the round. */
#define FLOOR_ANSWER_MS   4000
#define FLOOR_SENSE_MS    3000
/* Once answers have come, the sender waits for the next one as long as they
 * have been taking, plus this -- never longer than the fixed window.  Fixed,
 * the margin the real modems need cost 5-11 % in the sim, which answers
 * at once, wherever rounds or patterns were lost. */
#define FLOOR_DELAY_MARGIN_MS 2000
/* The peer checks its turn quantum as each round of mine ends; this much
 * before it is due, the next answer may already be its handover. */
#define HANDOVER_SOON_MS      5000

enum { M_DATA, M_POLL, M_REQ, M_STATUS };

/* MFSK is the floor: ~10 dB below DATAC15, at 3 pieces per 13.5 s frame.
 * A session's ladder is its bandwidth's (car_set_bandwidth); both ends hold
 * the same bandwidth once the ACCEPT is through.  BW2300's is the default.
 * BW500's floor is the 500 Hz MFSK (the same frame in 26.2 s) and its top
 * three rungs are 9-carrier modes in DATAC3's 562 Hz; BW2750's top two are
 * 44-carrier modes (125-2812.5 Hz) for radios with a wider transmit
 * passband.  The levels are the same on every ladder: the wire names a
 * level, each end maps it to its session's mode. */
static const int LADDER[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_PSK3, FREEDV_MODE_DATAC3,
    FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2,
    FREEDV_MODE_QAM64C2,
};
/* BW500 has no rung 7: its top is level 6 (BW_TOP, car_max_level_for_bw),
 * and level 7 repeats QAM16N2 only so that every ladder has CAR_NLEVELS
 * entries.  A BW500 session never sends level 7, and a frame that names it
 * there is dropped as over the session's top (decode_ctl). */
static const int LADDER_500[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK_N32,
    FREEDV_MODE_DATAC15, FREEDV_MODE_DATAC4, FREEDV_MODE_DATAC3,
    FREEDV_MODE_DATAN1, FREEDV_MODE_QAM16N1, FREEDV_MODE_QAM16N2,
    FREEDV_MODE_QAM16N2,
};
static const int LADDER_2750[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_PSK3, FREEDV_MODE_DATAC3,
    FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17W, FREEDV_MODE_QAM16C2W,
    FREEDV_MODE_QAM64C2W,
};
/* A wider session connected on the 500 Hz MFSK (arq_call_carrier: the
 * fringe the 1 kHz floor did not reach) keeps it as its floor, under its
 * bandwidth's other rungs: only level 0 differs, so the wire and the
 * mode of every other level are the same. */
static const int LADDER_DEEP[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK_N32,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_PSK3, FREEDV_MODE_DATAC3,
    FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17, FREEDV_MODE_QAM16C2,
    FREEDV_MODE_QAM64C2,
};
static const int LADDER_2750_DEEP[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK_N32,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_PSK3, FREEDV_MODE_DATAC3,
    FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17W, FREEDV_MODE_QAM16C2W,
    FREEDV_MODE_QAM64C2W,
};
/* The FSK ladder (arq:fsk_ladder), BW2300 and BW2750, negotiated at connect
 * (car_set_ladder): MFSK_W4, 16 tones at 125 Hz, at level 2, in the gap
 * between MFSK2K (15.2 B/s raw) and PSK3.  Every rung from PSK3 up moves one
 * level up and the 64-QAM rung goes, so the levels stay 3 bits on the wire.
 * On the HF bench at MPP 0 dB a session was decided by PSK3 surviving one
 * fade: a 2-frame PSK3 round whole, 61-86 s for 1 KiB; one frame lost,
 * 117-147 s.  Through the real modem under CCIR Poor (300 bursts a point)
 * MFSK_W4 carried 27.1 / 23.5 / 16.7 B/s at 0 / -1 / -2 dB SNR3k, MFSK2K 14.9 /
 * 14.8 / 14.6 and PSK3 26.9 / 19.5 / 10.9. */
static const int LADDER_FSK[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_W4, MERCURY_MODE_PSK3,
    FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17,
    FREEDV_MODE_QAM16C2,
};
static const int LADDER_2750_FSK[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_W4, MERCURY_MODE_PSK3,
    FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17W,
    FREEDV_MODE_QAM16C2W,
};
static const int LADDER_DEEP_FSK[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK_N32,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_W4, MERCURY_MODE_PSK3,
    FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17,
    FREEDV_MODE_QAM16C2,
};
static const int LADDER_2750_DEEP_FSK[CAR_NLEVELS] = {
    MERCURY_MODE_MFSK_N32,
    MERCURY_MODE_MFSK_W2, MERCURY_MODE_MFSK_W4, MERCURY_MODE_PSK3,
    FREEDV_MODE_DATAC3, FREEDV_MODE_DATAC1, FREEDV_MODE_DATAC17W,
    FREEDV_MODE_QAM16C2W,
};
/* BW500 has no 2 kHz rungs: its ladder is the same either way. */
static const int *ladder_for_bw(int bw_hz, bool fsk)
{
    if (bw_hz == ARQ_BANDWIDTH_NARROW_HZ) return LADDER_500;
    if (bw_hz == ARQ_BANDWIDTH_TACTICAL_HZ) return fsk ? LADDER_2750_FSK : LADDER_2750;
    return fsk ? LADDER_FSK : LADDER;
}
static const int *ladder_for(int bw_hz, int floor_mode, bool fsk)
{
    if (floor_mode != MERCURY_MODE_MFSK_N32 || bw_hz == ARQ_BANDWIDTH_NARROW_HZ)
        return ladder_for_bw(bw_hz, fsk);
    if (bw_hz == ARQ_BANDWIDTH_TACTICAL_HZ) return fsk ? LADDER_2750_DEEP_FSK : LADDER_2750_DEEP;
    return fsk ? LADDER_DEEP_FSK : LADDER_DEEP;
}
bool car_fsk_ladder(const car_t *c) { return c->ladder && c->ladder[2] == MERCURY_MODE_MFSK_W4; }
static int lmode(const car_t *c, int lv)
{
    return (c->ladder ? c->ladder : LADDER)[lv];
}
/* The highest level the session's ladder has: 6 on BW500, 7 elsewhere. */
static int ladder_top(const car_t *c)
{
    return c->ladder == LADDER_500 ? CAR_NLEVELS - 2 : CAR_NLEVELS - 1;
}

static uint32_t burst_gap_ms(const car_t *c, int lv)
{
    int m = lmode(c, lv);
    /* QAM16C2's 200 ms (utils/burst_train_probe); the 64-QAM rungs share its
     * preamble detector and take the same: 6-frame trains at 200 ms decode
     * as the frames alone (white noise 20 dB 120/120 both; CCIR Good ~24 dB
     * 118/120 against 120/120, QAM64C2W 118/120 both). */
    return m == FREEDV_MODE_QAM16C2 || m == FREEDV_MODE_QAM64C2 || m == FREEDV_MODE_QAM64C2W ||
           mercury_mode_is_mfsk(m) ? 200 : 100;
}
int car_level_mode(int level) { return LADDER[level]; }
int car_bw_level_mode(int bw_hz, int level, bool fsk) { return ladder_for_bw(bw_hz, fsk)[level]; }
int car_session_level_mode(const car_t *c, int level) { return lmode(c, level); }
static bool has_data(const car_t *c);
static bool peer_direction_done(const car_t *c);
static bool peer_direction_unread(const car_t *c);
/* Nothing in flight either way.  The callee: no data of its own, and the
 * caller's all delivered -- its anchors say nothing about that. */
bool car_is_idle(const car_t *c)
{
    return c->master ? c->idle : !has_data(c) && peer_direction_done(c);
}
/* Nothing more to deliver either way: mine retired, or the callee's
 * application gone (has_data), and all the peer opened here -- or, my
 * application having hung up, nothing more of the peer's to wait for
 * (peer_direction_unread).  The caller's idle comes only after its
 * ack and an idle poll; a DISCONNECT that waited for it went 32 s after the
 * application's (sim, Winlink FF/FQ: the B2 client forces the disconnect at
 * 30 s, #384). */
bool car_is_drained(const car_t *c)
{
    return !has_data(c) && (peer_direction_done(c) || peer_direction_unread(c));
}

/* The bytes the car took from the application and not yet delivered: the open
 * blocks', and, with compression on, those read into comp_buf and not yet cut
 * into a block (they are the host's still, as far as BUFFER and the "bytes
 * dropped" warnings go: #803 review). */
static size_t comp_unopened(const car_t *c)
{
    return (c->comp && c->comp_len > c->comp_pos) ? c->comp_len - c->comp_pos : 0;
}

/* The host cleaned its transmit buffer (CLEANTXBUFFER): drop what the car had read
 * from the application into comp_buf and no block has taken.  Those bytes have not
 * reached the model (car_comp_encode and car_comp_absorb consume only what a block
 * carries, and comp_pos advances by exactly that), so dropping them keeps the two
 * models equal.  Returns how many (#803 review). */
size_t car_drop_unopened(car_t *c)
{
    size_t n = comp_unopened(c);
    c->comp_pos = c->comp_len = 0;
    return n;
}

size_t car_tx_inflight(const car_t *c)
{
    size_t n = comp_unopened(c);
    for (int b = 0; b < c->nsb; b++) n += (size_t)c->sb[b].app_len;
    return n;
}

/* ...less the blocks a floor BREAK said are in (stopped).  An estimate, for
 * the host's BUFFER only: at the floor a block is answered by patterns, and a
 * poll that retires it may come minutes after its BREAK, or be lost -- on air,
 * VE4KLM -> K7EK 15 Nov 2026, a 524-byte block was in at 18:03:07 and BUFFER
 * still read 753 at 18:05:21.  Never a retirement: a pattern carries no
 * session (spec risk R5), so the block stays open, and a poll that says
 * otherwise un-stops it (apply_need) and puts it back in this count. */
size_t car_tx_inflight_unstopped(const car_t *c)
{
    size_t n = comp_unopened(c);
    for (int b = 0; b < c->nsb; b++)
        if (!c->sb[b].stopped) n += (size_t)c->sb[b].app_len;
    return n;
}

const char *car_failed(const car_t *c) { return c->failed; }
/* Every block heard of has decoded and passed its check.  Data pieces reach
 * the application as they arrive, ahead of the check (spec: fail closed), so
 * a transfer is verified only when this holds as well. */
bool car_rx_verified(const car_t *c)
{
    for (int o = 0; o < CAR_WIN; o++)
        if (c->rb[o].known && !c->rb[o].done) return false;
    return true;
}
int car_overruns(const car_t *c) { return c->overruns; }

static uint64_t mslot_lo(const car_t *c, const car_mlog_t *l, int i);
static uint64_t mslot_hi(const car_t *c, const car_mlog_t *l, int i);
bool car_slot_reserved(const car_t *m, uint64_t start, uint64_t end)
{
    for (int j = 0; j < m->nmlog; j++)
        for (int i = 0; i <= m->mlog[j].k; i++)
            if (!(m->mlog[j].done & (1u << i)) && start >= mslot_lo(m, &m->mlog[j], i) &&
                end <= mslot_hi(m, &m->mlog[j], i))
                return true;
    return false;
}

/* A block's check: CRC-32 (IEEE) of the session's key, the block's id and K,
 * and its bytes, in the block's last BLOCK_CHECK bytes.  The frame CRC16
 * passes about one bad frame in 65536, and a block is rebuilt from many: one
 * wrong piece -- a corrupt frame that passed, or a frame of an earlier
 * session with the same seed -- and the block fails its check instead of
 * reaching the application.  Room for a MAC once sessions are keyed. */
#define BLOCK_CHECK 4
static uint32_t crc32_step(uint32_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc;
}
static int piece_of(const car_t *c);
static uint32_t block_check(const car_t *c, uint8_t id, int K, const uint8_t (*piece)[CAR_PIECE], int n)
{
    uint8_t h[6] = { (uint8_t)c->io.block_key, (uint8_t)(c->io.block_key >> 8),
                     (uint8_t)(c->io.block_key >> 16), (uint8_t)(c->io.block_key >> 24), id, (uint8_t)K };
    uint32_t crc = crc32_step(0xFFFFFFFFu, h, sizeof h);
    int P = piece_of(c);
    for (int i = 0; n > 0; i++, n -= P)
        crc = crc32_step(crc, piece[i], (size_t)(n < P ? n : P));
    return ~crc;
}

static int level_of_mode(int mode)
{
    /* Either floor.  Only the floors: MFSK2K has its own rung, and the 16-tone
     * MERCURY_MODE_MFSK_N16 (measurement only, never in a session) maps to no
     * level, -1, where it used to count as the floor with any MFSK. */
    if (mode == MERCURY_MODE_MFSK || mode == MERCURY_MODE_MFSK_N32) return 0;
    /* A mode is on one level of every ladder it is on. */
    for (int lv = 0; lv < CAR_NLEVELS; lv++)
        if (LADDER[lv] == mode || LADDER_500[lv] == mode || LADDER_2750[lv] == mode) return lv;
    return -1;
}

/* A frame's level on the session's ladder.  On the FSK ladder a mode's level
 * is its own there (PSK3 is 3, MFSK_W4 2), and a mode it lacks has none. */
static int frame_level(const car_t *c, int mode)
{
    if (!car_fsk_ladder(c)) return level_of_mode(mode);
    if (mode == MERCURY_MODE_MFSK || mode == MERCURY_MODE_MFSK_N32) return 0;
    for (int lv = 1; lv < CAR_NLEVELS; lv++)
        if (c->ladder[lv] == mode) return lv;
    return -1;
}

static int mode_payload(int mode)
{
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    return tm ? tm->payload_bytes : CAR_POLL_BYTES;
}
static uint64_t mode_air(int mode)
{
    const arq_mode_timing_t *tm = arq_protocol_mode_timing(mode);
    return tm ? (uint64_t)(tm->frame_duration_s * 1000.0f + 0.5f) : 4400;
}
static uint64_t level_air(const car_t *c, int lv) { return mode_air(lmode(c, lv)); }

/* ---- the control plane at the floor ----------------------------------------
 * Control frames go on the control mode (DATAC16).  A peer that hears me below
 * it cannot decode them, and then nothing of mine but patterns reaches it: on
 * air (estacao2 -> gateway at 2 %) its sender, deaf to my polls, re-sent the
 * same handover for minutes, or sat waiting while I marked every rung dead.
 *
 * So each end measures the other and reports, in every frame it sends, whether
 * it hears it below the control mode (ctl_deaf, with hysteresis).  To a peer
 * that reports so, control frames go on MFSK, behind a first byte no data
 * frame has (a data frame's low three bits are its slot, at most K_FLOOR,
 * 2: never 7); and an end that is itself
 * control-deaf listens for its peer's control there.  Both ends act on the
 * same bit, so they agree -- a switch on local evidence alone did not, and a
 * peer still on DATAC15 missed the MFSK (sim, cliff:-5 bidir).  Nor on the
 * start rung: level 0 begins at -2 dB, where the control mode still works and
 * a 13.5 s MFSK control frame is pure cost. */
#define CTL_FLOOR_MARK   0x07
/* Silence is evidence too.  When the channel falls below the control mode
 * nothing decodes, so no reading says so: both ends kept the SNR they had,
 * and the caller re-sent its DATAC16 handover every 11 s for 40 minutes
 * while the callee listened (sim, step:10:-12, 50 KB: the floor reached a
 * median 917 s after the step).  So when a keydown of mine ends with nothing
 * of the peer's decoded for SILENT_MS, I take both directions to be below
 * the control mode: my control goes on the floor, where the peer listens
 * after S_FALLBACK_MS of silence, and the first frame either way measures
 * the link again.  At 30 s NVIS, which loses most fast frames to its
 * multipath, went to a floor it did not need (+19 %, sim).  At 90 s it still
 * did both ways: the silence counts my own keydowns, and a receiver whose
 * DATAC17 rounds were all lost moved its control to MFSK while the peer was
 * answering every poll (sim, nvis bidir: 3813 s median, trunk 3451; at 150 s
 * 3347, and the floor 155 s after step:10:-12, where 90 s took 100). */
#define SILENT_MS ((uint64_t)atomic_load(&arq_silence_fallback_s) * 1000)
#define CTL_DEAF_ON_DB   ARQ_SNR_CTL_DEAF_ON_DB    /* arq_protocol.h */
#define CTL_DEAF_OFF_DB  ARQ_SNR_CTL_DEAF_OFF_DB
/* How the peer hears me now: its last reading of me, moved by as much as my
 * reading of it has moved since.  The path's changes are the same both ways
 * even where its levels are not (power, noise at each end), so the offset
 * between the two directions drops out.  NAN when either is unknown. */
static float peer_hears_me_db(const car_t *c)
{
    if (!c->peer_snr_ms || isnan(c->peer_snr_db) || isnan(c->peer_snr_mine) || !c->snr_valid) return NAN;
    /* Only on a reading of mine newer than the peer's: with nothing decoded
     * since, mine is as old as the channel it describes.  Without this, a
     * station that had decoded nothing for 90 s (control at the floor) still
     * read the old +10 dB and kept its control on the control mode, which
     * the peer could no longer hear (sim, step:10:-12: 39 runs in 120 never
     * finished). */
    if (c->snr_ms <= c->peer_snr_ms) return NAN;
    return c->peer_snr_db + (c->snr_ema - c->peer_snr_mine);
}
/* My control goes on the floor while the peer said it hears me below the
 * control mode -- unless the channel has risen since by enough to put it
 * above (peer_hears_me_db).  Only that way: the peer always decodes the
 * control mode, but hears my floor control only where it listens on the
 * floor, which follows its own reading.  In the sim, step:-12:10, the
 * receiver's first poll after the step went on MFSK (13.8 s) where the
 * control mode (4 s) reached the sender.  For good while I transmit only
 * MFSK (CAR_DEAF_MFSK_TX). */
static bool ctl_on_floor(const car_t *c)
{
    if (!c->io.pattern || !c->peer_ctl_deaf) return false;
    if (c->peer_ctl_deaf == CAR_DEAF_MFSK_TX) return true;
    /* A deaf peer whose own reading does not say so went deaf on silence
     * (nothing decoded for SILENT_MS: car_on_tx_done), and that reading is
     * as old as the silence.  Trust the flag: with the reading, a receiver
     * kept its polls on the control mode for a sender that had heard
     * nothing of it in 111 s (sim, step:10:-12 seed 117: 1442 s longer). */
    if (!(c->peer_snr_db < CTL_DEAF_OFF_DB)) return true;
    float db = peer_hears_me_db(c);
    return !(db >= CTL_DEAF_OFF_DB);
}
static bool peer_ctl_on_floor(const car_t *c) { return c->io.pattern && c->ctl_deaf; }
/* The mode of my control frames off the floor: the short control frame to a
 * peer that hears me well, the control mode otherwise.  As ctl_on_floor, by
 * how the peer says it hears me, moved by how I hear it since; a reading not
 * yet moved counts as it was said.  The peer decodes both on its control
 * plane, so nothing tells it which comes. */
#define CTL_FAST_MARGIN_DB 3.0f      /* car_unsensed_round_ms */
static int ctl_mode(const car_t *c)
{
    /* PSKC spans 1300 Hz. Check the negotiated ladder, not the floor:
     * a wide session can also have the 500 Hz MFSK as its fallback. */
    if (c->ladder == LADDER_500) return ARQ_CONTROL_MODE;
    float db = peer_hears_me_db(c);
    if (isnan(db) && c->peer_snr_ms) db = c->peer_snr_db;
    return db >= ARQ_SNR_MIN_CTL_FAST_DB ? ARQ_CONTROL_MODE_FAST : ARQ_CONTROL_MODE;
}
/* The mode of my next control frame.  To a control-deaf peer it is the
 * floor, MFSK -- unless I am the caller and its payload decoder is on a rung
 * (s_prev_lv), where it hears no MFSK: then that rung, behind CTL_FLOOR_MARK all the same.  On air
 * (K7EK -> KG9NI, 7 Dec 2026 20:28Z) KG9NI, deaf to the control mode, asked
 * for a round on PSK3; K7EK's turn quantum was spent, and its MFSK poll for
 * KG9NI's data went unheard. */
static int my_ctl_mode(const car_t *c)
{
    if (!ctl_on_floor(c)) return ctl_mode(c);
    return lmode(c, c->master && c->s_prev_lv > 0 ? c->s_prev_lv : 0);
}
/* The session's piece size (car_t.piece): CAR_PIECE, or CAR_PIECE_FLOOR
 * for a session that starts on the floor (car_start_sender / _receiver).
 * Arrays keep CAR_PIECE-byte rows; a piece uses the first piece_of(c). */
static int piece_of(const car_t *c) { return c->piece ? c->piece : CAR_PIECE; }
static int pieces_per_frame(const car_t *c, int lv) { return (mode_payload(lmode(c, lv)) - FRAME_HDR - SEG_HDR) / piece_of(c); }
/* A rung whose first frame holds an inline poll and still a piece: not the
 * floor, nor DATAC15. */
static bool inline_ok(const car_t *c, int lv)
{
    return lv > 0 && mode_payload(lmode(c, lv)) - FRAME_HDR - INLINE_CTL >= SEG_HDR + CAR_PIECE;
}
/* My next poll with a round rides in the round: on a rung that holds it,
 * and that my last round got an answer on (the peer listens there).  The one
 * test both for the keydown's length and for what goes out: a keydown keyed
 * as "inline" by the length but sent with a control frame first was 3.7 s
 * longer than the slots it was checked against, and ran into S's floor
 * continuation (sim, fade:-5 both ways seed 20). */
static bool inline_poll(const car_t *c)
{
    return c->tx_level > 0 && inline_ok(c, c->tx_level) && c->ok_lv == c->tx_level;
}
/* S learns the end of M's keydown from the frames still to come.
 * The modem queues them in one buffer: no scheduling margin between
 * them. Five margins after the first PSK3 frame put S 2.2 s late,
 * outside M's slot if the rest were lost. Keep M's budgets intact. */
static uint64_t rx_burst_ms(const car_t *c, int lv)
{
    uint32_t ms = !c->master && c->io.burst_ms ? c->io.burst_ms(lmode(c, lv)) : 0;
    return ms ? ms : level_air(c, lv);
}

static uint64_t after_frame_ms(const car_t *c, int lv, int left)
{
    return (uint64_t)left * (burst_gap_ms(c, lv) + rx_burst_ms(c, lv));
}

static uint64_t round_air(const car_t *c, int lv, int n)
{
    return (uint64_t)n * level_air(c, lv) + (uint64_t)(n > 0 ? n - 1 : 0) * burst_gap_ms(c, lv);
}

/* A turn lasts TURN_QUANTUM_MS, but never less than two full rounds on the
 * rung in use: each change of direction costs a control exchange, and at
 * the floor, where a round alone is 28 s, a 30 s turn changed direction
 * every round (sim, fade:-5 both ways: 132 changes, a poll each). */
static int keydown_cap(const car_t *c, int lv);
static int peer_keydown_cap(const car_t *c, int lv);
static int round_n(const car_t *c);
static bool both_ok(const car_t *c, int lv);
static bool offer_both(car_t *c, uint64_t now);
static size_t m_peer_expect(const car_t *c);
static uint64_t turn_quantum(const car_t *c, int lv)
{
    uint64_t two = 2 * round_air(c, lv, keydown_cap(c, lv));
    return two > TURN_QUANTUM_MS ? two : TURN_QUANTUM_MS;
}
static uint64_t turn_cap(const car_t *c, int lv) { return turn_quantum(c, lv) + (TURN_CAP_MS - TURN_QUANTUM_MS); }

/* ---- messages ------------------------------------------------------------ */
typedef struct {
    uint8_t block;       /* mod 16 on the wire; full id after resolution */
    int     K, count, first, pad;
    const uint8_t *pieces;
} seg_t;

typedef struct {
    int      type;
    float    snr_db;      /* CTL: how its sender hears me, dB; NAN: no reading yet */
    uint32_t poll_id;
    int      left;
    bool     unopened;
    uint8_t  hi;          /* mod 16 */
    int      nseg;
    seg_t    seg[CAR_WIN];
    int      level, n, loss16;
    uint8_t  base;        /* mod 16 */
    int      need[CAR_WIN];
    int      gap;         /* first missing data piece of the base block, -1 none */
    bool     has_data;
    int      h_level, h_n;
    uint32_t h_id;
    bool     ctl_deaf;              /* the sender hears me below the control mode */
    int      slot;                  /* DATA: the slot it went in */
    bool     pat_anchor;            /* DATA: ...of a pattern of M's */
    bool     has_ctl;               /* DATA: an inline poll rides in it */
    bool     short_rung;            /* CTL: the sender speaks the backlog hint */
    uint8_t  backlog;               /* CTL: ...and holds about this much (BL_*) */
    uint8_t  ctl[CAR_POLL_BYTES];
    uint64_t inline_end;            /* POLL: inline, its keydown ends then */
    bool     ending;                /* POLL: S's application has hung up (type 3, M_END) */
} msg_t;

/* A control frame's SNR: 6 bits, 1 dB from -24 to +38, 63 for none.  Three
 * bits sit in b[11], two in its low bits, one in b[1]: the rung the field
 * held in 1.9.x took the first three. */
#define SNR_CODE_NONE 63
static int snr_code(float db)
{
    if (isnan(db)) return SNR_CODE_NONE;
    long v = lrintf(db) + 24;
    return v < 0 ? 0 : v > SNR_CODE_NONE - 1 ? SNR_CODE_NONE - 1 : (int)v;
}
static float snr_of_code(int code) { return code == SNR_CODE_NONE ? NAN : (float)(code - 24); }

static void encode_ctl(const msg_t *m, uint8_t *b)
{
    int snr = snr_code(m->snr_db);
    memset(b, 0, CAR_POLL_BYTES);
    int type = m->type == M_POLL ? (m->ending ? 3 : 0) : m->type == M_REQ ? 1 : 2;
    b[0] = (uint8_t)(type << 6 | (m->has_data ? 1 : 0) << 5 | (m->poll_id & 0x0F) << 1 |
                     (m->ctl_deaf ? 1 : 0));
    b[1] = (uint8_t)((m->level & 7) << 5 | (m->n & 0x0F) << 1 | (snr & 1));
    b[2] = (uint8_t)((m->loss16 & 0x0F) << 4 | (m->base & 0x0F));
    uint64_t nb = 0;                          /* 8 x 7 bits, first block high */
    for (int o = 0; o < CAR_WIN; o++)
        nb = nb << 7 | (uint64_t)(m->need[o] == FB_UNSEEN ? 127 : m->need[o] & 0x7F);
    for (int i = 0; i < 7; i++) b[3 + i] = (uint8_t)(nb >> (8 * (6 - i)));
    b[10] = (uint8_t)(m->gap < 0 ? 255 : m->gap);
    b[11] = (uint8_t)((snr >> 3) << 5 | (m->h_level & 7) << 2 | ((snr >> 1) & 3));
    b[12] = (uint8_t)((m->h_n & 0x0F) << 4 | (m->h_id & 0x0F));
    b[13] = (uint8_t)((m->hi & 0x0F) << 4 | (m->unopened ? 1 : 0) << 3 | (m->short_rung ? 1 : 0) << 2 |
                      (m->backlog & 3));
}

/* A control frame: on the control mode, or behind CTL_FLOOR_MARK to a
 * control-deaf peer, on MFSK or on the rung it listens on (my_ctl_mode). */
static void put_ctl(const car_t *c, car_frame_t *f, const msg_t *m)
{
    f->gap_ms = 0;
    if (ctl_on_floor(c)) {
        /* A frame fills its mode: the modem refuses anything shorter (on
         * the real modem a 15-byte MFSK control frame never went out). */
        int mode = my_ctl_mode(c), room = mode_payload(mode);
        memset(f->bytes, 0, (size_t)room);
        f->bytes[0] = CTL_FLOOR_MARK;
        encode_ctl(m, f->bytes + 1);
        f->mode = mode; f->len = room;
    } else {
        encode_ctl(m, f->bytes);
        f->mode = ctl_mode(c); f->len = CAR_POLL_BYTES;
    }
}

/* A control frame on the floor: behind CTL_FLOOR_MARK, a first byte no data
 * frame has (K_FLOOR).  One whose control then fails decode_ctl is a corrupt
 * control frame that passed its CRC, and is dropped: read as data, its control
 * bytes made a segment header and it opened a block that never came. */
static bool floor_marked(const uint8_t *b, size_t len, bool control)
{
    return !control && len >= 1 + CAR_POLL_BYTES && b[0] == CTL_FLOOR_MARK;
}

static bool decode_ctl(const car_t *c, const uint8_t *b, size_t len, msg_t *m)
{
    if (len < CAR_POLL_BYTES) return false;
    memset(m, 0, sizeof(*m));
    int type = b[0] >> 6;
    m->type = type == 0 || type == 3 ? M_POLL : type == 1 ? M_REQ : M_STATUS;
    m->ending = type == 3;
    m->has_data = (b[0] >> 5) & 1;
    m->poll_id = (b[0] >> 1) & 0x0F;
    m->ctl_deaf = b[0] & 1;
    m->level = b[1] >> 5;
    m->n = (b[1] >> 1) & 0x0F;
    m->loss16 = b[2] >> 4;
    m->base = b[2] & 0x0F;
    uint64_t nb = 0;
    for (int i = 0; i < 7; i++) nb = nb << 8 | b[3 + i];
    for (int o = 0; o < CAR_WIN; o++) {
        int v = (int)((nb >> (7 * (CAR_WIN - 1 - o))) & 0x7F);
        m->need[o] = v == 127 ? FB_UNSEEN : v;
    }
    m->gap = b[10] == 255 ? -1 : b[10];
    m->snr_db = snr_of_code((b[11] >> 5) << 3 | (b[11] & 3) << 1 | (b[1] & 1));
    m->h_level = (b[11] >> 2) & 7;
    m->h_n = b[12] >> 4;
    m->h_id = b[12] & 0x0F;
    m->hi = b[13] >> 4;
    m->unopened = (b[13] >> 3) & 1;
    m->short_rung = (b[13] >> 2) & 1;
    m->backlog = b[13] & 3;
    if (m->level > ladder_top(c) || m->h_level > ladder_top(c)) return false;
    /* ...and so do more frames than a keydown on the rung can hold: a poll
     * read with its size flipped had S key five MFSK frames, 72 s, into a
     * slot for one DATAC4 frame (explorer, corrupt byte 7 of an inline poll). */
    if (m->n > peer_keydown_cap(c, m->level) || m->h_n > peer_keydown_cap(c, m->h_level)) return false;
    /* Out-of-range fields mean a corrupt frame that passed its CRC: drop it
     * rather than act on it (spec risk R19). */
    for (int o = 0; o < CAR_WIN; o++)
        if (m->need[o] != FB_UNSEEN && m->need[o] > CAR_MAX_K) return false;
    if (m->gap >= CAR_MAX_K) return false;
    return true;
}

static bool decode_data(const uint8_t *b, size_t len, msg_t *m, int P)
{
    if (len < FRAME_HDR) return false;
    memset(m, 0, sizeof(*m));
    m->type = M_DATA;
    m->left = b[0] >> 4;
    m->unopened = (b[0] >> 3) & 1;
    m->slot = b[0] & 7;
    m->poll_id = b[1] >> 4;
    m->hi = b[1] & 0x0F;
    if (len >= FRAME_HDR + SEG_HDR) {
        m->ctl_deaf = b[FRAME_HDR + SEG_HDR - 1] & 1;
        m->pat_anchor = (b[FRAME_HDR + SEG_HDR - 1] >> 1) & 1;
    }
    size_t pos = FRAME_HDR;
    if (len >= FRAME_HDR + INLINE_CTL && ((b[pos] << 8 | b[pos + 1]) >> 5 & 0x7F) == CTL_SEG_K1) {
        m->has_ctl = true;
        memcpy(m->ctl, b + pos + SEG_HDR, CAR_POLL_BYTES);
        pos += INLINE_CTL;
    }
    while (pos + SEG_HDR <= len && m->nseg < CAR_WIN) {
        uint32_t h = (uint32_t)b[pos] << 24 | (uint32_t)b[pos + 1] << 16 | (uint32_t)b[pos + 2] << 8 | b[pos + 3];
        seg_t *g = &m->seg[m->nseg];
        g->block = (uint8_t)(h >> 28);
        g->K = (int)((h >> 21) & 0x7F) + 1;
        g->count = (int)((h >> 15) & 0x3F);
        g->first = (int)((h >> 7) & 0xFF);
        g->pad = (int)((h >> 2) & 0x1F);
        if (!g->count) break;
        pos += SEG_HDR;
        if (g->K > CAR_MAX_K || g->pad >= P || pos + (size_t)g->count * P > len) return false;
        g->pieces = b + pos;
        pos += (size_t)g->count * P;
        m->nseg++;
    }
    return true;
}

/* A data frame's room past its segments.  Left zero, it puts one symbol on
 * every carrier: the OFDM frame turns into clipped peaks, sends less power at
 * the same peak, and its SNR estimate reads low.  On the bench (2026-11-26/27)
 * a lone, mostly empty DATAC17W frame read 11.9 dB where full ones read 15.0,
 * and QAM16C2W 12.8 against 16.0.  On white noise at 15 dB a 2-byte frame
 * read 12.2 against 14.8 (DATAC17W), and needed 2.7 dB more SNR to decode.
 * So the room is filled with bytes that look random, after one zero segment
 * header: the parse stops there (count 0), as it always has at zeros.  The
 * fill is a fixed function of the byte's place in the frame, so a frame resent
 * whole is the same frame (HARQ combines the copies). */
static void fill_room(uint8_t *b, int pos, int room)
{
    if (room - pos >= SEG_HDR) pos += SEG_HDR;
    for (uint32_t i = (uint32_t)pos; i < (uint32_t)room; i++) {
        uint32_t x = i * 0x9E3779B1u;            /* a fixed hash of the index */
        x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12;
        b[i] = (uint8_t)(x >> 8);
    }
}

static void put_seg_hdr(uint8_t *p, const car_sblock_t *s, int count, int first, int P)
{
    int pad = s->K * P - s->len;
    uint32_t h = (uint32_t)(s->id & 0x0F) << 28 | (uint32_t)(s->K - 1) << 21 |
                 (uint32_t)count << 15 | (uint32_t)(first & 0xFF) << 7 | (uint32_t)pad << 2;
    p[0] = (uint8_t)(h >> 24); p[1] = (uint8_t)(h >> 16); p[2] = (uint8_t)(h >> 8); p[3] = (uint8_t)h;
}

/* A block id sent mod 16, as the full id nearest the window base. */
static uint8_t resolve16(uint8_t base, int v4)
{
    int d = (v4 - base) & 0x0F;
    if (d >= 8) d -= 16;
    return (uint8_t)(base + d);
}

static void car_trace(const car_t *c, const char *fmt, ...)
{
    if (!c->io.trace) return;
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    c->io.trace(c->io.ctx, line);
}

/* ---- timers and the medium ----------------------------------------------- */
static void arm(car_t *c, int t, uint64_t at) { c->deadline[t] = at ? at : 1; }

uint64_t car_next_deadline(const car_t *c)
{
    uint64_t d = UINT64_MAX;
    for (int t = 0; t < CAR_NTIMERS; t++)
        if (c->deadline[t] && c->deadline[t] < d) d = c->deadline[t];
    return d;
}

static int peer_keyed(car_t *c, uint64_t now)
{
    int k = c->io.peer_keyed ? c->io.peer_keyed(c->io.ctx) : 0;
    if (k) c->last_carrier_ms = now;
    return k;
}

/* The log's words for a CAR_KEYED_* sign: "the channel is busy" read as the
 * busy detector, which is off by default (on air 2026-10-21: an 11.5 s hold
 * that was a caught preamble). */
static const char *keyed_why(int k)
{
    switch (k) {
    case CAR_KEYED_PREAMBLE: return "a frame's preamble was caught, held for its airtime";
    case CAR_KEYED_NAV:      return "the peer's NAV header";
    case CAR_KEYED_BUSY:     return "the busy detector";
    default:                 return "a decoder is in sync on a frame";
    }
}

/* Why a planned keydown is waiting, said once per hold: a log that shows
 * "polling the peer" and then nothing for a minute reads as a hang (#384).
 * Not the carrier of an ordinary turnaround: only a hold past HELD_SAY_MS. */
#define HELD_SAY_MS 2000
enum { HELD_NONE, HELD_SLOTS, HELD_CARRIER, HELD_CARRIER_SAID };
static void note_held(car_t *c, int why, int keyed, uint64_t now, uint64_t ms)
{
    if (why == HELD_SLOTS) {
        if (c->held != HELD_SLOTS && ms >= HELD_SAY_MS)
            car_trace(c, "tx: held %llu ms, clear of the peer's slots", (unsigned long long)ms);
        c->held = HELD_SLOTS;
        return;
    }
    if (c->held != HELD_CARRIER && c->held != HELD_CARRIER_SAID) {
        c->held = HELD_CARRIER;
        c->held_since = now;
    } else if (c->held == HELD_CARRIER && now - c->held_since >= HELD_SAY_MS) {
        c->held = HELD_CARRIER_SAID;
        car_trace(c, "tx: held %llu ms so far: %s", (unsigned long long)(now - c->held_since), keyed_why(keyed));
    }
}

/* The longest a *reservation* holds my planned keydown: longer than any
 * keydown, mine or the peer's, with its guard.  A caught preamble reserves
 * its frame's airtime (26.2 s on MFSK500) and a NAV header its keydown, and
 * each new false one renews it: on air (N3JXB-VE4KLM, 2026-11-16, MFSK500)
 * QRM kept "a frame's preamble was caught" for 116 s after the peer's slots
 * were over, and the lost-peer watchdog ended the session before I keyed
 * again.  Past the cap a reservation alone is not the peer -- it keys only in
 * the slots m_free_from() already keeps clear of, and the turn rules need no
 * carrier sense (specs/turns) -- so I key.  A live sign -- a decoder in sync
 * now, the busy detector -- still holds me as long as it lasts: I do not key
 * over a signal I sense, only into a gap of one (#607 review). */
#define CARRIER_HOLD_MAX_MS (MAX_KEYDOWN_MS + GUARD_MS)

/* Listen before talk: true (and the timer re-armed) when we must wait for the
 * peer to be off the air for a guard. */
static bool defer_if_busy(car_t *c, int t, uint64_t now)
{
    if (c->tx_busy) { arm(c, t, now + CARRIER_CHECK_MS); return true; }
    int k = peer_keyed(c, now);
    bool holding = c->held == HELD_CARRIER || c->held == HELD_CARRIER_SAID;
    bool reserved = k == CAR_KEYED_PREAMBLE || k == CAR_KEYED_NAV;
    if (reserved && holding && now - c->held_since >= CARRIER_HOLD_MAX_MS) {
        car_trace(c, "tx: held %llu ms, longer than any keydown, and still only by a reservation "
                  "(%s), nothing live -- not the peer: keying anyway",
                  (unsigned long long)(now - c->held_since), keyed_why(k));
        return false;
    }
    if (k) {
        note_held(c, HELD_CARRIER, k, now, 0);
        arm(c, t, now + CARRIER_CHECK_MS);
        return true;
    }
    if (c->last_carrier_ms && now < c->last_carrier_ms + GUARD_MS) {
        arm(c, t, c->last_carrier_ms + GUARD_MS);
        return true;
    }
    return false;
}

static void keydown(car_t *c, car_frame_t *fr, int n)
{
    /* M checked this keydown against S's slots at a length (FreeFor); one
     * that comes out longer can run into a slot.  Never, by construction --
     * a keydown planned with an inline poll and sent with a control frame
     * did, once (sim, fade:-5 both ways seed 20). */
    if (c->master && c->kd_allowed) {
        uint64_t len = 110 + nav_lead(c) + TAIL_MS;
        for (int i = 0; i < n; i++) len += mode_air(fr[i].mode) + (i ? fr[i].gap_ms : 0);
        if (len > c->kd_allowed) {
            c->overruns++;
            car_trace(c, "BUG: keydown %llu ms, checked at %llu", (unsigned long long)len,
                      (unsigned long long)c->kd_allowed);
        }
        c->kd_allowed = 0;
    }
    c->tx_busy = true;
    c->io.keydown(c->io.ctx, fr, n);
}

static void bind_rx(car_t *c, int lv)
{
    c->rx_level = lv;
    if (c->io.bind_rx) c->io.bind_rx(c->io.ctx, lmode(c, lv));
}

/* ---- sender --------------------------------------------------------------- *
 * One block per round held a round to ~2.3 KB, so on a fast mode every two or
 * three frames paid a whole turnaround.  Bigger pieces would have fixed that,
 * but a block cut for a fast mode does not fit a slow one: on a drop of two
 * rungs it had to be re-encoded and its progress was lost, which left runs
 * unfinished.  Instead a round carries up to CAR_WIN blocks, each of small
 * pieces that fit every mode, and the poll reports what each still needs. */
/* The application's bytes not yet in a block: still with the application, and,
 * with compression on, those the car has already read into its own buffer
 * (#506) -- the backlog hint and the frames a keydown asks for must see them,
 * or a transfer reads as empty the moment its first block is opened. */
static size_t app_pending(const car_t *c)
{
    size_t b = c->io.tx_pending ? c->io.tx_pending(c->io.ctx) : 0;
    if (c->comp && c->comp_len > c->comp_pos) b += c->comp_len - c->comp_pos;
    return b;
}

static bool has_data(const car_t *c)
{
    /* The callee's application has hung up: what I still hold has no reader,
     * and the M_END that said so named every block it did read (fill_poll).
     * Repeated on, it took the turns of the callee's own last data. */
    if (car_peer_ending(c)) return false;
    if (c->nsb > 0) return true;
    if (c->comp && c->comp_len > c->comp_pos) return true;   /* #506: in the car's buffer */
    return c->io.tx_pending && c->io.tx_pending(c->io.ctx) > 0;
}

static bool unopened(const car_t *c)
{
    /* The application's bytes waiting in the car's buffer (#506) count as
     * unopened: they are read out of the application already, so the
     * application has nothing pending, but a block is still owed. */
    if (c->comp && c->comp_len > c->comp_pos) return true;
    return c->io.tx_pending && c->io.tx_pending(c->io.ctx) > 0;
}

/* A block is cut to about BLOCK_AIR_MS of airtime on the rung it is first
 * sent on (at least 8 pieces, at most CAR_MAX_K).  A lost data piece is only
 * made good once the whole block's data has gone out and repair follows, and
 * in-order delivery waits for it: a 96-piece block on DATAC15 (one piece a
 * frame, 7 minutes of airtime) stalled the stream for minutes.  Sizing by the
 * poll's early one-frame rounds instead cut 10-piece blocks on DATAC3, and
 * every other frame paid a second segment header (cliff 3 dB, 8 % slower). */
#define BLOCK_MIN_K  8
#ifndef BLOCK_AIR_MS
#define BLOCK_AIR_MS 60000
#endif
static int block_k_for(const car_t *c, int lv)
{
    int frames = (int)((BLOCK_AIR_MS + level_air(c, lv) - 1) / level_air(c, lv));
    int k = frames * pieces_per_frame(c, lv);
    return k < BLOCK_MIN_K ? BLOCK_MIN_K : k > CAR_MAX_K ? CAR_MAX_K : k;
}

static void open_block(car_t *c, int max_k)
{
    int P = piece_of(c);
    uint8_t buf[CAR_MAX_K * CAR_PIECE];
    size_t len, plen = 0;
    const uint8_t *pay = NULL;
    size_t app_len = 0;              /* the application's bytes this block carries */

    if (c->comp) {
        /* The application's bytes wait in the car's buffer until they fill a
         * block: a compressed block holds many of them, and the window
         * counts blocks -- read one block's worth and the in-flight bytes
         * would fall with the compression. */
        /* Topped up before every block: refilled only once empty, the last
         * block of each read went out with the few bytes left of it while more
         * waited behind (#841 review). */
        size_t avail = c->comp_len - c->comp_pos;
        if (c->comp_pos) memmove(c->comp_buf, c->comp_buf + c->comp_pos, avail);
        c->comp_pos = 0;
        if (avail < CAR_COMP_READ_MAX)
            avail += c->io.tx_read(c->io.ctx, c->comp_buf + avail, CAR_COMP_READ_MAX - avail);
        c->comp_len = avail;
        if (!avail) return;
        const uint8_t *app = c->comp_buf;
        /* The block's room past its tag byte.  The model encodes as many of
         * the queued bytes as fill it -- whatever the ratio, with no trial
         * and no estimate: a window sized to the stored bytes left a text
         * block 40 % full, and one sized to a guessed ratio can overshoot,
         * and an overshoot cannot be undone (the model has consumed the
         * bytes).  The block then goes compressed or stored, whichever
         * carries more of them (car_comp_wins): what the coder made of the
         * bytes is the measure of whether they compress. */
        size_t room = (size_t)max_k * P - BLOCK_CHECK - 1;
        uint8_t enc[CAR_MAX_K * CAR_PIECE];
        size_t used = 0, clen = 0;     /* clen: the segments' bytes, lengths included */
        /* The coded bytes go out as a run of SEGMENTS, each its own flush of the
         * range coder, [length u16][raw count u16, coder bytes]: the receiver
         * decodes and delivers a segment as soon as its bytes have arrived in
         * order, as it streams a stored block, instead of waiting for the whole
         * block -- on a weak link a block is ~60 s of airtime and a repair round
         * after it, and the application sat silent past NNCP's 120 s (#803
         * review).  The model carries across segments, so both ends' models stay
         * equal; only the coder restarts, which costs ~3.5 % of the wire bytes at
         * CAR_SEG_ROOM. */
        while (used < avail) {
            size_t left = room - clen;
            if (left < CAR_SEG_HDR + CAR_SEG_MIN) break;
            size_t cap = left - CAR_SEG_HDR < CAR_SEG_ROOM ? left - CAR_SEG_HDR : CAR_SEG_ROOM, u = 0;
            size_t cl = car_comp_encode(c->comp_cs, app + used, avail - used, enc + clen + CAR_SEG_HDR, cap, &u);
            if (cl == (size_t)-1) {  /* the encoder overran: cannot happen, and cannot be undone */
                if (!c->failed) c->failed = "the compression encoder overran its block";
                c->comp_pos = c->comp_len;   /* nothing more to open: no spin */
                return;
            }
            if (!u) break;
            enc[clen] = (uint8_t)cl; enc[clen + 1] = (uint8_t)(cl >> 8);
            clen += CAR_SEG_HDR + cl;
            used += u;
        }
        size_t raw = avail < room ? avail : room;   /* what the block holds stored */
        if (car_comp_wins(used, clen, raw)) {
            buf[0] = 1;
            memcpy(buf + 1, enc, clen);
            plen = clen + 1;
        } else {                     /* stored, and full: the model takes the rest too */
            car_comp_absorb(c->comp_cs, app + used, raw - used);
            used = raw;
            buf[0] = 0;
            memcpy(buf + 1, app, used);
            plen = used + 1;
        }
        pay = buf;
        app_len = used;
        c->comp_pos += used;
    } else {
        len = c->io.tx_read(c->io.ctx, buf, (size_t)max_k * P - BLOCK_CHECK);
        if (!len) return;
        size_t app = c->io.tx_read_app ? c->io.tx_read_app(c->io.ctx) : 0;
        pay = buf; plen = len; app_len = app ? app : len;
    }

    car_sblock_t *s = &c->sb[c->nsb++];
    s->id = c->next_blk_id++;
    s->app_len = (int)app_len;
    s->len = (int)plen + BLOCK_CHECK;
    s->K = (s->len + P - 1) / P;
    s->next = 0;
    s->need = s->K;
    s->resend = -1;
    s->sent = 0;
    s->stopped = false;
    memset(s->data, 0, sizeof(s->data));
    for (size_t o = 0; o < plen; o++) s->data[o / P][o % P] = pay[o];   /* rows of P */
    size_t wlen = plen;
    uint32_t chk = block_check(c, s->id, s->K, (const uint8_t (*)[CAR_PIECE])s->data, (int)wlen);
    for (int i = 0; i < BLOCK_CHECK; i++, wlen++)
        s->data[wlen / P][wlen % P] = (uint8_t)(chk >> (8 * i));
}

static void piece_bytes(const car_sblock_t *s, int idx, uint8_t *out, int P)
{
    if (idx < s->K) { memcpy(out, s->data[idx], (size_t)P); return; }
    const uint8_t *d[CAR_MAX_K];
    for (int i = 0; i < s->K; i++) d[i] = s->data[i];
    rs_encode_repair(s->K, (size_t)P, d, idx - s->K, out);
}

/* A poll's view of my blocks: retire the delivered ones.  Ids travel mod 16;
 * every open block lies within CAR_WIN of the receiver's base. */
static void apply_need(car_t *c, const msg_t *m)
{
    int keep = 0;
    size_t retired = 0;
    for (int b = 0; b < c->nsb; b++) {
        int off = (c->sb[b].id - m->base) & 0x0F;
        int need;
        if (off >= CAR_WIN)                need = 0;   /* behind the base: delivered */
        else if (m->need[off] == FB_UNSEEN) need = c->sb[b].K;
        else                               need = m->need[off];
        if (need == 0) { retired += (size_t)c->sb[b].app_len; continue; }
        c->sb[b].need = need;
        c->sb[b].stopped = false;             /* a BREAK it contradicts was not the receiver's */
        c->sb[b].resend = off == 0 && m->gap >= 0 && m->gap < c->sb[b].K ? m->gap : -1;
        if (keep != b) c->sb[keep] = c->sb[b];
        keep++;
    }
    c->nsb = keep;
    if (retired && c->io.tx_confirmed) c->io.tx_confirmed(c->io.ctx, retired);
}

/* Build a round of at most n frames on level lv, answering poll_id, into
 * fr[].  Returns the frame count (0: nothing to send). */
static int build_round(car_t *c, int lv, int n, uint32_t poll_id, car_frame_t *fr, int reserve0)
{
    int P = piece_of(c);
    /* Open blocks span fewer than CAR_WIN ids from the oldest unconfirmed
     * one, not merely number fewer than CAR_WIN: ids travel mod 16, and a
     * block 8 or more ahead of the receiver's base reads as behind it.
     * Blocks complete out of order, and with small blocks the span outgrew
     * the window -- a poll then retired a block that was never delivered, and
     * the session stalled with data undelivered. */
    /* Blocks are opened only as this round needs them, so each is cut for
     * the rung it first goes out on.  Filling the whole window up front cut
     * eight DATAC15-sized blocks at a low-SNR start, and after the climb they
     * rode DATAC3 frames with extra segment headers (cliff 3 dB, 8 % slower). */
    double margin = c->tx_loss * 1.3 + 0.05;
    int ppf = pieces_per_frame(c, lv);
    int queued = 0;
    /* At the floor a round carries only the oldest block, so a BREAK -- "the
     * block you are on is delivered" -- can only mean that one. */
    bool floor = lv == 0 && c->io.pattern;
    int live = 0;                             /* the oldest block no BREAK stopped */
    while (live < c->nsb && c->sb[live].stopped) live++;
    for (int b = 0; b < c->nsb; b++) queued += (int)ceil(c->sb[b].need * (1.0 + margin));
    /* A failed car opens no block: one that could not allocate its compression
     * models would key plain blocks at a peer that reads them as compressed
     * (#803 review). */
    while (!c->failed && queued < n * ppf && c->nsb < CAR_WIN && unopened(c) && !(floor && live < c->nsb) &&
           (c->nsb == 0 || (uint8_t)(c->next_blk_id - c->sb[0].id) < CAR_WIN))
    {
        /* No block opens when there turns out to be nothing to read: the host's
         * CLEANTXBUFFER can empty the queue between unopened() and the read. */
        int had = c->nsb;
        open_block(c, block_k_for(c, lv));
        if (c->nsb == had) break;
        queued += (int)ceil(c->sb[c->nsb - 1].need * (1.0 + margin));
    }
    if (!c->nsb || n < 1) return 0;
    for (int b = 0; b < c->nsb; b++) c->sb[b].round_sent = 0;
    int nsb_all = c->nsb;
    /* A floor round carries one block: the oldest a BREAK has not stopped,
     * or, every one stopped, repair for the oldest until a poll retires them
     * -- or says one is still needed after all.  It goes in slot 0 for the
     * round and back after. */
    int fb = 0;
    if (floor) {
        live = 0;
        while (live < c->nsb && c->sb[live].stopped) live++;
        fb = live < c->nsb ? live : 0;
        if (fb) { car_sblock_t t = c->sb[0]; c->sb[0] = c->sb[fb]; c->sb[fb] = t; }
        c->nsb = 1; c->floor_blk = c->sb[0].id;
    }
    int mode = lmode(c, lv);
    int room = mode_payload(mode);

    /* What each open block still needs, with a margin for the loss seen. */
    int want[CAR_WIN], want_total = 0;
    for (int b = 0; b < c->nsb; b++) {
        want[b] = (int)ceil(c->sb[b].need * (1.0 + margin));
        want_total += want[b];
    }
    int frames = (want_total + ppf - 1) / ppf;
    if (frames > n) frames = n;
    if (frames < 1) frames = 1;

    int nf = 0, b = 0;
    while (nf < frames) {
        car_frame_t *x = &fr[nf];
        memset(x->bytes, 0, (size_t)room);
        x->mode = mode; x->len = (size_t)room;
        x->gap_ms = nf ? burst_gap_ms(c, lv) : 0;
        int pos = FRAME_HDR + (nf ? 0 : reserve0), nseg = 0;
        uint8_t last_block = 0;
        /* The piece the receiver's in-order stream waits for goes first, so
         * the stream advances every round trip instead of waiting for the
         * block to decode -- 1.9.x's stop-and-wait delivered every frame at
         * once, and waiting for whole blocks left NNCP silent past its 120 s limit on
         * most low-SNR runs.  It and the next piece; duplicates cost nothing
         * but airtime. */
        for (int r = 0; nf == 0 && r < c->nsb; r++) {
            car_sblock_t *s = &c->sb[r];
            if (s->resend < 0) continue;
            int count = s->K - s->resend < RESEND_RUN ? s->K - s->resend : RESEND_RUN;
            if (room - pos < SEG_HDR + count * P) break;
            put_seg_hdr(x->bytes + pos, s, count, s->resend, P);
            pos += SEG_HDR;
            for (int i = 0; i < count; i++, pos += P)
                piece_bytes(s, s->resend + i, x->bytes + pos, P);
            /* The requested gap can reach data we have not sent yet.
             * Count that suffix once, or later rounds send it again as
             * new and a pattern ACK can strand the head block. */
            int end = s->resend + count;
            if (s->sent == s->next && s->resend <= s->next && s->next < end) {
                int fresh = end - s->next;
                s->next = s->sent = end;
                s->round_sent += fresh;
                want[r] -= fresh;
            }
            s->resend = -1;
            nseg++;
            break;
        }
        /* Fill the frame oldest block first; a block's pieces go on past its
         * want (as extra repair) only when nothing else is left to send. */
        while (room - pos >= SEG_HDR + P && nseg < CAR_WIN) {
            while (b < c->nsb && want[b] <= 0) b++;
            int bb = b;
            if (bb >= c->nsb) {
                /* every want met: top the frame up with repair for the oldest */
                bb = 0;
                if (nseg && last_block == c->sb[0].id) break;
            }
            car_sblock_t *s = &c->sb[bb];
            int hdr = pos, count = 0, first = s->next;
            pos += SEG_HDR;
            while (room - pos >= P && count < 63 && (bb != b || want[bb] > 0)) {
                piece_bytes(s, s->next, x->bytes + pos, P);
                s->next = (s->next + 1) % RS_MAX_PIECES;   /* data, repair, then wrap */
                if (s->sent < RS_MAX_PIECES) s->sent++;
                s->round_sent++;                   /* not the resent gap pieces: repeats */
                pos += P;
                count++;
                if (bb == b) want[bb]--;
            }
            put_seg_hdr(x->bytes + hdr, s, count, first, P);
            last_block = s->id;
            nseg++;
            if (bb != b) break;
        }
        fill_room(x->bytes, pos, room);
        nf++;
        while (b < c->nsb && want[b] <= 0) b++;
        if (b >= c->nsb) break;                  /* all wants met */
    }
    c->nsb = nsb_all;
    if (fb) { car_sblock_t t = c->sb[0]; c->sb[0] = c->sb[fb]; c->sb[fb] = t; }
    for (int i = 0; i < nf; i++) {
        fr[i].bytes[0] = (uint8_t)((nf - 1 - i) << 4 | (unopened(c) ? 1 : 0) << 3 | (c->tx_slot & 7));
        fr[i].bytes[1] = (uint8_t)((poll_id & 0x0F) << 4 | ((c->next_blk_id - 1) & 0x0F));
        if (c->ctl_deaf) fr[i].bytes[FRAME_HDR + SEG_HDR - 1] |= 1;
        if (c->tx_pat_anchor) fr[i].bytes[FRAME_HDR + SEG_HDR - 1] |= 2;
    }
    return nf;
}

static int keydown_cap(const car_t *c, int lv);

/* ---- link adaptation: goodput, measured per level ------------------------ *
 * With erasure coding every piece received is useful, so a level's goodput is
 * its raw rate times the fraction that gets through.  Flat loss hits every
 * mode alike, so the fastest wins; past a cliff a mode delivers nothing and
 * drops out by itself.  Above the best, the first rung that COULD beat it (its
 * raw rate exceeds the best's measured goodput) is probed with a one-frame
 * round when it has never been measured or its measurement is stale -- a probe
 * costs one frame, a wrong climb costs a round.  Only rungs that could win:
 * the ladder is not monotonic in rate (DATAC4 is below DATAC15), and probing
 * only the next rung stranded the sender under it.  The receiver runs this, on
 * what it received. */
#define PROBE_UP_DELIVERY 0.5   /* the best must deliver this well to probe above it */
#define PROBE_EVERY   8     /* polls before a measured rung is re-probed...  */
#define DEAD_PROBE_MS     60000   /* a dead rung is re-probed after this...  */
#define DEAD_PROBE_MAX_MS 480000  /* ...doubling to at most this             */
#define LV_DECAY      0.8   /* per measured round: memory of ~5 frames */
#define DEAD_RUN      4     /* consecutive frames lost, none delivered: dead */

static double level_rate(const car_t *c, int lv)   /* raw piece bytes per ms of airtime */
{
    return (double)(pieces_per_frame(c, lv) * piece_of(c)) / (double)level_air(c, lv);
}

/* Delivery estimated from frame counts, not from single rounds: at 25 % flat
 * loss a quarter of one-frame probes vanish whole, and judging a level on one
 * of them condemned a working mode.
 *
 * One estimator cannot both explore and avoid dead modes when raw rates span
 * 60x: an optimistic prior kept a dead QAM16C2 outscoring a working DATAC3 on
 * the cliff for 100+ rounds, and a pessimistic one never climbed on a clean
 * channel.  So the two jobs are split, using what HF modes guarantee -- a
 * faster mode needs more SNR, so above a dead mode everything is dead too:
 *   - dead is a hard verdict: DEAD_RUN frames lost in a row with nothing
 *     delivered (0.4 % by chance at 25 % flat loss; a decayed-sum test fired
 *     on flat-loss runs and froze working modes out).  The lowest dead level
 *     is a ceiling nothing at or above is chosen from, re-probed with backoff;
 *   - below it, selection uses (lost + 1/2) / (sent + 2), optimistic enough to
 *     climb, and the earned round size bounds what any trial can cost. */
static float level_min_db(const car_t *c, int lv);
static bool level_marginal(const car_t *c, int lv);

/* A rung the SNR supports with room to spare gets the benefit of the doubt:
 * (lost + 1/2) / (sent + 2), so a clean link climbs on the first probe.  One
 * within SNR_GATE_DB of its threshold has to earn it: (sent - lost) / (sent +
 * 1).  With the optimistic prior everywhere, DATAC1 at 3 dB (threshold 3)
 * that had lost both its frames still outscored a DATAC3 delivering all of
 * its own, and every such choice was a round of airtime that delivered
 * nothing. */
static double level_delivery(const car_t *c, int lv)
{
    if (level_marginal(c, lv))
        return (c->rung[lv].sent - c->rung[lv].lost) / (c->rung[lv].sent + 1.0);
    return 1.0 - (c->rung[lv].lost + 0.5) / (c->rung[lv].sent + 2.0);
}

/* Near its SNR threshold two lost frames in a row are enough: the SNR already
 * doubts the rung, and each loss costs a round.  But never fewer than a run
 * that would be unlikely (DEAD_P) at the delivery the rung showed while it
 * delivered: on NVIS DATAC3 delivers ~30 % of frames, a whole 7-frame round
 * of it is lost 6 % of the time, and each such round declared it dead and
 * sent the session to DATAC4 and the floor (sim, nvis seed 2: 2975 s, where
 * staying on DATAC3 takes ~1800). */
#define DEAD_P 0.02
/* Dark: two rounds in a row with nothing of the peer at all, each asked
 * again.  The SNR is as old as the last frame then, and so is what a rung
 * delivered: two losses make a rung dead, as near its threshold, whatever it
 * delivered before.  On air (NW8L, IONOS MPP, +5 -> -5 dB within a session,
 * 1.9.22) the receiver read 4.2 dB throughout and polled seven DATAC3 frames
 * at a time; each dark round scored one loss, four made DATAC3 dead, and that
 * took 230 s -- the lost-peer watchdog ended the session 7 s after the poll
 * went to the floor.  Sim, 100 seeds each: nvis bidir 56 -> 58 done, +5 %
 * bytes, 240 s silences 20 -> 12; step:5:-5:60 bidir 79 -> 84 done;
 * awgn:0.25 bidir +1.5 % time; the rest unchanged.  Going to the floor
 * outright once dark was faster on the step, but on NVIS the floor kept the
 * session (nvis bidir, 30 seeds: 20 done -> 9). */
#define DARK_ROUNDS 2
#define SILENT_ASKED 1     /* silent_polls bit 0: this round's poll asked again */
#define SILENT_ROUND 2     /* ...and each dark round scored adds this; hearing the peer clears it */
static bool level_dark(const car_t *c)
{
    return c->silent_polls >= DARK_ROUNDS * SILENT_ROUND;
}

/* Anything of the peer: a frame, a control, a pattern.  Ends a dark run;
 * this round's ask-again bit stays. */
static void peer_heard(car_t *c, uint64_t now)
{
    c->heard_ms = now;
    c->silent_polls &= SILENT_ASKED;
}

static bool level_dead(const car_t *c, int lv)
{
    if (level_dark(c)) return c->rung[lv].dead_run >= 2;
    int run = level_marginal(c, lv) ? 2 : DEAD_RUN;
    double p = c->rung[lv].p_ok;
    if (p > 0.0) {
        if (p > 0.95) p = 0.95;
        int need = (int)ceil(log(DEAD_P) / log(1.0 - p));
        if (need > run) run = need;
    }
    return c->rung[lv].dead_run >= run;
}

static void measure_level(car_t *c, int lv, int frames, double loss, uint64_t now)
{
    c->rung[lv].sent = LV_DECAY * c->rung[lv].sent + frames;
    c->rung[lv].lost = LV_DECAY * c->rung[lv].lost + frames * loss;
    if (loss >= 1.0) c->rung[lv].dead_run += frames;
    else {
        c->rung[lv].dead_run = 0;
        c->rung[lv].p_ok = 1.0 - c->rung[lv].lost / c->rung[lv].sent;   /* what it delivers */
    }
    if (loss >= 0.5) c->rung[lv].probe_fails++;
    else             c->rung[lv].probe_fails = 0;
    c->rung[lv].rounds++;
    c->rung[lv].round_at = ++c->polls;
    c->rung[lv].probe_at = now;
    if (loss >= 0.9)
        c->rung[lv].backoff_ms = !c->rung[lv].backoff_ms ? DEAD_PROBE_MS
                             : c->rung[lv].backoff_ms * 2 > DEAD_PROBE_MAX_MS ? DEAD_PROBE_MAX_MS
                             : c->rung[lv].backoff_ms * 2;
    else
        c->rung[lv].backoff_ms = 0;
}

/* May this level be chosen?  Not if it is dead; and not if a lower one is,
 * UNLESS it has delivered recently itself.  A verdict is only statistics: at
 * 25 % flat loss a lightly probed DATAC4 was declared dead by chance, and the
 * ceiling then locked out a DATAC3 and a DATAC1 that were delivering.
 * Evidence of delivery beats the inference. */
/* The SNR a rung needs (ARQ_SNR_MIN_*). */
static float level_min_db(const car_t *c, int lv)
{
    switch (c ? lmode(c, lv) : LADDER[lv]) {
    case FREEDV_MODE_QAM64C2W: return ARQ_SNR_MIN_QAM64C2W_DB;
    case FREEDV_MODE_QAM64C2: return ARQ_SNR_MIN_QAM64C2_DB;
    case FREEDV_MODE_QAM16C2W: return ARQ_SNR_MIN_QAM16C2W_DB;
    case FREEDV_MODE_DATAC17W: return ARQ_SNR_MIN_DATAC17W_DB;
    case FREEDV_MODE_QAM16N2: return ARQ_SNR_MIN_QAM16N2_DB;
    case FREEDV_MODE_QAM16N1: return ARQ_SNR_MIN_QAM16N1_DB;
    case FREEDV_MODE_DATAN1:  return ARQ_SNR_MIN_DATAN1_DB;
    case FREEDV_MODE_QAM16C2: return ARQ_SNR_MIN_QAM16C2_DB;
    case FREEDV_MODE_DATAC17: return ARQ_SNR_MIN_DATAC17_DB;
    case FREEDV_MODE_DATAC1:  return ARQ_SNR_MIN_DATAC1_DB;
    case FREEDV_MODE_DATAC3:  return ARQ_SNR_MIN_DATAC3_DB;
    case FREEDV_MODE_DATAC4:  return ARQ_SNR_MIN_DATAC4_DB;
    case FREEDV_MODE_DATAC15: return ARQ_SNR_MIN_DATAC15_DB;
    case MERCURY_MODE_MFSK_W2: return ARQ_SNR_MIN_MFSK_W2_DB;
    case MERCURY_MODE_MFSK_W4: return ARQ_SNR_MIN_MFSK_W4_DB;
    case MERCURY_MODE_PSK3:    return ARQ_SNR_MIN_PSK3_DB;
    default:                  return -99.0f;          /* the MFSK floor */
    }
}

/* A rung the SNR says cannot work is out, like a dead one, unless it has
 * delivered well itself.  Measured goodput alone kept choosing DATAC17 at
 * 3 dB (cliff 8 dB): a frame in ten still got through, so it was never
 * declared dead, and one lucky frame on a short memory made it outscore a
 * DATAC3 delivering 98 % -- minutes of rounds that delivered nothing, and
 * the application heard nothing.  The SNR only ever excludes: on NVIS it
 * reads 10 dB where fast rungs fail anyway, and measurement handles that. */
#define SNR_GATE_DB 3.0f
/* The reading from which MFSK2K is tried on a steady link (steady_climb,
 * floor_leave_db).  On air (IONOS bridge, white noise, 3 runs per build):
 * at WGN -3 dB the floor read -6.9 to -7.6, climbed, and the session
 * finished (119-148 s against 870-939 B on the floor); at WGN -6 dB it read
 * -9.3 to -10.6, and from a line of -10.3 it climbed there too: the MFSK2K
 * probe ran at 4 B/s against the floor's 5-6, the session fell back a round
 * later and delivered 548 B against the floor's 870 in all five runs that
 * connected.  -8.5 lies between the two. */
#define FLOOR_LEAVE_STEADY_DB -8.5f
static bool link_steady(const car_t *c);
static int start_level(const car_t *c, float snr_db);
/* How long a data frame's reading keeps control-mode readings out of the rung
 * estimate (car_on_frame, #501). */
#define CTL_READING_DATA_MS 120000
/* A frame of the peer's data heard (M's m_on_data, S's s_on_data).  The
 * first one after none for CTL_READING_DATA_MS -- the session's first, or the
 * first after an idle stretch -- takes the estimate to its own reading when
 * that is well above it: until then the estimate was the control mode's (the
 * connect hint is a DATAC16 reading too), and the control mode reads low
 * where the two differ, never high.  Smoothed from it, a data reading 6 dB
 * above took three more frames to come up -- the snap missing by 0.06 dB --
 * and QAM16C2 stayed gated (sim, awgn:0.02 with the control mode 6 dB low:
 * 86.8 s against 53.2; 63.9 s with this).  Not for a reading below, nor just
 * above: one data frame on a fading channel is one sample of the fade, and
 * taken either way it cost 1-2 % where the two modes read alike (fade:10:2,
 * fade:5:1, 80 seeds).  The step corrects the estimate, not the channel:
 * the reading the peer's last report of me is paired with moves with it, or
 * peer_hears_me_db takes the step for a channel risen both ways.  It did:
 * hearing the peer 5.6 dB better than its control frames had read, the
 * caller judged a callee 9 dB down to hear it above the control mode, and
 * polled it on a DATAC16 it could not decode for the next 300 s (sim,
 * stepa:0:-9:20:12 with the control mode 8 dB low: messages unfinished in
 * 1 h on 4 seeds of 10). */
static void peer_data_heard(car_t *c, uint64_t now)
{
    if ((!c->peer_data_ms || now - c->peer_data_ms >= CTL_READING_DATA_MS) && c->snr_valid &&
        c->snr_ms == now && c->snr_last > c->snr_ema + SNR_GATE_DB / 2) {
        c->peer_snr_mine += c->snr_last - c->snr_ema;
        c->snr_ema = c->snr_last;
    }
    c->peer_data_ms = now;
}
static bool level_marginal(const car_t *c, int lv)
{
    return c->snr_valid && c->snr_ema < level_min_db(c, lv) + SNR_GATE_DB;
}

/* The reading under which a rung is not asked for: the gate under its
 * threshold, and half of it for the FSK ladder's 16-tone rung, whose edge is
 * sharp: 96 % of its frames decoded at -6 dB SNR3k on white noise, 40 % at
 * -6.5 and under 1 % at -7, a reading of -8.1.  In the sim (2 KiB, 80 seeds,
 * readings 1.2 dB low) a link that fell from -5 to -7 dB took 397 s with the
 * whole gate and 316 with half; nothing got slower. */
float car_rung_gate_db(const car_t *c, int lv)
{
    return level_min_db(c, lv) - (lmode(c, lv) == MERCURY_MODE_MFSK_W4 ? SNR_GATE_DB / 2 : SNR_GATE_DB);
}

static bool level_gated(const car_t *c, int lv)
{
    float line = car_rung_gate_db(c, lv);
    return c->snr_valid && c->snr_ema < line &&
           !(c->rung[lv].sent >= 3.0 && level_delivery(c, lv) >= 0.7);
}

static bool level_allowed(const car_t *c, int lv)
{
    if (level_dead(c, lv) || level_gated(c, lv)) return false;
    for (int b = 0; b < lv; b++)
        if (level_dead(c, b))
            return c->rung[lv].sent - c->rung[lv].lost >= 0.5;
    return true;
}

/* A dead or locked-out level comes back for one probe after its backoff --
 * counted in time, not rounds: slow rungs have 30 s rounds, and 64 of them
 * kept a false verdict in force for over half an hour. */
static bool level_gated(const car_t *c, int lv);
static bool reprobe_due(const car_t *c, int lv, uint64_t now)
{
    /* A rung the SNR has excluded is not probed: untried, its probe clock
     * starts at 0, and "due" at 60 s probed QAM16C2 at 8 dB first thing in a
     * session.  Tried and failed, it was still re-probed on its backoff: on
     * air (VE4KLM <- K7EK, 30 m, 2026-11-05) DATAC3 (-1 dB) went dead, and
     * then came back for a probe at -4.2 dB every couple of minutes, each a
     * lost frame and a re-poll.  One that delivered is not gated
     * (level_gated). */
    if (level_gated(c, lv)) return false;
    uint64_t wait = c->rung[lv].backoff_ms ? c->rung[lv].backoff_ms : DEAD_PROBE_MS;
    return now - c->rung[lv].probe_at >= wait;
}

/* Nothing measured yet, the peer starts where the SNR measured here puts it.
 * Only a start: the first round there is a one-frame probe, and measured
 * goodput decides from then on, so a misleading SNR (ISI-limited NVIS reads
 * 10 dB) costs a few frames.  Climbing by probes from DATAC15 instead cost
 * 25-40 s of airtime per turn on a 15 dB fading channel. */
/* A round costs more than its frames: the poll that asks for it, and the
 * guards and turnarounds either side -- about 5.6 s, fixed.  Goodput per rung
 * is scaled by the airtime fraction of the round it gets.  Scored on raw
 * rate alone, a fast rung that delivered some frames in a fade kept winning
 * over a solid slower one, and ran one-frame rounds at 3.7 s of air for 9 s
 * of turnaround (in the sim: QAM16C2 at 8 dB, 7 rounds, 70 s for nothing). */
#define ROUND_OVERHEAD_MS (4400 + GUARD_MS + ISS_GUARD_MS + HEAD_MS + TAIL_MS)
/* A floor round answered by a pattern pays a 0.64 s pattern, not a poll.
 * Charged the poll's overhead, the floor lost to DATAC15, which it beats:
 * on the real modems at -5 dB the climb to DATAC15 took 201 s for what the
 * floor delivered in 108. */
#define FLOOR_OVERHEAD_MS (PATTERN_AIR_MS + GUARD_MS + ISS_GUARD_MS + HEAD_MS + TAIL_MS)
static uint64_t round_overhead(const car_t *c, int lv)
{
    if (lv == 0 && c->io.pattern) return FLOOR_OVERHEAD_MS;
    /* To a peer deaf to the control mode the poll goes on the floor, or on
     * the rung it listens on: that frame, not the 4.4 s it is otherwise. */
    return ctl_on_floor(c) ? ROUND_OVERHEAD_MS - 4400 + mode_air(my_ctl_mode(c)) : ROUND_OVERHEAD_MS;
}
static int keydown_cap(const car_t *c, int lv);
/* For bounds (tests/sim/carousel_bound.c): a rung's geometry as the carousel
 * itself sees it -- data bytes per frame, frames per full keydown, that
 * keydown's airtime and the fixed cost of a round around it. */
void car_rung_geometry(int lv, bool floor_patterns, int *bytes_per_frame, int *frames,
                       uint64_t *round_air_ms, uint64_t *overhead_ms)
{
    static const car_t z;   /* the overhead macros read c: no session, no NAV lead */
    const car_t *c = &z;
    int n = keydown_cap(c, lv);
    if (bytes_per_frame) *bytes_per_frame = pieces_per_frame(c, lv) * CAR_PIECE;
    if (frames) *frames = n;
    if (round_air_ms) *round_air_ms = round_air(c, lv, n);
    if (overhead_ms) *overhead_ms = lv == 0 && floor_patterns ? FLOOR_OVERHEAD_MS : ROUND_OVERHEAD_MS;
}

static int keydown_cap_ms(const car_t *c, int lv, uint32_t max_ms)
{
    int cap = (int)(max_ms / level_air(c, lv));
    bool slow = lmode(c, lv) == FREEDV_MODE_DATAC15 || lmode(c, lv) == FREEDV_MODE_DATAC4;
    if (slow && cap > SLOW_RUNG_FRAMES) cap = SLOW_RUNG_FRAMES;
    return cap > 15 ? 15 : cap < 1 ? 1 : cap;                          /* 4 bits */
}
/* The rounds I ask for and send... */
/* What a keydown holds besides its frames and the gaps between them: the
 * lead before the first and the tail after the last (kind_len's). */
static uint32_t kd_frame_extra(const car_t *c) { return 110 + nav_lead(c) + TAIL_MS; }
static bool capped(const car_t *c) { return c->io.max_keydown_ms && c->io.max_keydown_ms < MAX_KEYDOWN_MS; }
static int keydown_cap(const car_t *c, int lv)
{
    if (!capped(c)) return keydown_cap_ms(c, lv, MAX_KEYDOWN_MS);
    /* Held short, the whole keydown fits: its gaps, lead and tail too (a
     * cap of 16 s keyed 16.05 s, sim cliff:-5 seed 8, #449 review). */
    int n = keydown_cap_ms(c, lv, c->io.max_keydown_ms);
    while (n > 1 && round_air(c, lv, n) + kd_frame_extra(c) > c->io.max_keydown_ms) n--;
    return n;
}
/* ...and the longest a peer's may be. */
static int peer_keydown_cap(const car_t *c, int lv) { return keydown_cap_ms(c, lv, MAX_KEYDOWN_MS); }
/* The frames of mine that fit behind my control frame in one keydown under my
 * cap (0: not one).  The cap is on the keydown, not the round: a poll of
 * 3.7 s and a 15 s round under a 16 s cap keyed for 19.2 s, and vARIM aborts
 * at 20.3 (#449 review: sim, fade:15:1 both ways, seeds 2 and 4).  Uncapped,
 * n as it is. */
static int behind_ctl_n(const car_t *c, int lv, int n)
{
    if (!capped(c) || n <= 0) return n;
    int64_t room = (int64_t)c->io.max_keydown_ms - (int64_t)kd_frame_extra(c) -
                   (int64_t)mode_air(my_ctl_mode(c)) - CHAIN_GAP_MS;
    while (n > 0 && (int64_t)round_air(c, lv, n) > room) n--;
    return n;
}
static double air_fraction(const car_t *c, int lv, int frames)
{
    double air = (double)round_air(c, lv, frames);
    return air / (air + (double)round_overhead(c, lv));
}
/* The round a rung has earned: one frame more than it recently delivered,
 * twice that where the SNR has room to spare -- the round size then doubles
 * from a probe as TCP's window does, where adding one frame took an 8 KB
 * transfer at 20 dB four rounds (1, 2, 3, 2) and a poll's overhead each.
 * Twice that, too, on a rung that has delivered PROVEN_FRAMES and lost none,
 * whatever the SNR says: a receiver can read low (estacao2 read DATAC17 at
 * 6.3-6.8 dB, under its 7 dB, and got every frame), and its rounds then grew
 * 1, 2, 3 on air.  Sim, an estimate 4 dB low at cliff:12: 92 -> 80 s one
 * way, 190 -> 172 both ways (60 seeds); elsewhere within 2 %. */
#define PROVEN_FRAMES 2.0
static bool level_marginal(const car_t *c, int lv);
static int level_earned(const car_t *c, int lv)
{
    double got = c->rung[lv].sent - c->rung[lv].lost;
    bool proven = c->rung[lv].sent >= PROVEN_FRAMES && c->rung[lv].lost < 0.05;
    /* A rung the SNR puts well above its threshold, whose probe delivered
     * and that has lost nothing: full rounds at once, not 2 then 4 frames
     * (sim, 8 KB at 20 dB -13.5 %, NVIS -3.5..-5.9 %).  Any loss and it
     * earns them as before: NVIS reads 10 dB where DATAC3 loses most frames,
     * and on the SNR alone it asked for 7-frame rounds at 67-93 % loss. */
    if (!level_marginal(c, lv) && c->snr_valid && got >= 0.5 && c->rung[lv].lost < 0.05) return keydown_cap(c, lv);
    /* On a steady link (link_steady, [arq] steady_climb) a probe that came
     * whole earns full rounds too: there the next frame decodes as the last
     * one did.  On air (IONOS WGN -6 dB) the floor climbed to MFSK2K, which
     * decoded every frame, but its rounds grew 1, 2, 4, each growth a poll on
     * the floor (13.6 s and two turnarounds, ~22 s), and the transfer ended a
     * frame short: 939 B of 1,024 in 180 s; and (IONOS MPP -3 dB 4244, PR
     * deaf_mfsk_keep alone) 1, 2, 4, 4 frames: 893 B.  Sim, 1 KB in 180 s,
     * 30 seeds: cliff:-8 and cliff:-9 22 -> 25 done, stepa:0:-9:30:12
     * 14 -> 15 (151 -> 139 s), step:0:-10:60 25 -> 26; fading unchanged.
     * MFSK rungs only: the steadiness is read from MFSK frames (fade_db) and
     * the measurements are MFSK2K's; an OFDM probe keeps the rule above. */
    if (got >= 0.5 && c->rung[lv].lost < 0.05 && mercury_mode_is_mfsk(lmode(c, lv)) && link_steady(c))
        return keydown_cap(c, lv);
    double credit = (level_marginal(c, lv) || !c->snr_valid) && !proven ? got : 2.0 * got;
    /* sent and lost decay separately. Their difference can be just below
     * a whole frame (2.44 - 1.4400000000000002 on i386). Allow roundoff
     * at the scale of the counters, but still truncate fractional credit. */
    return 1 + (int)(credit + 32.0 * DBL_EPSILON * (1.0 + c->rung[lv].sent));
}
/* What a measured rung delivers per second, in the rounds it has earned. */
static double level_goodput(const car_t *c, int lv)
{
    int earned = level_earned(c, lv);
    int frames = earned < keydown_cap(c, lv) ? earned : keydown_cap(c, lv);
    return level_rate(c, lv) * level_delivery(c, lv) * air_fraction(c, lv, frames);
}
/* The most a rung could deliver: no loss, full rounds. */
static double level_potential(const car_t *c, int lv) { return level_rate(c, lv) * air_fraction(c, lv, keydown_cap(c, lv)); }

/* A measured rung above the best is probed again every PROBE_EVERY polls,
 * twice as long after each round in a row on it that lost half its frames
 * while the SNR still says the rung is marginal: on the sim's cliffs and
 * fading DATAC1 was probed over DATAC3 and lost, every 8 polls, and each
 * probe cost a poll back down (NVIS 9 % faster without).  Once the SNR says
 * it should work, back to every PROBE_EVERY: backing off regardless cost a
 * link that rose from 3 to 10 dB 17 % (sim, step:3:10:200). */
static bool level_marginal(const car_t *c, int lv);
static double level_delivery(const car_t *c, int lv);
static int probe_every(const car_t *c, int lv)
{
    /* Nor for a rung that has been delivering: on air one faded DATAC3 round
     * sent a session down to DATAC4, whose frames read the SNR 3.5 dB lower
     * (marginal for DATAC3), and backed off it stayed on DATAC4 for 42-46
     * frames where the build without the backoff was back on DATAC3 after 8. */
    if (!level_marginal(c, lv) || level_delivery(c, lv) >= PROBE_UP_DELIVERY) return PROBE_EVERY;
    int f = c->rung[lv].probe_fails < 3 ? c->rung[lv].probe_fails : 3;
    return PROBE_EVERY << f;
}

static int cap_level(const car_t *c, int lv) { return lv > c->max_level ? c->max_level : lv; }

/* Rung 7 (64-QAM) is asked for only with [arq] rung7 on: on air it won on
 * one path and cost 11-14 % on another that reads high but fails it (FM,
 * sBitx flat into an IC-7100), and on SSB it has not been tried.  Off, the
 * receiver's choice -- the argmax and every climb and probe up -- stops at
 * rung 6; the sender still sends rung 7 when a peer that has it on asks
 * (cap_tx, the session's top), so nothing on the wire changes and a mixed
 * pair works: the one that has it on asks.  A global, as the short rung's:
 * no car_t member.  The start rung is at most 6 either way (START). */
static bool g_rung7 = false;
void car_set_rung7(bool on) { g_rung7 = on; }

/* [arq] steady_climb (off by default): on a link that holds steady the
 * receiver climbs sooner -- off the floor to MFSK2K from a reading of -8.5 dB
 * (floor_leave_db), and from MFSK to PSK3 within the whole gate
 * (climb_allowance).  Off, link_steady is never true and nothing changes.
 * On air (IONOS WGN, against the reference modem): at -6 dB the floor read
 * -8.4 dB, delivered every frame, and the transfer stayed there, 870-912 B
 * of 1,024 in 180 s; at 0 dB the first MFSK2K frame read -4.7 dB, just past
 * the half gate under PSK3's -3.0, and a 2-frame MFSK2K round came first. */
static bool g_steady_climb = false;
void car_set_steady_climb(bool on) { g_steady_climb = on; }

/* Whether the link holds steady.  By how far one data frame's reading moves
 * from the one before (car_on_frame): on the IONOS route the floor's
 * readings moved 0.14-0.27 dB a frame on white noise at -6 dB and 0.46-0.74
 * on MPP; MFSK2K's 0.15-0.43 and 0.68-1.33.  And by the last MFSK frame's
 * in-frame spread (car_note_fade): through the real modem white noise
 * spread 0.09-0.48 dB from +3 to -11 dB (316 frames of 316 under 0.6),
 * Watterson poor, moderate and good under 0.6 in 7 frames of 595.  One
 * steady frame is enough; a frame that faded within it, or moves that say
 * the link fades, say no. */
#define SNR_MOVE_STEADY_DB 0.4f
#define SNR_MOVE_CAP_DB    1.5f
#define FADE_STEADY_DB     0.6f
/* steady_climb acts on the 1 kHz MFSK floor's ladders only, where every
 * figure behind it was measured: not the deep ladders' MFSK_N32 floor, whose
 * reading may sit differently under the channel, nor the 500 Hz ladder.
 * One steady frame's spread is enough until there are moves to read:
 * waiting for two moves (three floor frames) held HF WGN -3 on the floor one
 * or two 30 s rounds longer, 985 B/985 B/151 s against 119 s x3 leaving
 * after the first frame. */
static bool steady_ladder(const car_t *c)
{
    return g_steady_climb && lmode(c, 0) == MERCURY_MODE_MFSK;
}
static bool link_steady(const car_t *c)
{
    if (!steady_ladder(c)) return false;
    bool moves = c->snr_moves >= 2 && c->snr_move <= SNR_MOVE_STEADY_DB;
    if (c->fade_db <= 0.0f) return moves;
    if (c->fade_db > FADE_STEADY_DB) return false;
    return c->snr_moves >= 2 ? moves : true;
}

/* Whether the last MFSK frame itself held steady. */
static bool fade_says_steady(const car_t *c)
{
    return steady_ladder(c) && c->fade_db > 0.0f && c->fade_db <= FADE_STEADY_DB;
}

void car_note_fade(car_t *c, int mode, bool control, float fade_db)
{
    if (!c || control || !mercury_mode_is_mfsk(mode) || fade_db <= 0.0f) return;
    c->fade_db = fade_db;
    car_trace(c, "rx: in-frame spread %.2f dB", fade_db);
}

/* The FSK ladder's margins on a fading link (in-frame spread over
 * FADE_STEADY_DB; unknown, none): how much more than its threshold a rung's
 * first try wants.  The thresholds are white-noise ones or nearly.
 *
 * MFSK_W4 wants a reading of -2.5 dB.  Under CCIR Poor (300 bursts a point) it
 * carried 27.1 / 23.5 / 16.7 / 9.7 B/s at 0 / -1 / -2 / -3 dB SNR3k against
 * MFSK2K's 14.9 / 14.8 / 14.6 / 14.4: even near -2.3, where MFSK2K reads
 * about -3.8 (1.5 dB under the channel).  At a reading of -2.5 it decodes 78 % and
 * carries 1.6 times MFSK2K; nearer the crossover it loses up to half its
 * frames for little.  On air (IONOS MPP -3 dB 4243) it was tried from readings
 * of -3.0 to -3.9: probes lost 4 of 5, rounds 2/5 and 0/5 (138 B / 824 B /
 * 133 s; 107-148 s on MFSK2K).  Lines of -4 to -0.5 in the sim, readings and
 * decodes as measured there (CAR_SNR_OFFSET=-1.5 SIM_W4_CLIFF=-4; 1 KiB,
 * fade:-4:1 to fade:1:1, 80 seeds each): 146 s a session at -4, 145 at -3.5,
 * 141 at -2.5, 142 at -1.5, 148 at -0.5.
 *
 * The PSK and OFDM rungs want 3.5 dB more.  On air (MPP 0 dB 4243, 3 runs)
 * MFSK_W4 decoded 6/6, 5/5 and 6/6 frames at -0.2 to -1.4 dB, and with no
 * margin each session left it for PSK3 at ~0 dB, whose 2-frame round was then
 * lost 0/2, 0/2 and 1/2: 119/127/88 s for 1 KiB, and 69 s x3 with it.  At MPP
 * +3 dB PSK3 was still reached, from readings of 1.0 to 2.9.
 *
 * Off the FSK ladder there is none: the rung under PSK3 is MFSK2K there, at
 * half MFSK_W4's rate, and waiting on it costs more than the lost rounds. */
#define FADE_MARGIN_W4_DB   3.3f
#define FADE_MARGIN_OFDM_DB 3.5f
static float fade_margin(const car_t *c, int to)
{
    if (!car_fsk_ladder(c) || c->fade_db <= FADE_STEADY_DB) return 0.0f;
    if (lmode(c, to) == MERCURY_MODE_MFSK_W4) return FADE_MARGIN_W4_DB;
    return mercury_mode_is_mfsk(lmode(c, to)) ? 0.0f : FADE_MARGIN_OFDM_DB;
}

/* A silence after my poll for MFSK_W4 on a fading link, with no more room
 * over its fading threshold than the gate, is taken for its frame lost, not my
 * poll: level_marginal's rule, counted from the fading threshold.  On air
 * (IONOS MPP -3 dB 4243, read at -3.0 dB) the sender heard each poll, sent the
 * frame and lost it, and the receiver, taking its poll for the lost one, asked
 * for the rung four more times, ~16 s each. */
static bool fade_unsure(const car_t *c, int lv)
{
    return lmode(c, lv) == MERCURY_MODE_MFSK_W4 && c->snr_valid && fade_margin(c, lv) > 0.0f &&
           c->snr_ema < level_min_db(c, lv) + fade_margin(c, lv) + SNR_GATE_DB;
}

/* How far under a rung's threshold its first try may start: half the gate.
 * From MFSK to PSK3, when the last MFSK frame held steady, the whole gate
 * (steady_climb): PSK3 decodes 90 % at -4.5 dB on white noise, 1.5 dB under
 * its -3.0 threshold, which carries a fading margin (+1.6 dB CCIR
 * Moderate).  On air (IONOS WGN -1 dB) MFSK2K's first reading was -4.6 to
 * -5.1 dB, past the half gate, and PSK3 then decoded every frame at -1.8 to
 * -3.1; WGN -1/-2/-3 dB, 4 runs each: 89.5 -> 61.3 s, 112.9 -> 71.0 s,
 * 119.2 -> 85.9 s, PSK3 107 frames of 107. */
static float climb_allowance(const car_t *c, int from, int to)
{
    /* None on a fading link from the FSK ladder's MFSK rungs and PSK3 to the
     * ones above (fade_margin): their first try waits for the whole margin. */
    if (fade_margin(c, to) > 0.0f && (mercury_mode_is_mfsk(lmode(c, from)) || lmode(c, from) == MERCURY_MODE_PSK3))
        return 0.0f;
    if (mercury_mode_is_mfsk(lmode(c, from)) && lmode(c, to) == MERCURY_MODE_PSK3 && fade_says_steady(c))
        return SNR_GATE_DB;
    /* Off the floor to an MFSK rung on a steady link: from the steady
     * floor's line (floor_leave_db), under the -8.0 dB that half of
     * MFSK2K's gate asks (on air, IONOS WGN -3 dB: the floor read -6.9 to
     * -7.6). */
    if (from == 0 && to > 0 && mercury_mode_is_mfsk(lmode(c, to)) && link_steady(c) &&
        level_min_db(c, to) - FLOOR_LEAVE_STEADY_DB > SNR_GATE_DB / 2)
        return level_min_db(c, to) - FLOOR_LEAVE_STEADY_DB;
    return SNR_GATE_DB / 2;
}

/* How well I must hear the peer to leave the floor for rung lv: DATAC15's
 * threshold, where my poll and the sender's control still reach across.
 * MFSK2K on a steady link (steady_climb): FLOOR_LEAVE_STEADY_DB, a reading
 * of -8.5.  Through the real modem on white noise MFSK2K decodes 30/30 at
 * -8 dB SNR3k and 25/30 at -9 (0 at -10); the floor reads ~1.3 dB under
 * the channel (test_mfsk_modem, snr_reads_the_channel).  A line of -10.3
 * (a -9 dB channel) climbed on air at WGN -6 dB and lost there: what
 * MFSK2K decodes at -9 does not pay for the probe and the round back. */
static float floor_leave_db(const car_t *c, int lv)
{
    if (lv > 0 && lmode(c, lv) == MERCURY_MODE_MFSK_W2 && link_steady(c)) return FLOOR_LEAVE_STEADY_DB;
    return ARQ_SNR_MIN_DATAC15_DB;
}
/* The FSK ladder's level 7 is 16-QAM: no 64-QAM rung to keep out. */
static int rx_top(const car_t *c) { return !g_rung7 && !car_fsk_ladder(c) && c->max_level > 6 ? 6 : c->max_level; }
/* ...and for my rounds: the floor while I transmit only MFSK.  The peer names
 * the floor for them anyway (deaf to me for good: CAR_DEAF_MFSK_TX). */
static int cap_tx(const car_t *c, int lv) { return c->peer_ctl_deaf == CAR_DEAF_MFSK_TX ? 0 : cap_level(c, lv); }

/* How I hear the peer, for its control frames: the smoothed reading, or none
 * before the first frame with one. */
static float my_snr(const car_t *c) { return c->snr_valid ? c->snr_ema : NAN; }

/* How the peer hears me, from its control frame: the rung that starts my
 * direction follows it (it was the connect's, fixed, in 1.9.x).  A frame
 * with no reading keeps what the ACCEPT or an earlier frame said. */
static void take_peer_snr(car_t *c, uint64_t now, const msg_t *m)
{
    if (isnan(m->snr_db)) return;
    c->peer_snr_db = m->snr_db;
    c->peer_snr_ms = now;
    c->peer_snr_mine = c->snr_valid ? c->snr_ema : NAN;
    c->peer_snr_level = cap_tx(c, start_level(c, m->snr_db));
    c->peer_level_known = true;
}

/* Where a fall back goes no higher than: the rung the SNR starts a session
 * on, and lower if the latest reading says so -- the smoothed one lags.  On
 * air, 20 % to 2 % power: the readings said -8 dB within a minute, the
 * smoothed one took three more, and the receiver asked for DATAC3, DATAC4
 * and DATAC15 in turn, one lost exchange each, before the floor (3-4 min,
 * both builds).  In the sim, 60 seeds: stepa:6:-8:40:6 reached the floor in
 * 162 s, not 344 (median), and step:10:-12:40 in 102, not 338. */
static int fall_level(const car_t *c, int top)
{
    if (!c->snr_valid) return top;
    float db = c->snr_last < c->snr_ema ? c->snr_last : c->snr_ema;
    int lv = cap_level(c, start_level(c, db));
    return lv < top ? lv : top;
}

/* While my control is on the floor, a rung above it measured and that has
 * brought nothing, its stats say so: not the argmax's pick on its prior
 * alone until it delivers -- one lost frame still scores 0.5, and on DATAC1
 * that beat a working floor, the rung asked again an MFSK exchange later
 * (sim, doppler:11) -- and no direct probe there or above (floor_bar,
 * climb_direct).  Derived from the rung stats, not kept: a rung that
 * delivered before and then lost a round is not barred. */
static bool floor_barred(const car_t *c, int lv)
{
    return lv > 0 && ctl_on_floor(c) && c->rung[lv].rounds &&
           c->rung[lv].sent - c->rung[lv].lost < 0.5;
}

/* The lowest rung floor_barred (0: none). */
static int floor_bar(const car_t *c)
{
    for (int lv = 1; lv <= c->max_level; lv++)
        if (floor_barred(c, lv)) return lv;
    return 0;
}

/* The measured rung that delivers most per second (-1: none measured). */
static int best_level(const car_t *c, double *pgp)
{
    int best = -1;
    double best_gp = -1.0;
    for (int lv = 0; lv <= rx_top(c); lv++) {
        if (!c->rung[lv].rounds || !level_allowed(c, lv) || floor_barred(c, lv)) continue;
        double gp = level_goodput(c, lv);
        if (gp > best_gp) { best_gp = gp; best = lv; }
    }
    if (pgp) *pgp = best_gp;
    return best;
}

/* Whether a probe of the peer's direction may go straight to the rung my
 * reading starts a session on (choose_level), though my control is on the
 * floor: yes where the peer's latest reading says it hears me well clear of
 * the control mode, so that only its flag keeps me there.  The flag is
 * evidence of nothing but the connect's mode after an MFSK connect
 * (CAR_DEAF_HARD: a scanning callee away for the fast CALLs), and only an OFDM
 * frame clears it, which a climb one rung an exchange reaches on the third
 * MFSK poll.  On air (N3JXB -> K7EK, 2026-12-04 20:49Z) the receiver read
 * 14-20 dB and the sender 7-11 dB on the MFSK polls, and the 321-byte banner
 * took 82 s, the BBS hanging up at 110 s before the first line in.  The
 * connect's reading counts: the peer's rounds on the floor carry none, so in
 * that session it was the only one (K7EK read N3JXB's CALL at +2 dB).  Not where
 * the peer reads me low: there the channel has not risen both ways
 * (choose_level, nvisa:-10), and the climb stays a rung an exchange. */
/* ...and only below a rung whose round, my control on the floor, brought
 * nothing (floor_bar): there the reading says nothing of what decodes.
 * Under a Doppler spread (Go harness, watterson ccir-flutter and itur-ld,
 * 10 Hz, at 10 dB) the reading stayed at 11 dB, OFDM did not decode, and the
 * jump came back at every re-probe: rungs 4, 5 and 6 seven times, each an
 * MFSK exchange, the logon 401-437 s against 228-256 s climbing a rung at a
 * time (#742 review).  One lost probe ends the jumps there for as long as my
 * control stays on the floor; the climb goes on a rung at a time. */
static bool climb_direct(const car_t *c, int up)
{
    if (!ctl_on_floor(c)) return true;
    int bar = floor_bar(c);
    if (bar && up >= bar) return false;
    if (c->peer_ctl_deaf == CAR_DEAF_MFSK_TX || !c->peer_snr_ms || isnan(c->peer_snr_db)) return false;
    float db = peer_hears_me_db(c);
    if (isnan(db)) db = c->peer_snr_db;
    return db >= CTL_DEAF_OFF_DB + SNR_GATE_DB;   /* as CTL_LOSS_OFF_DB */
}

static int choose_level(const car_t *c, uint64_t now)
{
    double best_gp;
    int best = best_level(c, &best_gp);
    if (best < 0) {
        /* A start stays where the connect's SNR put it: a fade's reading
         * started fading +10 one rung low, and seed 58 took 17 % longer. */
        int top = c->polls ? fall_level(c, c->snr_level) : c->snr_level;
        /* ...or higher, where my reading has since put it: a connect misread
         * low (on air, a CALL decoded at -2.6 dB on a 12-17 dB link) kept a
         * session on MFSK2K until a probe.  Never lower than the connect's:
         * a fade's reading started fading +10 one rung low. */
        if (c->snr_valid) {
            float db = c->snr_last < c->snr_ema ? c->snr_last : c->snr_ema;   /* as fall_level */
            int up = cap_level(c, start_level(c, db));
            if (climb_direct(c, up) && up > top && !c->rung[up].rounds && level_allowed(c, up)) top = up;
        }
        if (!c->rung[top].rounds) return top;
        /* The SNR's rung was tried and is out: the next one down not tried
         * yet, not the floor.  At 12 dB two DATAC17 polls lost in a row
         * dropped the session to MFSK past four rungs with margin to spare,
         * and it took 220 s to climb back (sim, awgn:0.25 seed 6). */
        for (int lv = top - 1; lv > 0; lv--)
            if (!c->rung[lv].rounds) return lv;
        return 0;
    }
    /* Nothing measured gets through: go down to a rung not tried yet. */
    if (best_gp <= 0.0) {
        for (int lv = fall_level(c, best - 1); lv >= 0; lv--)
            if (!c->rung[lv].rounds) return lv;
    }
    /* A faster rung needs more SNR than the best one does, so probe upward
     * only while that one is delivering: after DATAC1 lost a frame at 8 dB,
     * probing DATAC17 and QAM16C2 cost a round each and delivered nothing.
     * Not stricter than half: flat 25 % loss holds every rung near 75 %, and
     * a 0.7 bar stopped the climb there.  Nor from a rung that has delivered
     * nothing yet: there the optimistic prior alone makes a lost first round
     * score 0.5, the bar itself.  On air (KG9NI to K7EK, 2026-11-23) K7EK
     * lost the one DATAC3 round it had at 3.1 dB, asked for DATAC1, which
     * needs 8 dB to start on, lost that too, and the BBS gave up on a 28-byte
     * reply that never arrived. */
    if (level_delivery(c, best) < PROBE_UP_DELIVERY || c->rung[best].sent - c->rung[best].lost < 0.5)
        return best;
    /* A probe that came whole is followed by a second round there before
     * the argmax judges the rung: near its threshold one frame scores 1/2,
     * under the rung below, and the session went straight back down.  On air
     * (20 %, both ways, every run) DATAC17 at 6.5 dB delivered its probe and
     * the session stayed on DATAC1 the rest of the transfer, and QAM16C2 at
     * 13 dB went back to DATAC17 for a 4-frame round; in the sim at 12 dB a
     * clean QAM16C2 was left after one frame.  The second round is the one
     * the probe earned (two frames); two lost there declare a marginal rung
     * dead.  Not in the lower half of the SNR's doubt: there a frame that
     * came is more likely luck than the rung working (sim, cliff:10: a
     * QAM16C2 frame at 10 dB, then two lost, +5 %). */
    for (int up = best + 1; up <= rx_top(c); up++)
        if (c->rung[up].rounds && c->rung[up].round_at == c->polls && c->rung[up].sent < 3.0 &&
            c->rung[up].lost < 0.05 && level_allowed(c, up) && level_potential(c, up) > best_gp &&
            !(c->snr_valid && c->snr_ema < level_min_db(c, up) - SNR_GATE_DB / 2)) {
            car_trace(c, "rx confirms lv=%d", up);
            return up;
        }
    /* Where the SNR would start a session, if that is above: a probe there
     * directly, not one rung at a time (sim, step:-12:10: the floor to
     * DATAC17 took four probes, one exchange each).  Not while my control
     * goes on the floor: there the channel has not risen both ways, only the
     * reading of the peer's direction says so, and each probe costs MFSK
     * exchanges -- on NVIS with the way back at -10 dB the 10 dB reading sent
     * the session to DATAC1, which delivers 11 % of its frames there, every
     * time its re-probe came due (sim, nvisa:-10 50 KB: +4.1 % on trunk;
     * without, a tie, 15 seeds of 30 each way). */
    if (c->snr_valid) {
        /* ...less the fading margin of the rung it lands on */
        int up = cap_level(c, start_level(c, c->snr_ema));
        if (up > best && climb_direct(c, up) &&
            (c->rung[up].rounds || fade_margin(c, up) <= 0.0f ||
             c->snr_ema >= level_min_db(c, up) + fade_margin(c, up)) && level_potential(c, up) > best_gp &&
            (level_allowed(c, up) ? !c->rung[up].rounds || c->polls - c->rung[up].round_at >= probe_every(c, up)
                                  : reprobe_due(c, up, now)))
            return up;
    }
    for (int up = best + 1; up <= rx_top(c); up++) {
        if (level_potential(c, up) <= best_gp)
            continue;                   /* cannot win even with no loss */
        /* Not a first try well below the rung's threshold: there the bench
         * has it losing to the rung below.  Once the smoothed SNR stopped
         * lagging (two readings move it), step:-12:10 probed QAM16C2 (13 dB)
         * at 10 dB in 119 seeds of 120, and lost every time.  Half the gate,
         * not the threshold itself: on air (20 %) the receiver read DATAC1
         * at 6.1-6.8 dB, DATAC17 (7 dB) was never tried, and the session
         * stayed on DATAC1; the build before reached DATAC17 there, and it
         * delivered. */
        if (!c->rung[up].rounds && c->snr_valid &&
            c->snr_ema < level_min_db(c, up) + fade_margin(c, up) - climb_allowance(c, best, up)) break;
        /* On a link whose last MFSK frame held steady, past the untried
         * MFSK_W4 to PSK3 when PSK3 may be tried from here: there it holds,
         * and the extra one-frame step cost the sim's cliff:0 4 s a session
         * (1 KiB, 40 seeds: 59.3 s without the FSK ladder, 63.3 s with, 59.3 s
         * with this).  A fading link climbs through it: there PSK3 is the
         * gamble the rung is for. */
        if (lmode(c, up) == MERCURY_MODE_MFSK_W4 && !c->rung[up].rounds && c->snr_valid &&
            c->fade_db > 0.0f && c->fade_db <= FADE_STEADY_DB && up < rx_top(c) &&
            !c->rung[up + 1].rounds && level_allowed(c, up + 1) &&
            c->snr_ema >= level_min_db(c, up + 1) - climb_allowance(c, best, up + 1))
            continue;
        if (!level_allowed(c, up)) {
            if (!reprobe_due(c, up, now)) break;
        } else if (c->rung[up].rounds && c->polls - c->rung[up].round_at < probe_every(c, up)) {
            break;                      /* measured and fresh: the argmax decided */
        }
        return up;                      /* a probe: its earned round is one frame */
    }
    return best;
}

/* The peer's blocks not yet delivered, from the base up to the highest it has
 * opened: -1 when unknown. */
static int peer_outstanding(const car_t *c)
{
    if (!c->peer_hi_known) return -1;
    int d = (int8_t)(c->peer_hi - c->rbase);
    return d < 0 ? 0 : d + 1;          /* hi behind the base: all delivered */
}

/* How many frames to ask for on level lv: what it has earned (one frame more
 * than it recently delivered, so a probe is one frame, a proven mode gets full
 * rounds and a dead one never costs more than a frame), what fits a keydown
 * and the rest of the turn, and -- when every block of the sender is known
 * here -- what is still needed. */
static int poll_size_of(const car_t *c, int lv, uint64_t now, int earned)
{
    int cap = keydown_cap(c, lv);
    if (cap > earned) cap = earned;
    /* With my own data waiting, the peer's turn ends at TURN_CAP_MS: ask
     * only for what fits before it.  The cap is checked between rounds, and
     * a full keydown after it stretched a 45 s turn to 75 s.  (M keeps the
     * turns; S asks only for M's rounds.) */
    if (c->master && has_data(c)) {
        uint64_t held = now - c->phase_start;
        int64_t left = (int64_t)turn_cap(c, lv) - (int64_t)held;
        int fit = left > 0 ? (int)(left / (int64_t)(level_air(c, lv) + burst_gap_ms(c, lv))) : 1;
        if (fit < 1) fit = 1;
        if (cap > fit) cap = fit;
    }
    int out = peer_outstanding(c);
    if (out >= 0 && !c->peer_unopened) {
        double margin = c->loss_est * 1.3 + 0.05;
        int want = 0; bool all_known = true;
        for (int o = 0; o < out; o++) {
            const car_rblock_t *r = &c->rb[(uint8_t)(c->rbase + o) % CAR_WIN];
            if (!r->known) { all_known = false; break; }
            if (!r->done) want += (int)ceil((r->K - r->have) * (1.0 + margin));
        }
        if (all_known) {
            int ppf = pieces_per_frame(c, lv);
            int need = (want + ppf - 1) / ppf;
            if (need < cap) cap = need;
        }
    }
    return cap < 1 ? 1 : cap;
}
static int poll_size(const car_t *c, int lv, uint64_t now) { return poll_size_of(c, lv, now, level_earned(c, lv)); }

/* ---- receiver ------------------------------------------------------------ */
static void decode_block(car_t *c, car_rblock_t *r)
{
    int idx[CAR_MAX_K] = {0};
    const uint8_t *pcs[CAR_MAX_K] = {0};
    static uint8_t outb[CAR_MAX_K][CAR_PIECE];
    uint8_t *out[CAR_MAX_K];
    int n = 0;
    for (int i = 0; i < RS_MAX_PIECES && n < r->K; i++)
        if (r->got[i]) { idx[n] = i; pcs[n] = r->piece[i]; n++; }
    for (int i = 0; i < r->K; i++) out[i] = outb[i];
    r->done = true;
    c->done_in_round++;
    int P = piece_of(c);
    if (rs_decode(r->K, (size_t)P, idx, pcs, out) != 0) {
        if (!c->failed) c->failed = "a block did not decode";
        return;
    }
    for (int i = 0; i < r->K; i++) memcpy(r->piece[i], out[i], (size_t)P);
    int len = r->len - BLOCK_CHECK;
    uint32_t want = 0;
    for (int i = 0; i < BLOCK_CHECK; i++)
        want |= (uint32_t)r->piece[(len + i) / P][(len + i) % P] << (8 * i);
    if (len < 0 || block_check(c, r->id, r->K, (const uint8_t (*)[CAR_PIECE])r->piece, len) != want) {
        car_trace(c, "rx block %d failed its check", r->id);
        if (!c->failed) c->failed = "a block failed its check";
    }
}

/* Hand data to the application in order, sliding the window.  A decoded
 * block's data pieces are in piece[0..K-1].  The code is systematic, so the
 * block at the base is streamed as far as its data pieces have arrived
 * contiguously -- the repair pieces only fill the gaps.  Waiting for whole
 * blocks, a slow direction delivered nothing for minutes and NNCP took the
 * silent link for dead (two 60 s ping intervals without a byte) and hung up
 * with data still in flight. */
static void deliver_in_order(car_t *c)
{
    uint8_t buf[CAR_MAX_K * CAR_PIECE];
    int P = piece_of(c);
    while (!c->failed) {
        car_rblock_t *r = &c->rb[c->rbase % CAR_WIN];
        if (!r->known) break;
        int len = r->len - BLOCK_CHECK, upto;   /* the check is not the application's */
        /* A compressed block (#506) is tagged with a 1 in its first byte: it
         * waits for the whole block, then goes through the session's
         * decompressor.  A stored block is tagged 0 and delivers its bytes
         * past the tag, the way it always did.  A session that negotiated
         * nothing has no tags at all. */
        int tag = c->comp ? r->piece[0][0] : -1;
        if (tag > 1) {
            /* Not a tag this build writes: the peer is not running the same
             * block layout, or the models disagree.  Delivered as stored, the
             * tag byte would reach the application with the rest. */
            car_trace(c, "rx block %d has an unknown tag %d", r->id, tag);
            if (!c->failed) c->failed = "a block has an unknown compression tag";
            break;
        }
        if (tag == 1) {
            /* The segments (CAR_SEG_ROOM): decode and deliver each as soon as all
             * its bytes have arrived in order, as a stored block streams.  Like
             * stored bytes they reach the application ahead of the block's check;
             * a failed check or decode ends the session.  r->delivered is the
             * offset of the next segment's length (0: just past the tag). */
            if (!c->comp_app) break;            /* no buffer: nothing to deliver into */
            int have;
            if (r->done) {
                have = len;
            } else {
                int j = 0;
                while (j < r->K && r->got[j]) j++;
                have = j * P < len ? j * P : len;
            }
            int pos = r->delivered ? r->delivered : 1;
            bool bad = false;
            while (pos + CAR_SEG_HDR <= have) {
                int slen = r->piece[pos / P][pos % P] | r->piece[(pos + 1) / P][(pos + 1) % P] << 8;
                if (slen < 1 || pos + CAR_SEG_HDR + slen > len) { bad = true; break; }
                if (pos + CAR_SEG_HDR + slen > have) break;      /* its bytes have not all come */
                int n = 0;
                for (int off = pos + CAR_SEG_HDR; off < pos + CAR_SEG_HDR + slen; off++, n++)
                    buf[n] = r->piece[off / P][off % P];
                size_t app_len = car_comp_decode(c->comp_ds, buf, (size_t)n, c->comp_app, CAR_COMP_READ_MAX);
                if (app_len == (size_t)-1) { bad = true; break; }
                /* In chunks the host's buffer takes (INT_BUFFER_SIZE): a segment's
                 * worth can be more than the host's buffer. */
                for (size_t off = 0; off < app_len; off += INT_BUFFER_SIZE) {
                    size_t chunk = app_len - off < INT_BUFFER_SIZE ? app_len - off : INT_BUFFER_SIZE;
                    if (c->io.deliver) c->io.deliver(c->io.ctx, c->comp_app + off, chunk);
                }
                c->rx_run += app_len;
                c->deliver_seq++;
                pos += CAR_SEG_HDR + slen;
            }
            r->delivered = pos;
            if (bad || (r->done && pos != len)) {
                car_trace(c, "rx block %d: a bad compressed segment at %d", r->id, pos);
                if (!c->failed) c->failed = "a block did not decompress";
                break;
            }
            if (!r->done) break;
            memset(r, 0, sizeof(*r));
            c->rbase++;
            continue;
        }
        if (r->done) {
            upto = len;
        } else {
            int j = 0;
            while (j < r->K && r->got[j]) j++;
            upto = j * P < len ? j * P : len;
        }
        int skip = tag == 0 && r->delivered == 0 ? 1 : 0;   /* the tag is not the application's */
        if (upto > r->delivered + skip) {
            int n = 0;
            for (int off = r->delivered + skip; off < upto; off++, n++)
                buf[n] = r->piece[off / P][off % P];
            if (c->io.deliver) c->io.deliver(c->io.ctx, buf, (size_t)n);
            if (tag == 0) car_comp_absorb(c->comp_ds, buf, (size_t)n);   /* the model sees what was stored */
            c->rx_run += (size_t)n;
            r->delivered = upto;
            c->deliver_seq++;
        }
        if (!r->done) break;
        memset(r, 0, sizeof(*r));
        c->rbase++;
    }
}

/* Everything the peer opened has been delivered, and it has nothing unopened. */
static bool peer_direction_done(const car_t *c)
{
    return c->status_seen || (!c->peer_unopened && peer_outstanding(c) == 0);
}

/* My application has hung up: what the peer still sends has no one to read
 * it here, and my end stops asking for it.  The DISCONNECT waited for all of
 * it, up to the 148 s drain budget at the floor, and a caller answered each
 * round with a pattern, which cannot say it has hung up: the sender never
 * knew (on air, VE4KLM -> K7EK, 13 Dec 2026 21:55Z: 149 s, 682 bytes
 * unread; the callee, 8, 10 and 11 Dec).  Its own data still goes. */
static bool peer_direction_unread(const car_t *c)
{
    return c->master ? c->hung_up : c->end_req != CAR_END_NONE;
}

bool car_peer_data_open(const car_t *c)
{
    /* What the peer has said, and only that: not peer_direction_done, which
     * is false too before it has said anything (an idle session), and true
     * after a round with nothing heard (a stall). */
    return c && c->peer_hi_known && (c->peer_unopened || peer_outstanding(c) > 0);
}

/* M heard S's M_END: S's application has hung up.  M ends the session on it
 * only holding everything S has, as that poll says it (its latest block and
 * whether bytes wait unopened) -- not on status_seen, which a round with
 * nothing heard also sets.  S's last word, written just before the hang-up
 * and not yet delivered, was dropped that way (on air, 2026-10-18). */
static bool peer_ended(const car_t *c, bool ending)
{
    return c->master && ending && !c->peer_unopened && peer_outstanding(c) == 0;
}

/* What I hold, as the hint says it: the application's bytes not yet in a
 * block and what the receiver still needs of the open ones, less what it has
 * most likely had already (below). */
static uint8_t my_backlog(const car_t *c)
{
    size_t b = app_pending(c);
    /* S answering a round of M's that carried no poll: M took its turn, so it
     * has most likely had the whole of my last round, and only a poll would
     * have retired it.  Counted still, it made a 3-byte message a medium
     * backlog: on air (KG9NI <- K7EK, 18 Dec 2026 14:11:58Z) the 86-byte
     * banner before it did, the caller asked for 7 DATAC3 frames, the one
     * sent was lost, and it waited 30 s for the other six.  Only beside bytes
     * not yet in a block: with none the hint would say I hold nothing, while
     * blocks M may still miss are not retired (specs/rungs/HintSize.tla). */
    bool in = b && !c->master && c->anc.on && c->anc.kind == ANC_ROUND;
    for (int i = 0; i < c->nsb; i++)
        if (!in || c->sb[i].round_sent < c->sb[i].need) b += (size_t)c->sb[i].need * (size_t)piece_of(c);
    return !b ? BL_NONE : b <= BL_SMALL_BYTES ? BL_SMALL : b <= BL_MEDIUM_BYTES ? BL_MEDIUM : BL_LARGE;
}
static void stamp_hint(const car_t *c, msg_t *m)
{
    if (!g_short_rung) return;
    m->short_rung = true;
    m->backlog = my_backlog(c);
}

/* The rung at or below lv whose round carrying bytes is shortest, and that
 * round's frames in *pn.  On lv itself *pn only shrinks to what the bytes need
 * (it may be less, what the rung has earned): a poll nobody answers holds its
 * whole slot, and one for 7 DATAC3 frames kept the caller silent for 30 s
 * while the peer held a short reply (N3JXB-K7EK, 2026-11-19).  Never the
 * floor: MFSK is the longest frame there is. */
static int short_rung(const car_t *c, int lv, size_t bytes, int *pn)
{
    if (lv <= 1 || !bytes) return lv;
    /* A small message on a rung that is failing: no loss margin.  With one, a
     * 3-byte command priced as two DATAC3 frames and stayed on a failing
     * DATAC1: lost twice, its third try decoded 4 s after the BBS had hung up
     * (N3JXB-K7EK, 2026-11-19).  Only there: on a rung that delivers, the
     * margin's second frame is what carries a short message over a lossy link
     * (sim, NVIS chat of 3-byte messages: +13 % without it). */
    bool failing = bytes <= BL_SMALL_BYTES && level_delivery(c, lv) < SHORT_RUNG_FAILING;
    double margin = failing ? 0.0 : c->loss_est * 1.3 + 0.05;
    int P = piece_of(c);
    int pieces = (int)ceil((double)(bytes + BLOCK_CHECK) / P * (1.0 + margin));
    int best = lv, best_n = 0;
    uint64_t best_air = UINT64_MAX;
    for (int l = lv; l >= 1; l--) {
        if (l != lv && !level_allowed(c, l)) continue;
        int ppf = pieces_per_frame(c, l);
        if (ppf < 1) continue;
        int n = (pieces + ppf - 1) / ppf;
        if (n > keydown_cap(c, l)) continue;
        uint64_t a = round_air(c, l, n);
        if (a < best_air) { best_air = a; best = l; best_n = n; }
    }
    if (best != lv || (best_n > 0 && best_n < *pn)) *pn = best_n;
    return best;
}
/* The peer's next message, before it says: as long as its last one -- a
 * request/response application's messages run to a size -- or, none yet,
 * a short one.  0 (no guess) past what a short rung carries. */
static size_t peer_next_guess(const car_t *c)
{
    size_t b = c->peer_last_msg ? c->peer_last_msg : BL_SMALL_BYTES;
    return b <= BL_MEDIUM_BYTES ? b : 0;
}
/* The peer's backlog as it last said, in bytes: 0 when unknown or large. */
static size_t peer_backlog_bytes(const car_t *c)
{
    if (!g_short_rung || !c->peer_short) return 0;
    return c->peer_backlog == BL_SMALL ? BL_SMALL_BYTES : c->peer_backlog == BL_MEDIUM ? BL_MEDIUM_BYTES : 0;
}

static void fill_poll(car_t *c, msg_t *m)
{
    memset(m, 0, sizeof(*m));
    m->base = c->rbase;
    c->polled_base = c->rbase;
    for (int o = 0; o < CAR_WIN; o++) {
        const car_rblock_t *r = &c->rb[(uint8_t)(c->rbase + o) % CAR_WIN];
        m->need[o] = !r->known ? FB_UNSEEN : !r->done ? r->K - r->have
                   : peer_direction_unread(c) ? FB_UNSEEN : 0;   /* held, and never to be read */
    }
    /* In-order delivery waits at the first data piece missing from the base
     * block; name it so the sender repeats it rather than the stream waiting
     * for the whole block to decode. */
    m->gap = -1;
    const car_rblock_t *h = &c->rb[c->rbase % CAR_WIN];
    if (h->known && !h->done)
        for (int i = 0; i < h->K; i++)
            if (!h->got[i]) { m->gap = i; break; }
    m->loss16 = (int)lround(c->loss_est * 15.0);
    m->has_data = has_data(c);
    m->hi = (uint8_t)(c->next_blk_id - 1); m->unopened = unopened(c);
    m->snr_db = my_snr(c);
    m->ctl_deaf = c->ctl_deaf;
    stamp_hint(c, m);
}

static void take_pieces(car_t *c, const msg_t *m)
{
    /* My application has hung up: no block is taken in, so none is
     * acknowledged that nobody read.  They were, and the peer's BUFFER went
     * to 0 with its last blocks dropped here (specs/teardown/HangupAck.tla). */
    int nseg = peer_direction_unread(c) ? 0 : m->nseg;
    for (int g = 0; g < nseg; g++) {
        const seg_t *sg = &m->seg[g];
        int off = (sg->block - c->rbase) & 0x0F;
        if (off >= CAR_WIN) { c->rx_break = true; continue; }   /* delivered already */
        car_rblock_t *r = &c->rb[(uint8_t)(c->rbase + off) % CAR_WIN];
        if (!r->known) {
            r->known = true;
            r->id = (uint8_t)(c->rbase + off);
            r->K = sg->K; r->len = sg->K * piece_of(c) - sg->pad;
        } else if (sg->K != r->K || sg->K * piece_of(c) - sg->pad != r->len) {
            /* Two frames disagree on what the block is: one was corrupt and
             * passed its CRC, or came from another session -- and the first
             * one seen may be it, so neither can be kept. */
            car_trace(c, "rx segment of block %d: K/len %d/%d against %d/%d",
                      r->id, sg->K, sg->K * piece_of(c) - sg->pad, r->K, r->len);
            if (!c->failed) c->failed = "two frames disagree on a block";
            continue;
        }
        if (r->done) { c->rx_break = true; continue; }   /* delivered: still sent */
        c->round_fresh = true;
        for (int p = 0; p < sg->count; p++) {
            int i = (sg->first + p) % RS_MAX_PIECES;
            if (!r->got[i] && r->have < r->K) {
                r->got[i] = true;
                memcpy(r->piece[i], sg->pieces + p * piece_of(c), (size_t)piece_of(c));
                r->have++;
            }
        }
        if (r->have >= r->K) { decode_block(c, r); c->rx_break = true; }
    }
    c->peer_unopened = m->unopened;
    c->peer_hi = resolve16(c->rbase, m->hi);
    c->peer_hi_known = true;
    /* A round says the peer had something after all: no "nothing to send"
     * taken from a silence or a pattern after my offer still stands.  It did
     * until my next poll, and a DISCONNECT waiting for the drain could go
     * with the peer's blocks in flight (specs/carousel/DirDone.tla). */
    c->status_seen = false;
}

/* ---- turns: who keys, and when (docs/CAROUSEL-TURNS.md) ------------------- *
 * The caller (M) is the session's only timing master: it alone keys on timers
 * of its own, and only where the callee (S) cannot be on the air.  S keys only
 * in slots anchored to the end of an M keydown it decoded: the response slot,
 * TG_MS after that end, and, for a keydown that asked for S's rounds, up to k
 * continuation slots one period apart -- the floor's "silence means keep
 * going".  Both ends compute every bound from the anchoring keydown alone;
 * specs/turns proves the rules keep the two off the air together under any
 * loss, with no carrier sense.  Hearing S only changes what M sends, and lets
 * it reuse a slot it heard S finish in.
 *
 * Every bound counts the longest lead a keydown may carry (LEAD_MAX_MS). */
#define TG_MS        ISS_GUARD_MS     /* S's slot opens this long after the end */
#define TURN_G_MS    GUARD_MS         /* M's guard either side of a slot */
#define D_OFDM_MS    1000             /* the latest S decodes an M keydown: OFDM, */
#define D_MFSK_MS    4500             /* MFSK (on air ~3.7 s after the unkey), */
#define D_PAT_MS     800              /* a pattern (detected ~0.24 s after it) */
#define LEAD_MAX_MS  (110 + 300)      /* tx delay and head silence, with a margin */
#define K_FLOOR      2                /* continuations of a floor stream */
/* A data frame's first byte carries its slot (anc.i, at most K_FLOOR) in its
 * low three bits, so no data frame starts with CTL_FLOOR_MARK. */
_Static_assert(K_FLOOR < (CTL_FLOOR_MARK & 7), "a data frame's slot must not reach CTL_FLOOR_MARK");
#define K_ABOVE      0                /* ...above the floor none: M re-polls */
/* A poll's continuation slots, the same at both ends (each reads the poll):
 * only for a poll at the floor that asks for more than one frame.  A poll for
 * one frame -- the idle ask, a probe -- has the response slot only.  With
 * K_FLOOR there, an idle ask that went unanswered held my next ask off the air
 * until its slots had passed, and the asks of a few lost ones stacked: 9-35 s
 * a try, so a lossy link's idle session went 240 s unheard and the watchdog
 * ended it (#407; sim, a fifth of frames lost: 30 of 100 in 30 min with the
 * quick re-ask alone).  specs/turns: ONE, Mut_onecont. */
static int poll_k(const car_t *c, int lv, int n) { return n > 1 && lv == 0 && c->io.pattern ? K_FLOOR : 0; }
/* S hears M only on the mode its payload decoder is bound to (the control
 * decoder aside), and binds it where its own last poll asked M to send.
 * That poll may be lost: M then keys on, on the rung or control mode it last
 * knew -- MFSK, say, while S listens on DATAC4 -- and S, which may not key
 * without an anchor, never hears it (sim, fade:-5 both ways seed 23: stuck
 * from 453 s on).  So after S_FALLBACK_MS with nothing decoded from M, S
 * listens at the floor, where M's floor rounds and MFSK control both come
 * through.  Listening only: it costs nothing to safety. */
#define S_FALLBACK_MS (SILENT_MS * 3 / 5)
/* Idle, M asks whether S has data -- first soon after the last traffic,
 * since the callee's application answers what it just got (UUCP's request
 * and reply), then backing off.  At 10 s and doubling across idle spells,
 * on air (20 %, both ways) each UUCP turnaround waited 10-20 s for the ask
 * the callee may no longer start itself. */
#define IDLE_POLL_MIN_MS 3000
#define IDLE_POLL_MAX_MS 60000        /* doubling up to this */

enum { KD_NONE, KD_POLL, KD_ROUND, KD_PATTERN_ACK, KD_PATTERN_BREAK, KD_REQ, KD_DONE, KD_BOTH };
enum { PH_IDLE, PH_SEND, PH_RECV };
enum { MS_WAIT, MS_PLAN, MS_IDLE };

static uint32_t ctl_air_max(const car_t *c)
{
    uint64_t a = mode_air(ARQ_CONTROL_MODE);
    if (c->io.pattern && level_air(c, 0) > a) a = level_air(c, 0);
    return (uint32_t)a;
}
/* The longest S keydown of each kind.  S's control goes on MFSK when the
 * keydown it answers said its sender is control-deaf (the bit in every frame,
 * which S takes before it answers): s_ctl_for(c, my ctl_deaf) is exact for
 * an answer to my keydown, s_ctl_ms the most it can be. */
static uint32_t s_ctl_for(const car_t *c, bool deaf)
{
    return LEAD_MAX_MS + (uint32_t)(deaf && c->io.pattern ? level_air(c, 0) : mode_air(ARQ_CONTROL_MODE)) + TAIL_MS;
}
static uint32_t s_ctl_ms(const car_t *c) { return LEAD_MAX_MS + ctl_air_max(c) + TAIL_MS; }
static uint32_t s_round_ms(const car_t *c, int lv, int n) { return LEAD_MAX_MS + (uint32_t)round_air(c, lv, n) + TAIL_MS; }
static uint32_t s_pat_ms(void) { return LEAD_MAX_MS + PATTERN_AIR_MS + TAIL_MS; }
static uint32_t r_cap_ms(const car_t *c)
{
    uint32_t m = 0;
    for (int lv = 0; lv < CAR_NLEVELS; lv++)
        if (s_round_ms(c, lv, peer_keydown_cap(c, lv)) > m) m = s_round_ms(c, lv, peer_keydown_cap(c, lv));
    return m;
}
static uint32_t d_of_mode(int mode) { return mercury_mode_is_mfsk(mode) ? D_MFSK_MS : D_OFDM_MS; }
uint32_t car_decode_bound_ms(int mode) { return d_of_mode(mode); }
/* The slot period of an anchor S learned up to d late, whose rounds are at
 * most r: the round, then room for M to hear it end (however late it began)
 * and answer with control, guarded.  A continuation slot opens only after
 * that.  r is what both ends know of the anchor: the round a poll asked
 * for, or a full floor round after a pattern (continuations exist only at
 * the floor). */
static uint32_t slot_period(const car_t *c, uint32_t d, uint32_t r)
{
    return r + d + (c->io.pattern ? D_MFSK_MS : D_OFDM_MS) + 2 * TURN_G_MS + s_ctl_ms(c);
}
static uint32_t r_floor_ms(const car_t *c) { return s_round_ms(c, 0, peer_keydown_cap(c, 0)); }

uint32_t car_peer_keydown_max_ms(const car_t *c) { return c ? r_cap_ms(c) : 0; }

/* ---- M: where S may be ---- */
static uint64_t mslot_lo(const car_t *c, const car_mlog_t *l, int i)
{
    (void)c;
    return l->e + l->tg + (uint64_t)i * l->p;
}
static uint64_t mslot_hi(const car_t *c, const car_mlog_t *l, int i) { return mslot_lo(c, l, i) + l->d + l->r; }

static void m_log_add(car_t *c, uint64_t e)
{
    /* My keydown before this one ended at prev_e: data of S's heard since is
     * a round this keydown answers (m_watch).  Both are times on my clock,
     * the io's now: prev_e when that keydown's TX ended (car_on_tx_done),
     * peer_data_ms when a frame of S's was decoded (m_on_data), which is
     * after it left the air by the decode latency -- so later, never sooner,
     * than its true time.  A frame decoded after prev_e was on the air after
     * my keydown, as a half-duplex link has it: S keys only once mine is over. */
    uint64_t prev_e = c->nmlog ? c->mlog[c->nmlog - 1].e : 0;
    bool after_round = c->peer_data_ms && c->peer_data_ms > prev_e;
    int keep = 0;
    for (int j = 0; j < c->nmlog; j++)
        if (mslot_hi(c, &c->mlog[j], c->mlog[j].k) + TURN_G_MS > e) c->mlog[keep++] = c->mlog[j];
    c->nmlog = keep;
    if (c->nmlog == CAR_MLOG) {                  /* cannot happen: slots expire faster */
        memmove(c->mlog, c->mlog + 1, sizeof(c->mlog[0]) * (CAR_MLOG - 1));
        c->nmlog--;
    }
    car_mlog_t *l = &c->mlog[c->nmlog++];
    *l = c->m_kd;
    l->e = e; l->done = 0; l->tg = TG_MS;
    l->flags = (c->m_kind == KD_PATTERN_ACK || c->m_kind == KD_PATTERN_BREAK ? CAR_LOG_PAT : 0) |
               (after_round ? CAR_LOG_AFTER_ROUND : 0);
}

/* The earliest time from s at which M may key for len ms: clear, with a guard
 * either side, of every slot S could be on the air in. */
static uint64_t m_free_from(const car_t *c, uint64_t s, uint64_t len)
{
    for (bool moved = true; moved; ) {
        moved = false;
        for (int j = 0; j < c->nmlog; j++)
            for (int i = 0; i <= c->mlog[j].k; i++) {
                if (c->mlog[j].done & (1u << i)) continue;
                uint64_t lo = mslot_lo(c, &c->mlog[j], i), hi = mslot_hi(c, &c->mlog[j], i);
                if (s < hi + TURN_G_MS && lo < s + len + TURN_G_MS) { s = hi + TURN_G_MS; moved = true; }
            }
    }
    return s;
}

/* S keys once per slot: a keydown of S's heard ending at te closes the slot
 * it went in.  Its frames say which: the M keydown it answers (by id, or
 * "a pattern"), and the slot.  And S re-anchors on every keydown of mine it
 * decodes, so once it answers one, it has abandoned the slots of every
 * keydown before it: those close too.  Unidentified (two candidates, or
 * none), only a slot that te can fall in alone is closed.
 * A keydown whose slots m_watch freed on silence alone (CAR_LOG_WATCHED) is
 * still found by a frame that names it: S did answer it, I missed that, and
 * it is continuing.  The slots up to this one are over, the ones after it
 * open again -- S keys them while it hears nothing of mine.  Left freed, my
 * next keydown went over the next one (on air, VE4KLM <- K7EK, 2026-11-28
 * 23:16:27Z: VE4KLM decoded K7EK's slot-1 round of a poll whose slots it
 * had freed, answered with a round K7EK missed, and keyed its "no answer"
 * repeat 0.7 s before K7EK's slot 2; both were lost). */
static void m_close_from(car_t *c, int j, int i)
{
    c->mlog[j].done |= (uint8_t)(1u << i);
    for (int o = 0; o < j; o++) c->mlog[o].done = 0xFF;
}
static void m_close_slot(car_t *c, uint64_t te, int mk, bool pat, int slot)
{
    uint32_t ds = c->io.pattern ? D_MFSK_MS : D_OFDM_MS;
    int hj = -1, hits = 0;
    if (slot >= 0) {
        for (int j = 0; j < c->nmlog; j++) {
            const car_mlog_t *l = &c->mlog[j];
            if (slot > l->k || ((l->done & (1u << slot)) && !(l->flags & CAR_LOG_WATCHED))) continue;
            bool lpat = l->flags & CAR_LOG_PAT;
            if (pat ? !lpat : (lpat || l->mk != mk)) continue;
            if (mslot_lo(c, l, slot) <= te && te <= mslot_hi(c, l, slot) + ds) { hits++; hj = j; }
        }
        if (hits == 1) {
            car_mlog_t *l = &c->mlog[hj];
            if (l->flags & CAR_LOG_WATCHED) {
                l->flags = (uint8_t)((l->flags & ~CAR_LOG_WATCHED) | CAR_LOG_KEPT);
                l->done = (uint8_t)((1u << slot) - 1);
                if (slot < l->k)
                    car_trace(c, "rx: the peer's round in slot %d of a keydown whose slots I had freed -- "
                              "its %d after it are kept", slot, l->k - slot);
            }
            m_close_from(c, hj, slot);
            return;
        }
    }
    int hi_ = -1;
    hits = 0;
    for (int j = 0; j < c->nmlog; j++)
        for (int i = 0; i <= c->mlog[j].k; i++) {
            if (c->mlog[j].done & (1u << i)) continue;
            if (mslot_lo(c, &c->mlog[j], i) <= te && te <= mslot_hi(c, &c->mlog[j], i) + ds) {
                hits++; hj = j; hi_ = i;
            }
        }
    if (hits == 1) c->mlog[hj].done |= (uint8_t)(1u << hi_);
}

/* S answered my poll with a status saying it has nothing: it sent no round on
 * that anchor, and S continues only after a round of its own (s_slot), so
 * none of the poll's continuation slots will be used.  Close them all; held
 * open, an idle poll at the floor kept my next keydown off the air ~87 s
 * after it, answered or not (#384).  Only the one poll the status can be the
 * answer to: a status in its response slot, by keydown id. */
static void m_close_spent(car_t *c, uint64_t te, int mk)
{
    uint32_t ds = c->io.pattern ? D_MFSK_MS : D_OFDM_MS;
    int hj = -1, hits = 0;
    for (int j = 0; j < c->nmlog; j++) {
        const car_mlog_t *l = &c->mlog[j];
        if ((l->flags & CAR_LOG_PAT) || l->mk != mk) continue;
        if (mslot_lo(c, l, 0) <= te && te <= mslot_hi(c, l, 0) + ds) { hits++; hj = j; }
    }
    if (hits != 1 || c->mlog[hj].done == 0xFF) return;
    if (c->mlog[hj].k) car_trace(c, "rx: the peer has nothing -- its %d continuation slots are free", c->mlog[hj].k);
    m_close_from(c, hj, 0);
    c->mlog[hj].done = 0xFF;
}

/* A poll S never answered: nothing of S's on the air in its first slot.  S
 * keys a continuation slot only after a round of its own on the same anchor
 * (s_slot: anc.sent_round), so a first slot it stayed silent in leaves the
 * rest unused.  Held open, two floor polls S did not hear kept my next one
 * off the air 97 s (on air, NW8L-KA8RYU, MPD -5 dB: the FPUT's /OK came 25 s
 * after vARIM stopped waiting for it).  Carrier sense is a decoder in sync,
 * held for a caught frame's airtime (arq_fsm.c), so I sample it every
 * WATCH_MS through the slot; any sign keeps the slots.  Polls only: their
 * continuations are at the floor, which the poll bound my payload decoder
 * to, where S's round comes.  A pattern's answer may come on a rung I am not
 * listening on.  The watch is CAR_T_W, which only S uses otherwise. */
#define WATCH_MS 1000
static void m_watch(car_t *c, uint64_t now)
{
    if (!c->master) return;
    /* Sample first: the fire at a slot's end decides on last_carrier_ms, and
     * a carrier still on the air then must keep the slots. */
    (void)peer_keyed(c, now);                    /* sets last_carrier_ms */
    uint64_t next = 0;
    bool freed = false;
    for (int j = 0; j < c->nmlog; j++) {
        car_mlog_t *l = &c->mlog[j];
        if (!l->k || (l->flags & (CAR_LOG_PAT | CAR_LOG_KEPT)) || (l->done & 1u)) continue;
        uint64_t lo = mslot_lo(c, l, 0), hi = mslot_hi(c, l, 0);
        if (now < hi) {
            uint64_t t = now < lo ? lo : now + WATCH_MS;
            if (t > hi) t = hi;
            if (!next || t < next) next = t;
        } else if (c->last_carrier_ms < lo && (l->flags & CAR_LOG_AFTER_ROUND)) {
            /* After a round of S's I heard: S is mid-stream, and its
             * silence is no sign it has stopped.  It missed this poll, and
             * continues the round I heard; or it answered and I missed that,
             * and continues this one -- a continuation either way.  Freed, my
             * next keydown went over it (on air, VE4KLM <- K7EK 2026-11-24
             * 23:51Z and 23:52Z: a floor round neither decoded nor sensed,
             * and the poll after it keyed 1.3 s into K7EK's continuation). */
            car_trace(c, "rx: nothing on the air in the peer's answer slot -- after its round, its %d continuation slots are kept", l->k);
            l->flags |= CAR_LOG_KEPT;        /* the slots as they are, the answer's guard too */
        } else if (c->last_carrier_ms < lo) {
            car_trace(c, "rx: nothing on the air in the peer's answer slot -- its %d continuation slots are free", l->k);
            l->done = 0xFF;
            l->flags |= CAR_LOG_WATCHED;
            freed = true;
        }
    }
    if (next) arm(c, CAR_T_W, next);
    /* A keydown held for those slots goes now, if nothing else holds it. */
    if (freed && c->m_state == MS_PLAN && !c->tx_busy) arm(c, CAR_T_M, now);
}

/* ---- keydowns, either end ---- */
/* The size of my last poll that asked for frames.  A "done" poll (n = 0)
 * keeps it, negative: the peer may still send a round on its own turn after
 * it, and that round is no answer to the old size: with its tail lost it was
 * scored as that many frames, most of them never sent (#507, as #502 on the
 * REQ path).  rx_measure and rx_next read poll_n as it is, so a negative one
 * never raises a round; everything else takes the size. */
static int asked_n(const car_t *c) { return c->poll_n < 0 ? -c->poll_n : c->poll_n; }

/* A poll: what I still need of the peer's blocks, and its next round --
 * with my own round after it, in the same keydown, when with_round and I have
 * one: both directions in one exchange (the poll names the round's rung and
 * size, so a receiver that decodes only the poll knows when the keydown
 * ends).  Returns the frames of my round. */
static int send_poll_ex(car_t *c, int lv, int n, uint8_t id, bool with_round, bool m_end)
{
    car_frame_t *fr = c->txbuf;
    msg_t m;
    fill_poll(c, &m);
    m.type = M_POLL;
    /* ...saying my application has hung up: M with all of mine then ends
     * the session (peer_ended), whatever it still has for me.  Once said
     * only with all of M's: M's data after the hang-up, unread here, then
     * held the session up to the drain budget (peer_direction_unread). */
    m.ending = !c->master && c->end_req == CAR_END_WISH;
    /* ...or, from M, its last ack after its application hung up (#585): no
     * slot follows it */
    if (m_end) m.ending = true;
    m.poll_id = id;
    m.level = lv; m.n = n;
    c->poll_id = id;
    c->seq_at_ask = c->deliver_seq;
    c->polled_loss = m.loss16 / 15.0;
    c->rx_break = false; c->floor_patterns = 0;
    c->floor_streaming = false;
    if (n) { c->poll_level = lv; c->poll_n = n; bind_rx(c, lv); }
    else if (c->name_lv > 0) {                /* an ack saying where I listen next */
        m.level = c->name_lv;
        c->poll_level = c->name_lv; bind_rx(c, c->name_lv);
        /* ...the rung M's rounds come on now, as M takes it (its ok_lv): a
         * later poll's fallback (CAR_T_W) comes back here, where M's does */
        c->s_prev_lv = c->name_lv;
    } else if (!c->master && c->io.pattern && c->ctl_deaf && c->rx_level > 0) {
        /* ...or, hearing M below the control mode, the floor: my ack carries
         * ctl_deaf, so M's next poll comes there (ctl_on_floor), and
         * s_idle_rung named the floor by naming nothing.  Left on the rung
         * of my last poll, I missed every MFSK poll of M's until the
         * S_FALLBACK_MS fallback: on air, VE4KLM (K7EK's forward, 4 Dec 2026
         * 23:09Z) 85 s, its 3-byte reply never sent before BPQ32's ABORT;
         * KG9NI (19:57Z) 90 s. */
        c->poll_level = 0; bind_rx(c, 0);
    } else if (!c->master && g_short_rung && c->peer_short && c->rx_level > 0)
        /* ...or where I listen now: every ack says, or a repeat of one that
         * was lost, naming nothing, left M on a rung I had left
         * (specs/rungs/RungAgreement.tla, Agree) */
        m.level = c->rx_level;
    if (!n && c->poll_n > 0) c->poll_n = -c->poll_n;   /* asked for nothing (asked_n) */
    c->name_lv = 0;
    c->round_seen = 0; c->round_frames = n; c->status_seen = false;
    c->done_in_round = 0; c->round_fresh = false; c->rx_tail = false;
    int nd = 0;
    /* My round rides after the poll -- or, where its first frame has room,
     * the poll rides in it: 14 bytes there instead of a control frame of
     * 3.7 s.  Losing that frame loses the poll; the peer then answers my
     * round alone, which my slot allows.  Only on a rung my last round got
     * an answer on: the peer listens there.  A probe's poll inline went with
     * it to a peer that had gone back to its last rung, and it never heard
     * that I polled -- nor told me to leave the dead rung (sim, cliff:5 both
     * ways: 326 -> 614 s). */
    bool inl = with_round && inline_poll(c);
    int rn = with_round && c->tx_level >= 0 ? round_n(c) : 0;
    if (!inl) rn = behind_ctl_n(c, c->tx_level, rn);   /* none fits: the poll alone, my round its own keydown */
    if (rn > 0) {
        nd = build_round(c, c->tx_level, rn, id, inl ? fr : fr + 1, inl ? INLINE_CTL : 0);
        if (nd) {
            if (!inl) fr[1].gap_ms = CHAIN_GAP_MS;
            c->last_lv = c->tx_level; c->last_nf = nd; c->last_mk = id;
            c->traffic = true;
            /* the peer may answer my round with a pattern, having none of its own */
            c->pat_waiting = c->tx_level > 0 && c->io.pattern;
            m.h_level = c->tx_level; m.h_n = nd; m.h_id = id;
            m.hi = (uint8_t)(c->next_blk_id - 1);
            m.unopened = unopened(c);
        }
    }
    if (inl && nd) {
        uint8_t *p = fr[0].bytes + FRAME_HDR;
        uint8_t flags = p[SEG_HDR - 1] & 3;           /* the first header's, set by build_round */
        uint32_t h = (uint32_t)CTL_SEG_K1 << 21 | 1u << 15;
        p[0] = (uint8_t)(h >> 24); p[1] = (uint8_t)(h >> 16); p[2] = (uint8_t)(h >> 8); p[3] = (uint8_t)h | flags;
        encode_ctl(&m, p + SEG_HDR);
        keydown(c, fr, nd);
        return nd;
    }
    put_ctl(c, &fr[0], &m);
    keydown(c, fr, 1 + nd);
    return nd;
}
static void send_poll(car_t *c, int lv, int n, uint8_t id) { send_poll_ex(c, lv, n, id, false, false); }

/* A round answered with a pattern: another of the same size comes next. */
static void send_pattern(car_t *c, int kind)
{
    c->rx_break = false;
    c->seq_at_ask = c->deliver_seq;
    if (c->poll_level == 0)
        c->poll_n = keydown_cap(c, 0);     /* what a sender streaming the floor sends */
    else
        c->poll_n = asked_n(c);            /* the same again: it asks for frames */
    c->round_seen = 0; c->round_frames = c->poll_n; c->status_seen = false;
    c->done_in_round = 0; c->round_fresh = false; c->rx_tail = false;
    c->tx_busy = true;
    c->io.pattern(c->io.ctx, kind);
}

static void send_status(car_t *c, uint8_t id)
{
    car_frame_t *fr = c->txbuf;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_STATUS; m.poll_id = id;
    m.hi = (uint8_t)(c->next_blk_id - 1); m.snr_db = my_snr(c);
    m.ctl_deaf = c->ctl_deaf;
    m.has_data = has_data(c); m.unopened = unopened(c);
    stamp_hint(c, &m);
    put_ctl(c, &fr[0], &m);
    keydown(c, fr, 1);
}

/* My round as the peer last directed, its frames naming keydown id.  With
 * nothing to send, a status instead: false. */
/* The frames my next round takes.  S's keydowns are held to what M allowed,
 * but M's rounds are its own: when one frame more than the receiver asked
 * for finishes what I have to send, M sends it.  Otherwise the last few
 * bytes cost a poll and a round of their own (sim, awgn:0.1: an 8 KB
 * transfer's last 116 bytes took 10 s of 58).  Above the floor only: a floor
 * round carries one block. */
static int round_n(const car_t *c)
{
    int n = c->tx_n;
    int cap = keydown_cap(c, c->tx_level > 0 ? c->tx_level : 0);
    if (n > cap) return cap;          /* a peer that asked for more: my own cap */
    if (!c->master || c->tx_level <= 0 || n >= cap) return n;
    double margin = c->tx_loss * 1.3 + 0.05;
    int pieces = 0;
    for (int b = 0; b < c->nsb; b++) pieces += (int)ceil(c->sb[b].need * (1.0 + margin));
    size_t pend = app_pending(c);
    if (pend) pieces += (int)ceil((double)(pend + BLOCK_CHECK) / piece_of(c) * (1.0 + margin)) + 1;
    int ppf = pieces_per_frame(c, c->tx_level);
    return pieces > n * ppf && pieces <= (n + 1) * ppf ? n + 1 : n;
}

static bool send_round(car_t *c, uint8_t id)
{
    car_frame_t *fr = c->txbuf;
    int nf = build_round(c, c->tx_level, round_n(c), id, fr, 0);
    if (!nf) { send_status(c, id); return false; }
    c->floor_waiting = c->tx_level == 0 && c->io.pattern;
    c->pat_waiting = c->tx_level > 0 && c->io.pattern;
    c->last_lv = c->tx_level; c->last_nf = nf; c->last_mk = id;
    c->traffic = true;
    keydown(c, fr, nf);
    return true;
}

/* M: no answer to my round.  Its rung and size go with the ask, so a receiver
 * that heard none of it can score the loss. */
static void send_req(car_t *c, uint8_t id)
{
    car_frame_t *fr = c->txbuf;
    msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = M_REQ; m.poll_id = id;
    m.level = c->last_lv >= 0 ? c->last_lv : 0; m.n = c->last_nf; m.h_id = c->last_mk;
    m.has_data = has_data(c); m.unopened = unopened(c);
    m.hi = (uint8_t)(c->next_blk_id - 1); m.snr_db = my_snr(c); m.ctl_deaf = c->ctl_deaf;
    stamp_hint(c, &m);
    put_ctl(c, &fr[0], &m);
    keydown(c, fr, 1);
}

/* My round came back answered by a pattern.  False if no round of mine was
 * out to answer. */
static bool tx_on_pattern(car_t *c, int kind)
{
    if (!(c->floor_waiting || c->pat_waiting)) return false;
    car_trace(c, "tx pattern %s on lv=%d", kind == CAR_PATTERN_BREAK ? "BREAK" : "ACK", c->tx_level);
    if (c->pat_waiting) {
        /* Above the floor an ACK says the round came whole: what I sent of
         * each block is in.  A BREAK, that it lost some, not what: I go on as
         * after an ACK, and the next poll names the pieces still missing.
         * Taking the polled loss off instead repeats pieces that are in (sim:
         * 2 % slower).  The blocks stay open until a poll retires them -- a
         * wrong guess costs pieces, never data. */
        c->pat_waiting = false;
        for (int b = 0; b < c->nsb; b++) {
            car_sblock_t *sb = &c->sb[b];
            sb->need = sb->need > sb->round_sent ? sb->need - sb->round_sent : 0;
            sb->round_sent = 0;
        }
        return true;
    }
    c->floor_waiting = false;
    c->floor_silent = 0;
    c->tx_n = keydown_cap(c, 0);              /* streaming: full floor rounds */
    /* "The block you are on is in": only for the block my last round carried,
     * and never for one the receiver cannot have decoded yet.  It stops the
     * block; only a poll retires it (spec risk R5, specs/carousel). */
    for (int b = 0; kind == CAR_PATTERN_BREAK && b < c->nsb; b++)
        if (c->sb[b].id == c->floor_blk && c->sb[b].sent >= c->sb[b].K) {
            c->sb[b].stopped = true;
            c->sb[b].need = 0;
            c->sb[b].resend = -1;
        }
    return true;
}

/* ---- the receiver's answer to a round, either end ---- */
/* At the floor a round is answered by a pattern, with a real poll every
 * FLOOR_POLL_EVERY rounds -- or every FLOOR_POLL_EVERY_DEEP deep below the
 * floor's exit, where a poll cannot take the session off it.  Not with data
 * of my own: the poll's has_data is what tells the peer. */
static int floor_poll_every(const car_t *c)
{
    bool deep = c->snr_valid && c->snr_ema < ARQ_SNR_MIN_DATAC15_DB - FLOOR_DEEP_DB && !has_data(c);
    return deep ? FLOOR_POLL_EVERY_DEEP : FLOOR_POLL_EVERY;
}

static void rx_trace(car_t *c)
{
    if (!c->io.trace) return;
    char gp[120] = ""; int p = 0;     /* empty until a rung has been measured */
    for (int l = 0; l < CAR_NLEVELS && p < (int)sizeof gp - 24; l++)
        if (c->rung[l].rounds)
            p += snprintf(gp + p, sizeof gp - (size_t)p, " %d:%.0f/%.2f%s", l, 1000.0 * level_goodput(c, l),
                          level_delivery(c, l), level_allowed(c, l) ? "" : "x");
    car_trace(c, "rx round lv=%d seen=%d/%d status=%d snr=%.1f%s gp[lv:B/s/deliv]%s",
              c->master ? c->poll_level : c->round_lv, c->round_seen, c->round_frames, c->status_seen, c->snr_ema,
              c->snr_valid ? "" : "?", gp);
}

/* A round of M's scored as so many frames: rx_measure's count, or the one a
 * REQ names (s_answer). */
static void rx_score(car_t *c, int lv, int frames, uint64_t now)
{
    double loss = 1.0 - (double)c->round_seen / frames;
    if (loss < 0) loss = 0;
    c->loss_est = 0.5 * c->loss_est + 0.5 * loss;
    measure_level(c, lv, frames, loss, now);
}

/* S: the most frames M's round on lv can have held -- what fits between the
 * end of my keydown, which M answered, and the round's end as its frames
 * said (anc.eh), to the nearest frame.  0: not known. */
static int s_round_fit(const car_t *c, int lv)
{
    if (c->master || !c->s_tx_end || !c->anc.on || c->anc.kind != ANC_ROUND ||
        c->anc.eh <= c->s_tx_end + TAIL_MS)
        return 0;
    uint64_t gap = burst_gap_ms(c, lv), per = level_air(c, lv) + gap;
    return (int)((c->anc.eh - TAIL_MS - c->s_tx_end + gap + per / 2) / per);
}

/* M: the same bound on S's round, which answers my last poll: S's response
 * slot opens no sooner than mslot_lo (S anchors on the poll's end as it
 * decoded it, never sooner), and I score the round once it has ended
 * (m_decide_recv, from CAR_T_M at its end).  0: not known. */
static int m_round_fit(const car_t *c, int lv, uint64_t now)
{
    if (!c->master) return 0;
    const car_mlog_t *l = NULL;
    for (int j = 0; j < c->nmlog; j++)
        if (!(c->mlog[j].flags & CAR_LOG_PAT) && c->mlog[j].mk == c->poll_id && (!l || c->mlog[j].e > l->e)) l = &c->mlog[j];
    if (!l) return 0;
    uint64_t lo = mslot_lo(c, l, 0);
    if (now <= lo + TAIL_MS) return 0;
    uint64_t gap = burst_gap_ms(c, lv), per = level_air(c, lv) + gap;
    return (int)((now - TAIL_MS - lo + gap + per / 2) / per);
}

/* A round's size is what its frames say, and what its time says: no frame
 * tells of one lost before the first heard (nothing numbers them from the
 * round's start), so with its last frame heard a round of 5 that brought only
 * that one read as "1 of 1, whole" (on air, 10 Dec 2026, 80 m; a quarter of
 * such rounds in the sim).  With the tail lost,
 * seen + left counted the lost frames as never sent, and a NVIS round of 7 that brought 3 read as "3 of 3, whole" (sim, nvis
 * seed 3: a "same again" pattern, and the loss unscored).  Without the tail,
 * the round is taken to be what I asked for -- if I asked for frames: after
 * a "done" poll, poll_n is negative (asked_n) -- and no more than fits in
 * its time (s_round_fit): a sender with less than I asked for sends a
 * shorter round, and with its last frame lost, a round of 3 asked as 6 was
 * scored 1 of 6, the frames never sent as lost (#516).  M bounds S's round
 * the same way (m_round_fit), and a round M carried with its poll is the
 * size the poll said (rx_round_declared). */
/* A round M carried with its poll (ANC_BOTH): the poll said its size
 * (h_n, kept in round_frames: s_on_data), and M knows what it sent. */
static bool rx_round_declared(const car_t *c)
{
    return !c->master && c->anc.on && c->anc.kind == ANC_BOTH;
}

static int round_fit(const car_t *c, uint64_t now)
{
    int lv = c->round_lv;
    return c->master ? m_round_fit(c, lv, now) : s_round_fit(c, lv);
}

static int rx_round_size(const car_t *c, uint64_t now)
{
    int frames = c->round_frames > 0 ? c->round_frames : 1;
    if (c->poll_n <= frames || rx_round_declared(c)) return frames;
    int fit = round_fit(c, now);
    if (!fit) return c->rx_tail ? frames : c->poll_n;
    if (fit > c->poll_n) fit = c->poll_n;
    return fit > frames ? fit : frames;
}

static void rx_measure(car_t *c, int lv, uint64_t now)
{
    int frames = rx_round_size(c, now);
    if (!c->rx_tail && c->poll_n > (c->round_frames > 0 ? c->round_frames : 1))
        car_trace(c, "rx: the round's tail unheard -- scored as %d frames (asked %d%s)", frames, c->poll_n,
                  rx_round_declared(c) ? ", as its poll said" : round_fit(c, now) ? "" : ", fit unknown");
    rx_score(c, lv, frames, now);
}

/* What to ask the sender next: KD_POLL (lv, n), a pattern, or KD_DONE. */
/* What S expects of M's next round: all of what M still has to send, when
 * every block is known here and M has nothing unopened; else as M said. */
static size_t s_peer_expect(const car_t *c)
{
    if (!g_short_rung) return 0;
    int out = peer_outstanding(c);
    if (out >= 0 && !c->peer_unopened) {
        size_t want = 0;
        for (int o = 0; o < out; o++) {
            const car_rblock_t *r = &c->rb[(uint8_t)(c->rbase + o) % CAR_WIN];
            if (!r->known) return peer_backlog_bytes(c);
            if (!r->done) want += (size_t)(r->K - r->have) * (size_t)piece_of(c);
        }
        if (want) return want;
    }
    return peer_backlog_bytes(c);
}

/* The rung a poll of mine may name while I hear the peer's control only on
 * MFSK: the floor -- or, deaf by evidence (CAR_DEAF_HARD), a probe of the
 * ladder's choice, one frame (level_earned): the reading says OFDM works, and
 * only an OFDM frame decoded proves it (car_on_frame).  Where it does not (a
 * Doppler spread), the probe is lost and the rung dead, re-probed with the
 * ladder's backoff (reprobe_due); without the probe a connect that went to
 * MFSK stayed on it to the end (Go harness, itur-mq at 15 dB with the callee
 * late: 1820 s for 8 KB, 175 s without the late callee's MFSK). */
/* [arq] deaf_mfsk_keep (car_set_deaf_mfsk_keep, off): a deaf receiver keeps,
 * for whole rounds, an MFSK rung above the floor that has delivered.  There
 * the sender's control comes on the rung itself (my_ctl_mode: s_prev_lv, my
 * poll's rung), which my payload decoder hears, so a lost poll of mine does
 * not leave me where its asks cannot reach.  Without it a probe that came
 * whole earned a full round, the one-frame rule refused it, and the session
 * went back to the floor for good: on air (IONOS MPP -3 dB 4244 and WGN -3,
 * after a connect on MFSK) MFSK2K delivered its probe at -4.8 dB, 7 B/s
 * against the floor's 5, and the transfer ended on the floor at 548 B of
 * 1,024 in all four trials.  Receiver only.
 * Always so on the FSK ladder, whose 16-tone rung is what such a session
 * would leave: sim, 1 KiB after an MFSK connect, 40 seeds, mean without and
 * with it: fade:-1:1 270 -> 152 s, fade:-3:1 280 -> 178 s, cliff:-2
 * 287 -> 202 s, cliff:-6 279 -> 178 s. */
static bool g_deaf_mfsk_keep = false;
void car_set_deaf_mfsk_keep(bool on) { g_deaf_mfsk_keep = on; }
/* A rung that delivers DEAF_KEEP_P_OK of what it sends is kept, deaf by the
 * reading alone too: on air (IONOS MPP -6 dB, 4243) MFSK2K delivered 9 of 10
 * at 8 B/s, one round lost its tail, and the receiver asked for the floor at
 * 6 B/s: 778 B of 1,024. */
#define DEAF_KEEP_P_OK 0.6
static bool deaf_mfsk_keeps(const car_t *c, int lv)
{
    if (!(g_deaf_mfsk_keep || car_fsk_ladder(c)) || c->master || lv <= 0 || !mercury_mode_is_mfsk(lmode(c, lv))) return false;
    double sent = c->rung[lv].sent, got = sent - c->rung[lv].lost;
    /* Deaf by evidence (CAR_DEAF_HARD, _LOSS): any frame it delivered, data
     * of my own or not.  The rule below for data of my own costs here: sim,
     * 1 KB both ways after an MFSK connect, 20 seeds, with it for these
     * too: asym:-6:3 349 -> 459 s, cliff:-6 550 -> 623 s, fade:-5:1
     * 610 -> 647 s; asym:-9:3 8 KB both ways 10/10 intact either way. */
    if (c->ctl_deaf == CAR_DEAF_HARD || c->ctl_deaf == CAR_DEAF_LOSS) return got >= 0.5;
    /* Deaf by the reading alone (CAR_DEAF_SNR): a rung whose record says it
     * delivers, from its first frame -- on air (IONOS MPP -6 dB, 4243) the
     * MFSK2K probe came whole at -4.8 dB, its reading made me deaf in the
     * same instant, and the session stayed on the floor to the end (548 B).
     * Not with data of my own: turns that go both ways left my decoder on
     * the floor while the sender's rounds came on MFSK2K, and neither end
     * heard the other again (sim, asym:-9:3 both ways: 5,400 B of 8,192 in
     * 8 h). */
    return c->ctl_deaf == CAR_DEAF_SNR && !has_data(c) && sent >= 1.0 && got >= DEAF_KEEP_P_OK * sent;
}

static int deaf_rung_at(const car_t *c, int lv)
{
    if (!c->ctl_deaf || !c->io.pattern) return lv;
    if (deaf_mfsk_keeps(c, lv)) return lv;
    /* Deaf by the reading alone, an MFSK rung above the floor on a steady
     * link (floor_leave_db, steady_climb): the sender's control to me goes
     * on the rung my poll named (my_ctl_mode), which my payload decoder
     * hears; a probe, then whole rounds while it delivers DEAF_KEEP_P_OK of
     * what it sends, the bar deaf_mfsk_keep's rule asks too: one frame
     * delivered does not keep a rung at its cliff.  Not with data of my own:
     * turns that go both ways left my decoder on the floor while the sender's
     * rounds came on MFSK2K, and neither end heard the other again (sim,
     * asym:-9:3 both ways: 5,400 B of 8,192 in 8 h). */
    if (c->ctl_deaf == CAR_DEAF_SNR && lv > 0 && mercury_mode_is_mfsk(lmode(c, lv)) && link_steady(c) &&
        !has_data(c)) {
        double sent = c->rung[lv].sent, got = sent - c->rung[lv].lost;
        return level_earned(c, lv) <= 1 || (sent >= 1.0 && got >= DEAF_KEEP_P_OK * sent) ? lv : 0;
    }
    return (c->ctl_deaf == CAR_DEAF_HARD || c->ctl_deaf == CAR_DEAF_LOSS) && lv > 0 && level_earned(c, lv) <= 1
         ? lv : 0;
}

/* deaf_rung_at, and where it refuses the ladder's rung, on the FSK ladder, the
 * highest MFSK rung below it that has delivered, not the floor.  On air (IONOS
 * MPP +3 dB 4243): a connect on MFSK (CAR_DEAF_HARD), MFSK2K 1/1, the 16-tone
 * rung 1/1 at 14 B/s, the PSK3 probe whole; the PSK3 round refused, the
 * session went to the floor at 6 B/s and ended at 877 B of 1,024 in 180 s (70 s
 * otherwise).  Only deaf by the connect's mode, and only where my reading
 * still clears the rung's threshold: deaf by the reading, or after a drop,
 * the rung's record is the old channel's (sim, step:0:-10:60, 30 seeds: B's
 * longest silence a median 121 s with any deafness and no reading test,
 * under 95 s so). */
static int deaf_rung(const car_t *c, int lv)
{
    int r = deaf_rung_at(c, lv);
    if (r || lv <= 0 || !car_fsk_ladder(c) || c->ctl_deaf != CAR_DEAF_HARD || !c->snr_valid) return r;
    for (int k = lv - 1; k > 0; k--)
        if (deaf_mfsk_keeps(c, k) && c->snr_ema >= level_min_db(c, k)) {
            car_trace(c, "rx: lv=%d refused, I hear the peer below the control mode: lv=%d, an MFSK rung that delivered, not the floor",
                      lv, k);
            return k;
        }
    return 0;
}

/* What S takes the peer's next message to be, for no_marginal_probe: what
 * it said, or, with nothing said (BL_NONE), as long as its last one. */
static size_t s_probe_want(const car_t *c)
{
    size_t want = s_peer_expect(c);
    if (!want && c->peer_backlog == BL_NONE && c->peer_has_data && c->peer_last_msg)
        want = peer_next_guess(c);
    return want;
}

/* No probe of a rung within half the gate of its threshold for a short
 * message: one frame carries it on the rung that delivers best, and the
 * probe wins nothing for it -- it only risks the exchange.  On air (sBitx
 * bench, 2026-11-25, UUCP at 9-17 dB) short replies were asked on
 * QAM16C2 at 12 dB and a frame lost, 30-40 s each time, in 6 sessions
 * of 16.  Short is what the peer's backlog says, or, with nothing said,
 * as long as its last message -- a guess: after UUCP's short commands
 * comes a file.  So a rung with more room is still probed (the whole
 * gate cost 14 % at cliff:8, where DATAC17 carried the file), and so is
 * anything for a peer whose backlog is not short: a large one said
 * (BL_LARGE, 0 bytes in want) is not guessed short.  Every poll that names
 * the rung of the peer's data goes through here: S's (rx_next) and M's
 * (m_start_recv, offer_both; want from m_peer_expect).  From the floor
 * (best 0) the probe stays: a probe up is the only way off it. */
static int no_marginal_probe(const car_t *c, int lv, size_t want)
{
    int best = best_level(c, NULL);
    if (best > 0 && lv > best && c->snr_valid && c->snr_ema < level_min_db(c, lv) + SNR_GATE_DB / 2 &&
        want && want <= BL_SMALL_BYTES) {
        car_trace(c, "rx: a short message -- lv=%d, no probe of lv=%d", best, lv);
        return best;
    }
    return lv;
}

static int rx_next(car_t *c, uint64_t now, int *plv, int *pn)
{
    if (!peer_direction_done(c) && peer_direction_unread(c)) {
        car_trace(c, "rx -> done: my application has hung up, the rest of the peer's data unread");
        if (c->rx_run) { c->peer_last_msg = c->rx_run; c->rx_run = 0; }
        return KD_DONE;
    }
    if (peer_direction_done(c)) {
        car_trace(c, "rx -> done");
        if (c->rx_run) { c->peer_last_msg = c->rx_run; c->rx_run = 0; }
        return KD_DONE;
    }
    bool floor = c->poll_level == 0 && c->io.pattern;
    int lv = no_marginal_probe(c, choose_level(c, now), s_probe_want(c));
    /* Leave the floor only when a poll can reach the sender: asking for
     * another rung re-binds my decoder to it at once.  And a receiver that
     * hears the peer's control only on MFSK stays there (deaf_rung). */
    if (floor && lv > 0 && !(c->snr_valid && c->snr_ema >= floor_leave_db(c, lv))) lv = 0;
    /* More than half of a round of three or more lost, and some of it heard
     * (so my poll was): the next round goes one rung lower, on this round's
     * evidence alone.  The goodput average took several such rounds to leave a
     * rung (on air, N3JXB <- K7EK, 80 m, 10 Dec 2026 05:42Z: DATAC1 asked for
     * three minutes while most of it was lost, then 6 of 7 on DATAC3).  Never
     * to the floor.  The argmax decides again after it, on the lower rung's new
     * score too: it can stay there until the upper one is probed again.
     * The round there is as long as the one lost, not the one frame a rung
     * not yet measured has earned: on air (PU2UIT-7 <- PU2UIT-4, 6985 kHz,
     * 15 Dec 2026) every drop (DATAC3 -> PSK3, PSK3 -> MFSK2K) asked for one
     * frame, and in three of four the next poll went straight back up. */
    int sent = rx_round_size(c, now), drop_lv = -1;
    if (lv > 1 && lv == (c->master ? c->poll_level : c->round_lv) && !c->status_seen &&
        c->round_seen > 0 && sent >= 3 && 2 * c->round_seen < sent) {
        car_trace(c, "rx: %d of %d frames lost on lv=%d -- a rung lower", sent - c->round_seen, sent, lv);
        drop_lv = --lv;
    }
    lv = deaf_rung(c, lv);
    /* A pattern answers a sender that is streaming the floor: one of its
     * floor rounds has come since my last poll. */
    if (c->round_seen > 0 && c->poll_level == 0) c->floor_streaming = true;
    /* A BREAK only stops a block: the sender holds it until a poll, and opens
     * a new one only while its blocks span fewer than CAR_WIN ids. */
    bool window_full = c->peer_hi_known && (uint8_t)(c->peer_hi + 1 - c->polled_base) >= CAR_WIN - 2;
    /* A sender whose every block is stopped sends repair of the oldest until
     * a poll comes: two rounds in a row of nothing new. */
    if (c->round_seen > 0) c->stale_rounds = c->round_fresh ? 0 : c->stale_rounds + 1;
    bool stuck = c->stale_rounds >= 2;
    if (floor && lv == 0 && c->floor_streaming && c->floor_patterns < floor_poll_every(c) && !window_full &&
        !stuck) {
        car_trace(c, "rx -> floor pattern %s", c->rx_break ? "BREAK" : "ACK");
        c->floor_patterns++;
        return c->rx_break ? KD_PATTERN_BREAK : KD_PATTERN_ACK;
    }
    int n = lv == drop_lv && level_earned(c, lv) < sent ? poll_size_of(c, lv, now, sent) : poll_size(c, lv, now);
    {
        int sl = short_rung(c, lv, s_peer_expect(c), &n);
        if (sl != lv) car_trace(c, "rx: a small backlog -- lv=%d n=%d, not lv=%d", sl, n, lv);
        lv = sl;
    }
    /* Above the floor a round to be followed by the same again is answered
     * by a pattern: 0.64 s that reach the sender ~10 dB below a poll, where
     * a lost poll costs a REQ and another poll (NVIS: one poll in four, ~11 s
     * each).  An ACK says the round came whole; a BREAK (above the floor)
     * that it lost some, no more than my last poll told the sender -- a worse
     * round is polled.  Not to a sender whose window is full (only a poll retires its blocks). */
    int frames = rx_round_size(c, now);
    double loss = 1.0 - (double)c->round_seen / frames;
    /* ...a round that came on the rung I asked for: a sender that missed my
     * poll keeps on where it was, and a pattern to that kept it there (sim,
     * step:-12:10 seed 27: DATAC3 asked, floor rounds answered by patterns
     * "for DATAC3" at +10 dB). */
    if (c->io.pattern && lv > 0 && lv == c->poll_level && c->rx_level == c->poll_level &&
        n == asked_n(c) && !c->status_seen &&
        c->round_seen > 0 && loss <= c->polled_loss + 0.05 &&
        c->floor_patterns < FLOOR_POLL_EVERY && !window_full) {
        bool whole = c->round_seen >= frames;
        car_trace(c, "rx -> pattern %s (lv=%d n=%d)", whole ? "ACK" : "BREAK", lv, n);
        c->floor_patterns++;
        return whole ? KD_PATTERN_ACK : KD_PATTERN_BREAK;
    }
    car_trace(c, "rx -> poll lv=%d n=%d", lv, n);
    *plv = lv; *pn = n;
    return KD_POLL;
}

/* A frame of the peer's round: its pieces, and (counts) toward the round. */
static void rx_frame(car_t *c, const msg_t *m, int lv, bool counts)
{
    take_pieces(c, m);
    if (m->nseg) c->rx_data_lv = lv;
    bool floor_frame = lv == 0 && c->poll_level == 0 && c->io.pattern;
    if (floor_frame) c->floor_streaming = true;
    if (counts || floor_frame) {
        c->round_seen++;
        /* The frames say how many there are, each counting the ones after it:
         * one lost between two heard stays in the size. */
        int size = c->round_seen + m->left;
        if (c->round_seen == 1 || size > c->round_frames) c->round_frames = size;
        c->round_lv = lv;
        if (!m->left) c->rx_tail = true;
    }
    deliver_in_order(c);
}

/* ---- M: deciding, and keying when it may ---- */
static void m_enter(car_t *c, int phase, uint64_t now)
{
    if (c->phase == phase) return;
    c->phase = phase;
    c->phase_start = now;
    static const char *P[] = { "idle", "sending", "polling the peer" };
    car_trace(c, "turn: %s", P[phase]);
}

static void m_plan(car_t *c, int kind, int lv, int n)
{
    c->plan = kind; c->plan_lv = lv; c->plan_n = n;
    c->m_state = MS_PLAN;
}

static uint64_t kind_len(const car_t *c, int kind)
{
    uint64_t head = 110 + nav_lead(c);
    switch (kind) {
    case KD_ROUND:         return head + round_air(c, c->tx_level, round_n(c)) + TAIL_MS;
    case KD_BOTH:          if (inline_poll(c))
                               return head + round_air(c, c->tx_level, round_n(c)) + TAIL_MS;
                           return head + mode_air(my_ctl_mode(c)) +
                                  CHAIN_GAP_MS + round_air(c, c->tx_level, behind_ctl_n(c, c->tx_level, round_n(c))) +
                                  TAIL_MS;
    case KD_PATTERN_ACK:
    case KD_PATTERN_BREAK: return 110 + PATTERN_AIR_MS + TAIL_MS;
    default:               return head + mode_air(my_ctl_mode(c)) + TAIL_MS;
    }
}
static uint64_t plan_len(const car_t *c) { return kind_len(c, c->plan); }

static void m_note(car_t *c, int kind, uint32_t r, uint32_t d, int k, uint32_t rp)
{
    c->m_kind = kind; c->m_kd.r = r; c->m_kd.d = d; c->m_kd.k = (uint8_t)k;
    c->m_kd.p = k ? slot_period(c, d, rp) : 0;
}
static uint32_t my_ctl_d(const car_t *c) { return d_of_mode(my_ctl_mode(c)); }

static void m_key_plan(car_t *c)
{
    int kind = c->plan;
    c->m_keyed = true;
    c->plan_not_before = 0;
    if (!c->m_heard) c->s_prev_lv = -1;      /* unanswered: S may have left its rung */
    c->kd_allowed = kind_len(c, kind);
    c->plan = KD_NONE;
    c->m_state = MS_WAIT;
    uint8_t id = c->mk;
    c->mk = (c->mk + 1) & 0x0F;
    c->m_kd.mk = id;
    c->m_heard = false; c->s_answered = false;
    c->floor_waiting = c->pat_waiting = false;
    uint32_t ctl = s_ctl_for(c, c->ctl_deaf);  /* S answers this keydown's bit */
    switch (kind) {
    case KD_POLL: {
        int lv = c->plan_lv, n = c->plan_n;
        uint32_t rr = n ? s_round_ms(c, lv, n) : 0;
        int k = poll_k(c, lv, n);
        m_note(c, KD_POLL, rr > ctl ? rr : ctl, my_ctl_d(c), k, rr);
        send_poll(c, lv, n, id);
        break;
    }
    case KD_BOTH: {
        /* My poll and my round: S answers with its poll and its round, in
         * one keydown no longer than the two (no continuations: the next
         * exchange is mine to start). */
        int lv = c->plan_lv, n = c->plan_n;
        uint32_t rr = ctl + CHAIN_GAP_MS + s_round_ms(c, lv, n);
        uint32_t d = my_ctl_d(c), dr = d_of_mode(lmode(c, c->tx_level >= 0 ? c->tx_level : 0));
        m_note(c, KD_BOTH, rr, d > dr ? d : dr, 0, 0);
        if (peer_ctl_on_floor(c) && lv > 0) bind_rx(c, 0);
        if (!send_poll_ex(c, lv, n, id, true, false))            /* nothing of mine after all */
            m_note(c, KD_POLL, s_round_ms(c, lv, n) > ctl ? s_round_ms(c, lv, n) : ctl, my_ctl_d(c),
                   poll_k(c, lv, n), s_round_ms(c, lv, n));
        break;
    }
    case KD_DONE:
        /* My application has hung up: the ack says so (M_END), and its slot
         * is closed as it goes (car_on_tx_done): S's answer has no one left
         * to read it here.  The DISCONNECT then goes as soon as the ack is
         * off the air; held for that slot it waited 7-16 s, a hang-up on S's
         * last bytes taking 18-27 s where Winlink's client forces its own at
         * 30 (#384, #585).  At the floor the ack itself takes 14 s and the
         * teardown ends 31 s after the hang-up, past those 30: the client's
         * second DISCONNECT then finds the ack gone and the teardown under
         * way, which it lets carry on (fsm_disconnecting; the sim's
         * test_car_caller_hangup_at_floor_survives_second_disconnect).  An
         * S before this reads an ordinary ack, and answers only with data
         * its application wrote after it: then the DISCONNECT's retry. */
        m_note(c, KD_DONE, ctl, my_ctl_d(c), 0, 0);
        send_poll_ex(c, 0, 0, id, false, c->hung_up);
        break;
    case KD_PATTERN_ACK:
    case KD_PATTERN_BREAK: {
        /* S answers with its next round, as it last understood my polls.
         * When I heard the round I answer, answering my latest poll, I know
         * which: above the floor the same again, with no continuations; at
         * the floor a full floor round, continued while it hears nothing.
         * Otherwise any round, and continuations if it is at the floor.  A
         * pattern carries no control-deaf bit: S's status may be either mode. */
        uint32_t cm = s_ctl_ms(c), r = r_cap_ms(c);
        bool known = c->round_seen > 0, floor = c->poll_level == 0 && c->io.pattern;
        if (known) r = floor ? r_floor_ms(c) : s_round_ms(c, c->poll_level, asked_n(c));
        int k = c->io.pattern && (!known || floor) ? K_FLOOR : 0;
        m_note(c, kind, r > cm ? r : cm, D_PAT_MS, k, r_floor_ms(c));
        send_pattern(c, kind == KD_PATTERN_BREAK ? CAR_PATTERN_BREAK : CAR_PATTERN_ACK);
        break;
    }
    case KD_ROUND:
        /* S answers my round with its poll or a pattern, which I listen for:
         * its control comes on MFSK when I hear it below the control mode. */
        m_note(c, KD_ROUND, ctl > s_pat_ms() ? ctl : s_pat_ms(), d_of_mode(lmode(c, c->tx_level)), 0, 0);
        if (peer_ctl_on_floor(c)) bind_rx(c, 0);
        if (!send_round(c, id)) m_note(c, KD_REQ, ctl, my_ctl_d(c), 0, 0);  /* a status went */
        break;
    default:
        m_note(c, KD_REQ, ctl, my_ctl_d(c), 0, 0);
        if (peer_ctl_on_floor(c)) bind_rx(c, 0);
        send_req(c, id);
        break;
    }
    if (c->m_kind != KD_BOTH) c->offered = false;   /* it went as something else */
    if (kind == KD_ROUND || kind == KD_BOTH) c->s_prev_lv = -1;  /* my round: S answers anew */
}

/* A request/response application answers a delivery within a second (on
 * air, UUCP: 0.14-0.89 s, mostly 0.6-0.9).  An ack-only DONE keyed before the
 * answer came made it wait out S's slot after the ack, 7-11 s, four or five
 * times a call; S's answer, keyed before it, left M to find out at its next
 * idle poll.  So after a delivery that completed the peer's direction, the
 * ack waits this long for an answer to carry -- and S's answer up to half
 * its lateness allowance, which its slot already holds. */
#define APP_GRACE_MS 1000
/* My ack could carry data of mine that came: both ways in one exchange. */
static bool ack_can_carry(const car_t *c, uint64_t now)
{
    int lv = choose_level(c, now);
    if (c->ctl_deaf && c->io.pattern) lv = 0;
    return both_ok(c, lv);
}

/* Key the planned keydown now if no slot of S's is in the way; else when. */
static void m_try(car_t *c, uint64_t now)
{
    if (c->tx_busy || c->plan == KD_NONE) return;
    /* Data of mine came after I chose to ack the peer's direction: the ack
     * goes with my round, both ways in one exchange.  A request/response
     * application answers within a few hundred ms of a delivery, inside the
     * turnaround before I key: on air a UUCP reply came 0.19 s after the
     * choice, and waited out S's slot after the ack (7 s, five times in a
     * 330 s call). */
    if (c->plan == KD_DONE && has_data(c)) {
        int lv = choose_level(c, now);
        if (c->ctl_deaf && c->io.pattern) lv = 0;
        if (both_ok(c, lv)) {
            car_trace(c, "tx: data came -- the ack goes with my round");
            m_enter(c, PH_RECV, now);
            c->offered = true;
            /* ...and the poll in it sized for the peer's answer, as every
             * other poll is: a UUCP reply of 10 to 15 bytes was asked on the
             * rung choose_level climbs to, DATAC1 or DATAC17 (7.4 s), and went
             * behind a control frame, not inline (on air 2026-11-16: 8 to
             * 12 s a reply, 4 s the other way).  Sim, UUCP's own messages, 30
             * seeds: cliff:10 140 -> 114 s, fade:10 209 -> 155 s; nvis a tie
             * over 90 (+0.6 %).  m_peer_expect, as m_start_recv and
             * offer_both size theirs: with the peer's direction done,
             * s_peer_expect is its backlog alone, and says 0 for a peer whose
             * last frame said BL_NONE, which left the poll on lv. */
            int n = poll_size(c, lv, now);
            int sl = short_rung(c, lv, m_peer_expect(c), &n);
            if (sl != lv) car_trace(c, "tx: the poll sized for the answer -- lv=%d n=%d, not lv=%d", sl, n, lv);
            m_plan(c, KD_BOTH, sl, n);
        } else if (!c->hung_up) {
            /* Not both ways (both_ok: the floor, a lossy link): my round
             * alone, as m_decide_recv sends it when the data comes before the
             * choice.  It acknowledges nothing (only a poll retires S's
             * blocks): the ack is still owed, and goes after it.  The ack
             * went first and the data waited out S's slot after it: 9 to 72 s
             * in 69 cases in K7EK's logs, 2026-11-19 to 12-21. */
            car_trace(c, "tx: data came -- my round goes in place of the ack");
            if (c->tx_level < 0) { c->tx_level = c->peer_snr_level; c->tx_n = 1; }
            m_enter(c, PH_SEND, now);
            m_plan(c, KD_ROUND, 0, 0);
        }
    }
    if (c->plan == KD_DONE && now < c->plan_not_before) {     /* waiting for my application */
        arm(c, CAR_T_M, c->plan_not_before);
        return;
    }
    uint64_t at = m_free_from(c, now, plan_len(c));
    /* My round does not fit before S's next slot: S may be streaming on in
     * its continuation slots, and my round would wait them all out (300 s at
     * the floor, sim cliff:-7 bidir).  A REQ fits the gap, stops the stream
     * -- S re-anchors on any keydown of mine it decodes -- and its answer
     * says where S stands on my data. */
    /* Both directions do not fit before S's next slot: the poll alone. */
    if (at > now + TURN_G_MS && c->plan == KD_BOTH && m_free_from(c, now, kind_len(c, KD_POLL)) <= now) {
        c->plan = KD_POLL;
        at = now;
    }
    /* First the largest round that fits the gap: S decodes it and drops its
     * stream as surely as a REQ, and its answer sets the size again.  Else a
     * REQ.  Whichever can start first: the gaps between S's slots come and
     * go, and waiting for the full round passed by every one that fitted
     * something shorter (sim, fade:-5 both ways: 279 s). */
    if (at > now + TURN_G_MS && c->plan == KD_ROUND) {
        int full = c->tx_n, best_n = full;
        uint64_t best = at;
        for (int n = full - 1; n >= 1; n--) {
            c->tx_n = n;
            uint64_t t = m_free_from(c, now, plan_len(c));
            if (t + TURN_G_MS < best) { best = t; best_n = n; }
        }
        c->tx_n = full;
        uint64_t treq = m_free_from(c, now, kind_len(c, KD_REQ));
        if (treq + TURN_G_MS < best) {
            if (treq <= now) {
                car_trace(c, "tx: round blocked by the peer's slots -- asking first");
                c->plan = KD_REQ;
            }
            at = treq;
        } else if (best_n < full) {
            if (best <= now) {
                car_trace(c, "tx: round blocked by the peer's slots -- %d of %d frames first", best_n, full);
                c->tx_n = best_n;
            }
            at = best;
        }
    }
    if (at > now) { note_held(c, HELD_SLOTS, 0, now, at - now); arm(c, CAR_T_M, at); return; }
    if (defer_if_busy(c, CAR_T_M, now)) return;     /* another station on the channel */
    c->held = HELD_NONE;
    m_key_plan(c);
}

/* Both directions in one exchange only above the floor, with the control
 * mode getting through both ways: at the floor the poll is a 13.5 s MFSK
 * frame on every keydown, and patterns and continuations are lost (sim,
 * cliff:-11 both ways 4900 -> 7678 s); there M takes turns instead. */
static bool both_ok(const car_t *c, int lv)
{
    /* ...and on a link that loses little: a lost exchange loses both ways
     * (sim, nvis both ways 3696 -> 4179 s). */
    return lv > 0 && c->tx_level > 0 && !ctl_on_floor(c) && !peer_ctl_on_floor(c) &&
           c->loss_est < 0.3 && c->tx_loss < 0.3 &&
           (inline_poll(c) || behind_ctl_n(c, c->tx_level, 1) > 0);   /* ...under my cap */
}

/* What M expects S to send, for the rung of a poll: the backlog S last said
 * -- and, idle, nothing said yet, a small answer: a request/response
 * application's.  One that turns out large costs a short round, then the
 * poll after it is sized for it. */
static size_t m_peer_expect(const car_t *c)
{
    if (!g_short_rung || !c->peer_short) return 0;
    if (c->peer_backlog == BL_NONE) return peer_next_guess(c);
    return peer_backlog_bytes(c);
}

static void m_start_recv(car_t *c, uint64_t now)
{
    m_enter(c, PH_RECV, now);
    c->silent_polls &= ~SILENT_ASKED;
    int lv = deaf_rung(c, no_marginal_probe(c, choose_level(c, now), m_peer_expect(c)));
    int n = poll_size(c, lv, now);
    int sl = short_rung(c, lv, m_peer_expect(c), &n);
    if (sl != lv) car_trace(c, "rx: a small backlog -- lv=%d n=%d, not lv=%d", sl, n, lv);
    m_plan(c, has_data(c) && both_ok(c, lv) ? KD_BOTH : KD_POLL, sl, n);
}

static void m_decide_idle(car_t *c, uint64_t now)
{
    c->idle_poll = false;
    if (has_data(c)) {
        c->idle = false; c->idle_backoff_ms = 0;
        if (c->tx_level < 0) { c->tx_level = c->peer_snr_level; c->tx_n = 1; }
        if (offer_both(c, now)) return;
        m_enter(c, PH_SEND, now);
        m_plan(c, KD_ROUND, 0, 0);
        return;
    }
    if (c->peer_has_data && !c->hung_up) {
        c->idle = false; c->idle_backoff_ms = 0;
        m_start_recv(c, now);
        return;
    }
    /* My application has hung up and S's last data is not acknowledged yet:
     * my round went in the ack's place (m_try, m_decide_recv).  The ack goes
     * now, saying so (M_END); left to the idle poll, the DISCONNECT waited
     * for that poll and its answer (car_owes_ack): 46 s from the hang-up at
     * -4 dB in the sim, 29 s with this. */
    if (c->hung_up && car_owes_ack(c)) {
        m_enter(c, PH_IDLE, now);
        m_plan(c, KD_DONE, 0, 0);
        return;
    }
    /* Nothing either way: S cannot key without me, so ask it now and then. */
    c->idle = true;
    if (c->traffic) { c->traffic = false; c->idle_backoff_ms = 0; }
    m_enter(c, PH_IDLE, now);
    /* ...and no backing off before S has been heard: until it hears me it
     * cannot answer, nor is it connected (sim, fade:-5: one faded first ask,
     * then asks 26, 59 and 103 s later, and the callee's 60 s ACCEPT window
     * ran out between them). */
    c->idle_backoff_ms = !c->idle_backoff_ms || !c->m_heard_ever ? IDLE_POLL_MIN_MS
                       : c->idle_backoff_ms * 2 > IDLE_POLL_MAX_MS ? IDLE_POLL_MAX_MS : c->idle_backoff_ms * 2;
    c->plan = KD_NONE;
    c->m_state = MS_IDLE;
    /* The session's first ask goes at once: S is connected only once it
     * hears me, and its application often speaks first (UUCP's banner, a
     * Winlink RMS's SID).  3 s of silence opened every session. */
    arm(c, CAR_T_M, now + (c->m_keyed ? c->idle_backoff_ms : 0));
}

/* My round, offering S its turn in the same exchange: on a clean link above
 * the floor, with the poll inline (no control frame), it costs 18 bytes of my
 * first frame -- and a request/response application's answer then comes in
 * S's answer to my round, not after a poll of mine for it (two keydowns an
 * exchange, not four).  S with nothing to send answers my round as before. */
#define OFFER_RECENT_MS 120000
static bool offer_both(car_t *c, uint64_t now)
{
    if (!inline_poll(c)) return false;
    /* ...to a peer that sends: a lost answer costs the wait for the round S
     * might have sent, and offered to a peer with nothing, every probe lost
     * on a cliff cost it (sim, cliff:5 one way 155 -> 181 s).  And that has
     * sent all it had: a peer with more goes by turns, as both ways in bulk
     * -- offered every round there, a lossy link lost both ways at once
     * (sim, nvis both ways 3743 -> 3853 s over 60 seeds). */
    if (!peer_direction_done(c) || c->hung_up) return false;
    if (!c->peer_has_data && !(c->peer_data_ms && now - c->peer_data_ms < OFFER_RECENT_MS)) return false;
    int lv = no_marginal_probe(c, choose_level(c, now), m_peer_expect(c));
    if (c->ctl_deaf && c->io.pattern) lv = 0;
    if (!both_ok(c, lv)) return false;
    m_enter(c, PH_RECV, now);
    c->silent_polls &= ~SILENT_ASKED;
    c->offered = true;
    int n = poll_size(c, lv, now);
    lv = short_rung(c, lv, m_peer_expect(c), &n);
    m_plan(c, KD_BOTH, lv, n);
    return true;
}

/* My last round went out on a rung S had not had my rounds on yet, and
 * nothing came back: S, hearing nothing, went back to listening on the last
 * one it had.  Go there once, before anything else is asked or sent.  True
 * when tx_level moved. */
static bool fall_back_unconfirmed(car_t *c)
{
    if ((c->m_kind != KD_ROUND && c->m_kind != KD_BOTH) || c->ok_lv < 0 || c->last_lv == c->ok_lv || c->fell_back)
        return false;
    car_trace(c, "tx: no answer on lv=%d -- back to lv=%d", c->last_lv, c->ok_lv);
    c->fell_back = true;
    c->tx_level = c->ok_lv; c->tx_n = 1;
    return true;
}

/* My asks unanswered while the peer is still heard: its control does not
 * reach me, whatever my reading says.  S answers an ask on the control mode,
 * and an ask it did not hear it does not answer at all -- but then nothing of
 * S's comes either, and the silence rule (car_on_tx_done) has it.  With S
 * heard within SILENT_MS, two asks in a row unanswered say S's answers are
 * lost on their way to me.  So I take myself deaf to the control mode
 * (CAR_DEAF_LOSS), say so in the ask I am about to send, and S's control goes
 * on MFSK.
 *
 * Asks only, not an unanswered round (fell_back): S answers a round only if
 * it heard it, and a round lost on its way to S -- a rung above the channel,
 * a probe -- says nothing about S's control.  Counted, it set LOSS 13 to 45
 * times a run on cliff:-5 at BW500 both ways, where DATAC16 decodes every
 * frame, and 4 of 120 runs did not finish in 2 h (rafael2k's bench on #538;
 * all 120 finish without it).  The cost: of the callee ABORT test's 30
 * callers, 25 told instead of 28 (20 with no LOSS at all).
 *
 * LOSS lasts LOSS_HOLD_MS, then I go back to what my reading says (CAR_T_F,
 * which only S used: I am M).  Held to the end of the session, LOSS kept S's
 * control on a 26 s MFSK frame for hours on a -5 dB link at BW500 (seed 9:
 * set at 1094 s, A->B 4854 of 8192 bytes at 2 h).  If the answers are still
 * lost, two more asks set it again.  With asks only and no hold, 2 of 120
 * such runs still did not finish and one way took 4-5 % longer at BW500;
 * held 30, 60 or 120 s, all 120 finished within 0.5 % of no LOSS, and the
 * ABORT test told the same 25.
 * Outside BW500 a reading of CTL_LOSS_OFF_DB or more clears it sooner: the band DATAC16
 * decodes part of is behind me.  Not HARD, which only a frame of the peer's
 * on an OFDM mode clears: S sends me none while I only send, and its control
 * stayed on MFSK to the end of the run after the channel rose to 10 dB (sim,
 * ctlloss:10:-6.5:0.4:60 seed 3).
 *
 * On air (KG9NI calling K7EK, 1.9.23, 2026-11-11, BW500) KG9NI heard K7EK at
 * -6 to -7 dB, inside the hysteresis band (CTL_DEAF_ON_DB, CTL_DEAF_OFF_DB),
 * where DATAC16 decodes about two frames in three (docs/MODES.md).  One MFSK
 * reading of -3.5 dB put the smoothed one above CTL_DEAF_OFF_DB and K7EK's
 * control back on DATAC16.  From then on KG9NI decoded K7EK's MFSK rounds and
 * a third of its control: its asks went unanswered four times running, the
 * acknowledgement of the B2 "FQ" and both of K7EK's DISCONNECTs were lost,
 * and KG9NI sat out its 240 s watchdog.  The silence rule needs S_FALLBACK_MS
 * (54 s) since K7EK was last heard, and its last MFSK round had been heard. */
#define CTL_LOSS_OFF_DB (CTL_DEAF_OFF_DB + SNR_GATE_DB)
#define LOSS_HOLD_MS    60000
#define RECENT_CTL_REQS 5
/* A short read, completely sent in one frame, before any answer to M.
 * A later host write cannot join that round. A full-size block or
 * bytes already buffered for the next block may be a longer upload. */
static bool short_opening(const car_t *c)
{
    return !c->m_heard_ever && !c->snr_ms && !c->peer_data_ms &&
           c->last_lv > 0 && c->last_lv < CAR_NLEVELS && c->last_nf == 1 &&
           c->nsb == 1 && c->sb[0].K > 0 && c->sb[0].sent >= c->sb[0].K &&
           !comp_unopened(c) &&
           c->sb[0].K < block_k_for(c, c->last_lv);
}

static void ctl_deaf_on_asks(car_t *c, uint64_t now)
{
    /* With no answer, in this band the third ask for the short
     * opening is the only way LOSS could have been set. Drop just
     * that probe after its slot, never a later silence fallback. */
    if (c->reqs == 4 && c->m_kind == KD_REQ && c->ctl_deaf == CAR_DEAF_LOSS &&
        !c->peer_ctl_deaf && c->ladder != LADDER_500 && c->snr_valid &&
        c->snr_ema >= CTL_LOSS_OFF_DB && c->snr_ema < ARQ_SNR_MIN_CTL_FAST_DB &&
        short_opening(c)) {
        c->deadline[CAR_T_F] = 0;
        c->ctl_deaf = 0;
        return;
    }
    if (c->reqs < 2 || c->ctl_deaf || !c->io.pattern || now >= c->heard_ms + SILENT_MS)
        return;
    if (!c->snr_valid) return;
    if (c->snr_ema >= CTL_LOSS_OFF_DB) {
        if (c->ladder == LADDER_500) {
            /* There is no PSKC at BW500. Even a strong data rung can coexist
             * with a notch on DATAC16. If DATAC16 itself got through lately,
             * give it four retries before paying for a 27 s MFSK answer:
             * reqs includes the ask about to go out. Without that grace, random
             * loss (awgn:0.25, 60 seeds, one way) took 327 s instead of 285. */
            if (c->datac16_ms && now < c->datac16_ms + S_FALLBACK_MS && c->reqs < RECENT_CTL_REQS)
                return;
        } else {
            /* Try just the return on the third ask below the PSKC threshold.
             * A turn change can leave reqs nonzero after a data round. */
            if (c->reqs != 3 || c->m_kind != KD_REQ || c->peer_ctl_deaf ||
                c->snr_ema >= ARQ_SNR_MIN_CTL_FAST_DB) return;
            /* ACCEPT may be the last thing we heard: S keeps hearing our
             * asks and resets its silence timer, while we miss every answer.
             * Probe a complete one-frame opening, not a partial block.
             * After data, leave room for S's floor continuation. */
            bool after_data = c->peer_data_ms && (c->rx_data_lv > 0 || peer_direction_done(c));
            if (!short_opening(c) && !after_data) return;
        }
    }
    c->ctl_deaf = CAR_DEAF_LOSS;
    arm(c, CAR_T_F, now + LOSS_HOLD_MS);
    car_trace(c, "%d asks unanswered, the peer heard %d s ago: its control does not reach me "
              "-- control on MFSK for up to %d s", c->reqs, (int)((now - c->heard_ms) / 1000),
              LOSS_HOLD_MS / 1000);
}

/* My floor rounds unanswered while the peer is still heard: the same
 * evidence at the floor, where I do not ask (FLOOR_SILENT_MAX).  S answers a
 * floor round with a pattern, which gets through where DATAC16 does not, or
 * with a poll on DATAC16 -- every FLOOR_POLL_EVERY rounds, and its "done"
 * when it has all I sent.  Two rounds in a row with nothing heard say those
 * polls are lost on their way to me, so I set CAR_DEAF_LOSS as for the asks,
 * and my next round's frames tell S to put its control on MFSK, where I now
 * listen for it.
 *
 * Only I can make that switch: I time my wait for S's answer, and bind my
 * decoder, by my own bit.  S putting its "done" on MFSK on its own, after a
 * round that brought it nothing new, keyed it out of my slot and onto my next
 * round (sim, ctlloss:-9:-3:0.85, 50 seeds: 9 runs past the 240 s watchdog,
 * against 1).
 *
 * The floor is S's direction as much as mine: a round of mine S did not hear
 * also goes unanswered, and then S's control goes on MFSK for nothing -- a
 * 13.5 s frame, 27 s at BW500 -- until the hold or a reading ends it.
 *
 * Without the SNR test of ctl_deaf_on_asks: here my reading of S is at
 * CTL_LOSS_OFF_DB (the K7EK -> VE4KLM path of 2026-11-15 in the sim: -3 dB,
 * most of S's DATAC16 lost) and the test would never let it set, while the
 * first high reading clears it outside BW500.
 *
 * Sim (#604), done_tail 1..50, A753, from S having everything to my knowing
 * it, ctlloss:-9:-3:0.85: 166.6 -> 90.6 s median, 252.2 -> 138.3 s worst, my
 * longest silence 280.2 -> 166.4 s (runs past the 240 s watchdog 1 -> 0); at
 * BW500 141.5 -> 103.7 s median, 278.0 -> 164.8 s worst, past 240 s 22 -> 0.
 * At 0.5 the worst 218.2 -> 138.3 s; with no loss the median unchanged.
 * carousel_bench, 30 seeds, 8 KB, bytes in 30 min: cliff:-7, cliff:-5/-7
 * bidir, step:10:-12, nvis, awgn:0.25, ctlloss at 0.5 unchanged;
 * ctlloss:-9:-3:0.85 +1 % (+4 % at BW500), fade:-5 +0.7 % (26 -> 29 runs
 * finished), nvis bidir -2 %, fade:-5 bidir -1.6 %.  The cost is at BW500,
 * where my peer's MFSK control is a 27 s frame: fade:-5 -3.8 % (60 seeds),
 * the fade taking S's polls as it takes its "done".  After one round instead
 * of two the tail was 52.7 s, but cliff:-7 finished 19 runs of 30, not 26.
 * Held for LOSS_HOLD_MS as for the asks: doubling the hold on each refire, or
 * keeping it past a reading from the second on, changed nothing measurable
 * (within 1.3 %): here the first reading, not the hold, ends it. */
#define FLOOR_SILENT_LOSS 2
static void ctl_deaf_on_floor_silence(car_t *c, uint64_t now)
{
    if (c->floor_silent < FLOOR_SILENT_LOSS || c->ctl_deaf || !c->io.pattern || now >= c->heard_ms + SILENT_MS)
        return;
    c->ctl_deaf = CAR_DEAF_LOSS;
    arm(c, CAR_T_F, now + LOSS_HOLD_MS);
    car_trace(c, "%d floor rounds unanswered, the peer heard %d s ago: its control does not reach me "
              "-- control on MFSK for %d s", c->floor_silent, (int)((now - c->heard_ms) / 1000),
              LOSS_HOLD_MS / 1000);
}

/* LOSS_HOLD_MS over: my control back to what my reading says. */
static void ctl_loss_expired(car_t *c)
{
    if (c->ctl_deaf != CAR_DEAF_LOSS) return;
    c->ctl_deaf = c->snr_valid && c->snr_ema < CTL_DEAF_OFF_DB ? CAR_DEAF_SNR : 0;
    car_trace(c, "control loss held %d s: %s", LOSS_HOLD_MS / 1000,
              c->ctl_deaf ? "I hear the peer below the control mode, control stays on MFSK"
                          : "control on the control mode again");
}

static void m_decide_send(car_t *c, uint64_t now)
{
    bool answered = c->s_answered;
    if (answered) c->reqs = 0;
    if (c->peer_has_data && !c->hung_up && (!has_data(c) || now - c->phase_start >= turn_quantum(c, c->tx_level > 0 ? c->tx_level : 0))) {
        car_trace(c, "turn: the peer's (%s)", has_data(c) ? "quantum" : "I am done");
        m_start_recv(c, now);
        return;
    }
    if (!has_data(c)) { m_decide_idle(c, now); return; }
    if (!answered) {
        /* At the floor silence means "keep going"; above it, or after too
         * many, ask the receiver where it stands.  After a fall-back onto
         * the floor (fell_back) the blind rounds are the slow part: S
         * confirmed the rung and stayed on it, so each silent round is one
         * more before the ask that would say where S listens (#529) -- the
         * cap there is FLOOR_SILENT_FB, not FLOOR_SILENT_MAX. */
        if (c->m_kind == KD_ROUND && c->last_lv == 0 && c->io.pattern &&
            ++c->floor_silent <= (c->fell_back ? FLOOR_SILENT_FB : FLOOR_SILENT_MAX)) {
            car_trace(c, "tx: no answer -- continuing (%d)", c->floor_silent);
            ctl_deaf_on_floor_silence(c, now);
            m_plan(c, KD_ROUND, 0, 0);
            return;
        }
        /* A round on a rung S had not had my rounds on yet: S, hearing
         * nothing, went back to listening on the last one it had.  Go there
         * once before asking. */
        if (fall_back_unconfirmed(c)) {
            m_plan(c, KD_ROUND, 0, 0);
            return;
        }
        c->reqs++;
        car_trace(c, "tx: no answer -- asking (%d)", c->reqs);
        ctl_deaf_on_asks(c, now);
        m_plan(c, KD_REQ, 0, 0);
        return;
    }
    c->floor_silent = 0;
    if (offer_both(c, now)) return;
    m_plan(c, KD_ROUND, 0, 0);
}

static void m_decide_recv(car_t *c, uint64_t now)
{
    if (c->idle_poll) {
        /* My poll only asked whether S has data. */
        c->idle_poll = false;
        /* Unanswered above the floor: S, with data, answered on that rung
         * with its round, and every time it went (sim, nvis, the callee's
         * banner: DATAC1 asked for 240 s, and the session timed out).  One
         * loss there, as a poll unanswered below. */
        if (!c->m_heard && c->poll_level > 0) {
            c->loss_est = 0.5 * c->loss_est + 0.5;
            measure_level(c, c->poll_level, 1, 1.0, now);
        }
        if (!c->m_heard || (c->round_seen == 0 && !c->peer_has_data)) {
            m_decide_idle(c, now);
            /* Unanswered: the poll or its answer was lost.  Both ends' lost-
             * peer watchdogs count 240 s from the last frame heard, and asked
             * again only at the backoff (60 s), two or three losses in a row
             * ended a live session (sim, a fifth of frames lost: 11 of 20 in
             * 30 min, test_car_idle_lossy_link_stays_connected).  Ask again
             * soon, in the first gap clear of the slots the poll opened
             * (m_free_from): at the floor, before its continuation slots. */
            if (!c->m_heard && c->m_state == MS_IDLE) arm(c, CAR_T_M, now + IDLE_POLL_MIN_MS);
            return;
        }
        c->idle = false; c->idle_backoff_ms = 0;
    }
    if (c->m_kind == KD_DONE) { m_decide_idle(c, now); return; }
    if (c->offered) {
        c->offered = false;
        /* My round offered S its turn and nothing came back: my round went
         * unanswered, as a round alone would have -- not a round of S's lost. */
        if (!c->m_heard) { m_enter(c, PH_SEND, now); c->status_seen = true; m_decide_send(c, now); return; }
    }
    /* Nothing at all of the round: the poll (or pattern) was lost, or the
     * rung is dead.  On a rung that has delivered, ask again once, unscored:
     * two lost polls scored in a row threw DATAC17 away at 12 dB (sim,
     * awgn:0.25: 169 s -> 719 s). */
    if (!c->m_heard && c->poll_level > 0 && c->round_frames > 0 && !(c->silent_polls & SILENT_ASKED) &&
        c->rung[c->poll_level].sent >= 2.0 && level_delivery(c, c->poll_level) >= 0.5) {
        c->silent_polls |= SILENT_ASKED;
        car_trace(c, "rx round lv=%d unheard: asking again", c->poll_level);
        m_plan(c, KD_POLL, c->poll_level, asked_n(c));
        return;
    }
    c->silent_polls &= ~SILENT_ASKED;
    /* Still nothing: one loss, not the round's.  The poll or the whole round
     * went, and which is not known; scored as all n frames lost, one lost
     * poll declared a marginal rung dead (two frames) on a rung with one
     * frame behind it (sim, cliff:5 both ways), and S's direction dropped a
     * rung for the rest of the session.  Sim, both ways: nvis 3782 -> 3554
     * s, awgn:0.25 301 -> 287, fade:-5 6031 -> 5879 (40-60 seeds); the rest
     * within 1 %. */
    if (!c->m_heard && !c->status_seen) {
        /* in a row only with nothing of the peer heard since the last:
         * hearing it clears the count (peer_heard) */
        if (c->silent_polls < DARK_ROUNDS * SILENT_ROUND) c->silent_polls += SILENT_ROUND;
        c->loss_est = 0.5 * c->loss_est + 0.5;
        measure_level(c, c->poll_level, 1, 1.0, now);
    } else if (!c->status_seen) rx_measure(c, c->poll_level, now);
    deliver_in_order(c);
    rx_trace(c);
    bool done = peer_direction_done(c) || peer_direction_unread(c);
    uint64_t held = now - c->phase_start;
    bool quantum = !both_ok(c, c->poll_level) &&
                   ((c->done_in_round && held >= turn_quantum(c, c->poll_level)) || held >= turn_cap(c, c->poll_level));
    if (has_data(c) && (done || quantum)) {
        if (c->tx_level < 0) { c->tx_level = c->peer_snr_level; c->tx_n = 1; }
        if (done && offer_both(c, now)) return;
        car_trace(c, "turn: mine (%s)", done ? "peer done" : "quantum");
        /* A probe chained to my poll that drew nothing: the poll that moved S
         * off the rung may be the one I did not hear (the Oct 27 K7EK-VE4KLM
         * log: DATAC4 keyed at a peer already back on MFSK). */
        if (!c->m_heard) fall_back_unconfirmed(c);
        m_enter(c, PH_SEND, now);
        m_plan(c, KD_ROUND, 0, 0);
        return;
    }
    int lv = 0, n = 0;
    int kind = rx_next(c, now, &lv, &n);
    if (kind == KD_DONE) m_enter(c, PH_IDLE, now);
    /* ...not when it has hung up: nothing more is coming from it (#585) */
    if (kind == KD_DONE && !has_data(c) && !c->hung_up && c->deliver_seq != c->seq_at_ask &&
        ack_can_carry(c, now)) {
        car_trace(c, "rx: done -- the ack waits %d ms for my application", APP_GRACE_MS);
        c->plan_not_before = now + APP_GRACE_MS;
    }
    /* With data of my own, the answer carries my round: a poll, then it (a
     * pattern carries nothing; it becomes the same poll). */
    if (has_data(c) && kind != KD_DONE && both_ok(c, kind == KD_POLL ? lv : c->poll_level)) {
        if (kind != KD_POLL) { lv = c->poll_level; n = asked_n(c); }
        kind = KD_BOTH;
    }
    m_plan(c, kind, lv, n);
}

static void m_decide(car_t *c, uint64_t now)
{
    switch (c->phase) {
    case PH_SEND: m_decide_send(c, now); break;
    case PH_RECV: m_decide_recv(c, now); break;
    default:      m_decide_idle(c, now); break;
    }
    m_try(c, now);
}

static void m_timer(car_t *c, uint64_t now)
{
    if (c->tx_busy) return;                      /* car_on_tx_done takes over */
    if (!c->m_keyed && c->m_state == MS_WAIT && now < c->phase_start + GUARD_MS) {
        /* Sample the ACCEPT's tail even if it ends before we decide.
         * defer_if_busy() measures the guard from the last busy sample. */
        (void)peer_keyed(c, now);
        uint64_t next = now + CARRIER_CHECK_MS, ready = c->phase_start + GUARD_MS;
        arm(c, CAR_T_M, next < ready ? next : ready);
        return;
    }
    if (c->m_state == MS_PLAN) { m_try(c, now); return; }
    if (c->m_state == MS_IDLE) {
        /* Idle: ask whether S has data, for one frame on its rung. */
        m_enter(c, PH_RECV, now);
        c->idle_poll = true;
        /* ...sized for what S would send: a line typed at its end, a reply;
         * on the rung asked last, or the one below a rung that has had my
         * asks and delivered nothing (sim, nvis: four lost on DATAC1 before
         * the ladder left it, three more on DATAC3, and the callee's banner
         * took 210 s).  Asks only: in a transfer a lossy rung's first rounds
         * say little (nvis, BW500: DATAC3 left after two, +9 %). */
        int lv = choose_level(c, now);
        if (c->ctl_deaf && c->io.pattern) lv = 0;
        if (lv > c->poll_level) lv = c->poll_level;
        if (lv > 0 && lv == c->poll_level && c->rung[lv].rounds && c->rung[lv].sent - c->rung[lv].lost < 0.5) lv--;
        int n = 1;
        lv = short_rung(c, lv, m_peer_expect(c), &n);
        m_plan(c, KD_POLL, lv, n);
        m_try(c, now);
        return;
    }
    m_decide(c, now);
}

/* M heard a keydown of S's end at te: decide then (or key, if planned).
 * A poll still held (for S's slots, a carrier) that has nothing left to ask
 * is decided again: S has sent the last it had meanwhile, or my application
 * has hung up.  On air (KG9NI -> K7EK, 2026-12-26 10:18:13Z) one held 98 s
 * went 0.7 s after K7EK's last bytes and KG9NI's hang-up, which it did not
 * say, and K7EK answered it with a 13.6 s floor frame.  With S mid-stream the
 * poll goes as planned: decided again there too, 8 KB both ways took no less
 * (sim, fade:-5 +11 +-12 s, cliff:-7:0.3 +11 +-25 s). */
static void m_heard_end(car_t *c, uint64_t te, int mk, bool pat, int slot)
{
    if (c->m_state == MS_PLAN && c->plan == KD_POLL &&
        (peer_direction_done(c) || peer_direction_unread(c))) {
        car_trace(c, "tx: the poll held has nothing left to ask -- deciding again");
        c->m_state = MS_WAIT;
    }
    c->m_heard = true;
    c->m_heard_ever = true;
    m_close_slot(c, te, mk, pat, slot);
    if (c->m_state != MS_IDLE) arm(c, CAR_T_M, te);
}

static void m_on_data(car_t *c, uint64_t now, const msg_t *m, int lv)
{
    if (lv != c->rx_level) return;           /* the payload decoder is on another mode */
    c->traffic = true;
    peer_data_heard(c, now);
    rx_frame(c, m, lv, m->poll_id == c->poll_id);
    m_heard_end(c, now + (uint64_t)m->left * (level_air(c, lv) + burst_gap_ms(c, lv)) + TAIL_MS,
                (int)m->poll_id, m->pat_anchor, m->slot);
}

static void m_on_ctl(car_t *c, uint64_t now, const msg_t *m)
{
    take_peer_snr(c, now, m);
    if (m->type == M_POLL) {                 /* the peer's poll for my rounds */
        apply_need(c, m);
        if (m->ending) {
            car_trace(c, "the peer's application has hung up");
            c->end_req = CAR_END_WISH;        /* on M: S has hung up (car_peer_ending) */
        }
        c->peer_has_data = m->has_data;
        /* ...and what it holds, as in a status: an ack of my last round that
         * says it has nothing lets a DISCONNECT go at once, where an idle poll
         * for a status cost an exchange more (Go harness, +10 dB: 11 s). */
        c->peer_hi = resolve16(c->rbase, m->hi);
        c->peer_hi_known = true; c->peer_unopened = m->unopened;
        c->tx_loss = m->loss16 / 15.0;
        c->floor_waiting = c->pat_waiting = false;
        /* Taken as heard on last_lv even when this answers a REQ about a
         * round S missed: then a lost round after it can go once more where
         * S is not listening, without bound (specs/rungs, OkOnReq).  Taking
         * it only from answers to rounds bounds that at one, but cost more
         * than it saved in the sim (nvis: chat -5 %, a UUCP-like mix +9 %). */
        c->ok_lv = c->last_lv; c->fell_back = false;
        if (m->n) { c->tx_level = cap_tx(c, m->level); c->tx_n = m->n; }
        else if (g_short_rung && m->short_rung && m->level > 0) {
            /* S's ack names where it listens for my next round */
            int nl = cap_tx(c, m->level);
            if (nl != c->tx_level) c->tx_n = 1;   /* the size it asked for was another rung's */
            c->tx_level = nl;
            c->ok_lv = c->tx_level;
        } else if (!m->level && c->io.pattern && c->peer_ctl_deaf && c->tx_level > 0) {
            /* A deaf S's ack names nothing and listens at the floor (send_poll_ex),
             * where my control goes too: my next round goes there.  Kept on the
             * rung of my last round, a message written after the ack went where
             * S no longer listened, and only my REQ and a floor round after it
             * got it through (sim, stepa:-5:-8:T:15, T 50-62 s, 20 seeds each:
             * 47 bytes 28 s after the ack took 16.7 s before #736, 41.3 s with
             * S's half alone, 20.6 s with this; specs/rungs, Mut_deafack_s). */
            c->tx_level = 0; c->tx_n = 1;
            c->ok_lv = 0;
        }
        car_trace(c, "tx polled lv=%d n=%d loss=%.2f", m->level, m->n, c->tx_loss);
        c->s_answered = true;
        c->s_prev_lv = m->level > 0 ? c->tx_level : -1;
        /* Polled for its round as well, it answered with no round: it had
         * nothing to send, as a status says -- not frames lost. */
        if (!m->h_n && c->m_kind == KD_BOTH && (m->poll_id & 0x0F) == (c->poll_id & 0x0F) && !m->has_data)
            c->status_seen = true;
        if (m->h_n) {                        /* its round follows, in this keydown */
            c->peer_hi = resolve16(c->rbase, m->hi);
            c->peer_hi_known = true; c->peer_unopened = m->unopened;
            m_heard_end(c, m->inline_end ? m->inline_end : now + CHAIN_GAP_MS + round_air(c, m->h_level, m->h_n) + TAIL_MS,
                        (int)m->poll_id, false, 0);
            return;
        }
    } else if (m->type == M_STATUS) {        /* the peer had nothing to send */
        if (m->poll_id == c->poll_id) c->status_seen = true;
        c->peer_has_data = m->has_data;
        c->peer_hi = resolve16(c->rbase, m->hi);
        c->peer_hi_known = true; c->peer_unopened = m->unopened;
        if (!m->has_data) m_close_spent(c, now + TAIL_MS, (int)m->poll_id);
    } else {
        return;                              /* a REQ: only M sends one */
    }
    m_heard_end(c, now + TAIL_MS, (int)m->poll_id, false, 0);
}

/* ---- S: slots ---- */
static void s_anchor(car_t *c, int kind, uint8_t mk, uint64_t eh, uint32_t d, int k, uint32_t rp)
{
    if (c->rx_late) return;                  /* decoded too late to answer (R4) */
    /* More frames of the keydown already anchored on. */
    if (c->anc.on && c->anc.kind == kind && kind != ANC_PATTERN && c->anc.mk == mk && c->anc.i == 0) {
        if (eh < c->anc.eh) { c->anc.eh = eh; arm(c, CAR_T_S, eh + TG_MS); }
        return;
    }
    c->anc.on = true; c->anc.kind = kind; c->anc.mk = mk; c->anc.eh = eh;
    c->anc.p = k ? slot_period(c, d, rp) : 0; c->anc.k = (uint8_t)k; c->anc.i = 0;
    c->anc.sent_round = false;
    c->anc.d = d; c->anc.waited = false;
    c->idle = false;
    arm(c, CAR_T_S, eh + TG_MS);
}

static void s_heard_m(car_t *c, uint64_t now)
{
    if (!c->master && c->io.pattern) arm(c, CAR_T_F, now + S_FALLBACK_MS);
    c->deadline[CAR_T_W] = 0;
    if (c->anc.kind == ANC_END) c->anc.kind = ANC_POLL;     /* a frame of M's: it goes on */
}

/* M's direction is done: its next round, when its application writes one,
 * is most likely a short message (a request, a reply).  Listen for it on the
 * shortest rung that carries one, and say so in the ack -- to a peer that
 * speaks the hint, and above the floor.  A long one costs a short first
 * round; the poll after it is sized for it. */
static int s_idle_rung(car_t *c, uint64_t now)
{
    if (!g_short_rung || !c->peer_short) return 0;
    if (c->io.pattern && (c->ctl_deaf || c->poll_level == 0)) return 0;
    /* From the rung M's rounds last came on, not a probe: an ack is no place
     * to try a rung out.  But no lower than where my reading would start a
     * session: one misread SNR at the connect kept a session on MFSK2K, every
     * ack naming nothing, for 80 s of UUCP's short messages read at 17 dB (on
     * air, sBitx bench, 2026-11-25: the CALL decoded at -2.6 dB). */
    int lv = c->s_prev_lv >= 1 ? c->s_prev_lv : choose_level(c, now), n = 1;
    if (c->snr_valid && !ctl_on_floor(c)) {
        /* the lower reading, as fall_level, and with the gate's margin: a
         * fade's peak lifting short messages cost 8 % (sim, fade:0, chat) */
        float db = (c->snr_last < c->snr_ema ? c->snr_last : c->snr_ema) - SNR_GATE_DB;
        int start = cap_level(c, start_level(c, db));
        if (start > lv && level_allowed(c, start)) lv = start;
    }
    size_t guess = peer_next_guess(c);
    if (lv <= 1 || !guess) return 0;
    return short_rung(c, lv, guess, &n);
}

/* S answers M's round (or its REQ about one) as its receiver. */
/* A silence on an untried rung, held at the fallback (CAR_T_W), settled by
 * what M sent next.  A REQ about a round I answered: M never had my poll, so
 * the rung was never asked -- untried still.  Anything else: the probe is
 * scored lost, as the fallback scored it before -- unless the REQ names that
 * round, which s_answer scores itself.  On air (sBitx bench, 12 dB,
 * 2026-11-25) a DATAC16 poll asking for DATAC17 went unheard, DATAC17 scored
 * 0 of 1 and was never asked again, and 8 KB went on DATAC1 in 30 s rounds:
 * 218 s where the next run took 76.  Not held unscored either way, nor on an
 * OFDM rung near threshold: there the probe is mostly of a rung the channel
 * does not carry, and asking it again cost an exchange (sim, cliff:12 one way
 * +24 % unscored; QAM16C2 at 12 dB, ctlloss:12:12:0.1 seed 14, +23 s). */
static void s_settle_probe(car_t *c, uint64_t now, bool req)
{
    for (int lv = 1; lv < CAR_NLEVELS; lv++) {
        if (c->rung[lv].rounds || !c->rung[lv].probe_at) continue;
        if (req && c->req_mk == c->rx_mk && c->req_n > 0) {   /* paired with the branch below */
            car_trace(c, "rx: my poll for lv=%d was lost -- lv=%d untried still", lv, lv);
            c->rung[lv].probe_at = 0;
        } else if (!(req && c->req_lv == lv && c->req_n > 0)) {
            /* rx_score's update with loss 1, by hand: rx_score itself would
             * overwrite round_seen/round_frames, which the rx_measure of the
             * round being answered still needs right after this. */
            c->loss_est = 0.5 * c->loss_est + 0.5;
            measure_level(c, lv, 1, 1.0, now);
        }
    }
}

static void s_answer(car_t *c, uint64_t now, bool req)
{
    bool dead_start = false;
    s_settle_probe(c, now, req);
    if (req) {
        /* M's round had no answer from me.  None of it came: score it lost,
         * as the frames M says it sent.  Taken as my last poll's size (the
         * tail unheard), one frame M sent on its own turn after my "done"
         * scored as the 8 that poll had asked for: QAM16C2, delivering 90 %
         * near its threshold, was dead at once, and the rest of the file went
         * on DATAC17 at half the goodput (NW8L-KA8RYU, IONOS MPD 35 dB,
         * 1.9.22: 299 s against 240 s at 25 dB, #502). */
        if (c->req_mk != c->rx_mk && c->req_n > 0) {
            c->round_lv = c->req_lv;
            c->round_seen = 0; c->round_frames = c->req_n;
            /* With data both ways and the replies on DATAC16, another
             * REQ for this same round means our answer was lost, not
             * another loss of M's data. Remember its id as for a round.
             * Not on a one-way stream: M has no data reading for the
             * return probe, and needs the faster drop (ctlloss:0:0:1). */
            bool return_loss = c->peer_data_ms && (c->last_nf || has_data(c)) &&
                               my_ctl_mode(c) == ARQ_CONTROL_MODE;
            if (return_loss) c->rx_mk = c->req_mk;
            if (return_loss && c->req_lv > 0 && c->req_lv <= c->max_level &&
                c->s_prev_lv > 0 && c->req_lv != c->rx_level && c->req_lv != c->poll_level) {
                /* M fell back where we were not listening. A poll it
                 * hears sets ok_lv to that rung (m_on_ctl): follow it
                 * at CAR_T_W instead of penalising an untested rung. */
                c->s_prev_lv = c->req_lv;
            } else {
                rx_score(c, c->req_lv, c->req_n, now);
            }
            /* The opening round is charged once: M asks about it again only
             * because my answer was lost.  Charged on every ask, one lost
             * frame and three lost polls made the starting rung dead (sim,
             * cliff:6, 8 KB: 111 -> 403 s). */
            if (c->rx_mk == 0xFF) c->rx_mk = c->req_mk;
            /* Before S decodes its first round, M's REQ says which rung
             * M will retry if it hears our poll and the next round fails
             * (m_on_ctl, ok_lv). Arm the usual fallback on a change, so
             * CAR_T_W can score the probe. Otherwise two dead OFDM rungs
             * can alternate forever while short control still works. */
            dead_start = !c->peer_data_ms && c->req_lv > 0 && c->req_lv <= c->max_level &&
                         level_dead(c, c->req_lv);
            if (dead_start && c->s_prev_lv < 0) c->s_prev_lv = c->req_lv;
        }
    } else {
        rx_measure(c, c->round_lv, now);
    }
    deliver_in_order(c);
    rx_trace(c);
    int lv = 0, n = 0;
    int kind = rx_next(c, now, &lv, &n);
    /* A high SNR with no payload on the initial OFDM rung can be a
     * Doppler spread. Try a single differential PSK frame before
     * spending another round on an unproven OFDM mode. */
    int psk = frame_level(c, MERCURY_MODE_PSK3);
    if (dead_start && kind == KD_POLL && psk > 0 && lv > psk && c->req_lv > psk && !c->ctl_deaf &&
        lmode(c, psk) == MERCURY_MODE_PSK3 && !c->rung[psk].rounds &&
        level_allowed(c, psk)) {
        car_trace(c, "rx: initial lv=%d dead -- probing PSK3", c->req_lv);
        lv = psk;
        n = 1;
    }
    switch (kind) {
    case KD_DONE:          c->name_lv = s_idle_rung(c, now);
                           send_poll(c, 0, 0, c->anc.mk); break;    /* ack only */
    case KD_PATTERN_ACK:   send_pattern(c, CAR_PATTERN_ACK); break;
    case KD_PATTERN_BREAK: send_pattern(c, CAR_PATTERN_BREAK); break;
    default:
        c->s_asked_new = c->s_prev_lv >= 0 && lv != c->s_prev_lv;
        send_poll(c, lv, n, c->anc.mk);
        break;
    }
}

/* S answers both ways: its poll for M's round, then its own round. */
static void s_answer_both(car_t *c, uint64_t now)
{
    /* Nothing of mine to send: the answer to M's round alone, which may be a
     * pattern -- M offers me its turn on every round of a clean link. */
    if (!has_data(c)) { s_answer(c, now, false); return; }
    s_settle_probe(c, now, false);
    if (c->round_frames > 0) rx_measure(c, c->round_lv, now);
    deliver_in_order(c);
    rx_trace(c);
    int lv = 0, n = 0;
    int kind = rx_next(c, now, &lv, &n);
    if (kind == KD_DONE) { lv = 0; n = 0; c->name_lv = s_idle_rung(c, now); }
    else if (kind != KD_POLL) { lv = c->poll_level; n = asked_n(c); }   /* a pattern carries no round */
    if (n && c->ctl_deaf && c->io.pattern) lv = 0;
    c->s_asked_new = n && c->s_prev_lv >= 0 && lv != c->s_prev_lv;
    c->tx_slot = 0; c->tx_pat_anchor = false;
    send_poll_ex(c, lv, n, c->anc.mk, has_data(c), false);
}

static void s_slot(car_t *c, uint64_t now)
{
    if (!c->anc.on) return;
    if (c->end_req == CAR_END_SLOT) {
        /* Ending: the session's DISCONNECT goes in this slot instead of an
         * answer -- and in the next, if M keys again without hearing it. */
        car_trace(c, "tx: ending the session in slot %d", c->anc.i);
        c->anc.on = false;
        if (!c->tx_busy && c->io.end) c->io.end(c->io.ctx);
        return;
    }
    /* M's direction just completed and I have nothing yet: my application
     * may be answering it.  My start may be up to the anchor's lateness
     * allowance after the slot opens (M's slot holds it), and my answer is
     * no longer for starting later: wait up to half of it. */
    if (c->anc.i == 0 && !c->anc.waited && (c->anc.kind == ANC_BOTH || c->anc.kind == ANC_ROUND) &&
        !c->tx_busy && !has_data(c) && c->deliver_seq != c->seq_at_ask && peer_direction_done(c)) {
        uint32_t wait = c->anc.d / 2 < APP_GRACE_MS ? c->anc.d / 2 : APP_GRACE_MS;
        c->anc.waited = true;
        car_trace(c, "rx: done -- my answer waits %u ms for my application", wait);
        arm(c, CAR_T_S, now + wait);
        return;
    }
    if (!c->tx_busy) {                       /* slots are spaced past my keydowns */
        switch (c->anc.kind) {
        case ANC_POLL:
        case ANC_PATTERN:
            if (c->anc.i == 0 || (c->anc.sent_round && has_data(c))) {
                if (c->anc.i > 0) car_trace(c, "tx: no answer -- continuing in slot %d", c->anc.i);
                c->tx_slot = c->anc.i; c->tx_pat_anchor = c->anc.kind == ANC_PATTERN;
                bool r = send_round(c, c->tx_poll_id);
                c->tx_slot = 0; c->tx_pat_anchor = false;
                if (r) c->anc.sent_round = true;
            }
            break;
        case ANC_ROUND:
        case ANC_REQ:
            if (c->anc.i == 0) s_answer(c, now, c->anc.kind == ANC_REQ);
            break;
        case ANC_BOTH:
            if (c->anc.i == 0) s_answer_both(c, now);
            break;
        default:                             /* ANC_DONE */
            if (c->anc.i == 0 && has_data(c)) send_status(c, c->anc.mk);
            else if (!has_data(c)) c->idle = true;
            break;
        }
    }
    if (++c->anc.i > c->anc.k) { c->anc.on = false; return; }
    arm(c, CAR_T_S, c->anc.eh + TG_MS + (uint64_t)c->anc.i * c->anc.p);
}

static void s_on_data(car_t *c, uint64_t now, const msg_t *m, int lv)
{
    if (lv != c->rx_level) return;           /* the payload decoder is on another mode */
    s_heard_m(c, now);
    peer_data_heard(c, now);
    bool both = c->anc.on && c->anc.kind == ANC_BOTH && c->anc.mk == m->poll_id;
    if (both) {
        /* ...the size its poll said (h_n) stays: seen + left misses the
         * frames lost before the last one heard, and the poll's is exact */
        int declared = c->round_frames;
        rx_frame(c, m, lv, true);
        if (declared > c->round_frames) c->round_frames = declared;
        c->s_prev_lv = lv;
        return;
    }
    if (m->poll_id != c->rx_mk || !(c->anc.on && c->anc.kind == ANC_ROUND && c->anc.mk == m->poll_id)) {
        c->rx_mk = (uint8_t)m->poll_id;      /* a new round of M's */
        c->round_seen = 0; c->round_frames = 0;
        c->done_in_round = 0; c->round_fresh = false; c->rx_tail = false;
    }
    rx_frame(c, m, lv, true);
    c->s_prev_lv = lv;
    s_anchor(c, ANC_ROUND, (uint8_t)m->poll_id,
             now + after_frame_ms(c, lv, m->left) + TAIL_MS, d_of_mode(lmode(c, lv)), 0, 0);
}

static void s_on_ctl(car_t *c, uint64_t now, const msg_t *m, int mode)
{
    s_heard_m(c, now);
    take_peer_snr(c, now, m);
    uint32_t d = d_of_mode(mode);
    uint64_t eh = now + TAIL_MS;
    if (m->type == M_POLL) {
        if (c->pat_waiting || c->floor_waiting) c->ok_lv = c->last_lv;   /* it answers my round */
        apply_need(c, m);
        c->peer_has_data = m->has_data;
        c->tx_poll_id = (uint8_t)m->poll_id;
        c->tx_loss = m->loss16 / 15.0;
        c->floor_waiting = c->pat_waiting = false;
        c->floor_silent = 0;
        if (m->h_n) {
            /* M's round follows in this keydown: both ways in one exchange. */
            if (m->n) { c->tx_level = cap_tx(c, m->level); c->tx_n = m->n; }
            c->rx_mk = (uint8_t)m->poll_id;
            c->round_seen = 0; c->round_frames = m->h_n; c->round_lv = m->h_level;
            c->done_in_round = 0; c->round_fresh = false; c->rx_tail = false;
            c->peer_hi = resolve16(c->rbase, m->hi);
            c->peer_hi_known = true; c->peer_unopened = m->unopened;
            uint32_t dr = d_of_mode(lmode(c, m->h_level));
            if (m->inline_end) s_anchor(c, ANC_BOTH, (uint8_t)m->poll_id, m->inline_end, dr, 0, 0);
            else {
                uint64_t first = eh + CHAIN_GAP_MS + rx_burst_ms(c, m->h_level);
                s_anchor(c, ANC_BOTH, (uint8_t)m->poll_id, first + after_frame_ms(c, m->h_level, m->h_n - 1),
                         d > dr ? d : dr, 0, 0);
            }
        } else if (m->n) {
            c->tx_level = cap_tx(c, m->level); c->tx_n = m->n;
            car_trace(c, "tx polled lv=%d n=%d loss=%.2f", m->level, m->n, c->tx_loss);
            s_anchor(c, ANC_POLL, (uint8_t)m->poll_id, eh, d, poll_k(c, m->level, m->n),
                     s_round_ms(c, m->level, m->n));
        } else if (m->ending) {
            /* M's application has hung up: its ack gives me no slot, and its
             * DISCONNECT follows (#585).  Nothing of mine has a reader there. */
            car_trace(c, "the peer's application has hung up -- no slot, its DISCONNECT follows");
            c->anc.on = false;
            c->anc.kind = ANC_END;
        } else {
            s_anchor(c, ANC_DONE, (uint8_t)m->poll_id, eh, d, 0, 0);
        }
    } else if (m->type == M_REQ) {
        c->req_lv = m->level; c->req_n = m->n; c->req_mk = (uint8_t)m->h_id;
        c->peer_has_data = m->has_data;
        /* Where M's blocks stand, as a status says: a REQ may be about a
         * round that opened a block I never heard.  Without it I answered
         * "done" to a REQ about new data, on a rung M had left, for ever
         * (sim, request/response traffic, fade:5 seed 14). */
        c->peer_hi = resolve16(c->rbase, m->hi);
        c->peer_hi_known = true; c->peer_unopened = m->unopened;
        s_anchor(c, ANC_REQ, (uint8_t)m->poll_id, eh, d, 0, 0);
    }
}

/* ---- entry points ---------------------------------------------------------- */
/* A start needs a margin over the rung's own threshold: the ARQ's 5 dB
 * gear-shift hysteresis for the fast rungs, which fading takes down (a 2 dB
 * margin started QAM16C2 at fading +15 dB and took 214 s against 98), but
 * only DATAC3_START_MARGIN_DB for DATAC3.  At 5 dB there, on the bench, a
 * session called at 1 dB -- where DATAC3 decodes every frame down to -2 dB
 * on AWGN -- started on DATAC15 every time and climbed by probes, and one
 * probe lost to a fade held it there for 40-odd frames.  In the sim the
 * smaller margin is 6 % faster at cliff +1 / +2 and 7-11 % on fading +1 / +3. */
#define DATAC3_START_MARGIN_DB 2.0f
static const struct { int mode; float min_db; } START[] = {
    { FREEDV_MODE_QAM16C2, ARQ_SNR_MIN_QAM16C2_DB }, { FREEDV_MODE_DATAC17, ARQ_SNR_MIN_DATAC17_DB },
    { FREEDV_MODE_DATAC1,  ARQ_SNR_MIN_DATAC1_DB },
    { FREEDV_MODE_DATAC3,  ARQ_SNR_MIN_DATAC3_DB - ARQ_SNR_HYST_DB + DATAC3_START_MARGIN_DB },
    /* DATAC4 is slower than DATAC15 here: never a start.  Below -3 dB the
     * floor starts faster than DATAC15 (7-9 % in the sim at -7..-5 dB, fixed
     * and fading); above it DATAC15 still wins in fading (a DATAC4 start cost
     * 9 % there at 0 dB). */
    { FREEDV_MODE_DATAC15, -3.0f - ARQ_SNR_HYST_DB },
};

int car_start_level(float snr_db)
{
    for (size_t i = 0; i < sizeof(START) / sizeof(START[0]); i++)
        if (snr_db >= START[i].min_db + ARQ_SNR_HYST_DB)
            return level_of_mode(START[i].mode);
    return 0;                  /* the MFSK floor */
}
/* The same start rung on the FSK ladder: the mode START picks, at its level
 * there (one higher from PSK3 up), and at most 6, the top an ACCEPT can name.
 * MFSK_W4 is no start rung: the table was measured without it. */
static int fsk_start(int lv) { return lv < 2 ? lv : lv + 1 > 6 ? 6 : lv + 1; }
int car_bw_start_level(int bw_hz, float snr_db, bool fsk)
{
    int lv = car_start_level(snr_db);
    return fsk && bw_hz != ARQ_BANDWIDTH_NARROW_HZ ? fsk_start(lv) : lv;
}
static int start_level(const car_t *c, float snr_db)
{
    int lv = car_start_level(snr_db);
    return car_fsk_ladder(c) ? fsk_start(lv) : lv;
}

void car_init(car_t *c, const car_io_t *io, int rx_level, int tx_level)
{
    car_set_comp(c, false);              /* a reused car's streams go first */
    memset(c, 0, sizeof(*c));
    c->io = *io;
    c->loss_est = c->tx_loss = 0.1;
    c->snr_level = rx_level;
    c->peer_snr_level = tx_level >= 0 ? tx_level : rx_level;
    c->peer_level_known = tx_level >= 0;   /* the caller read it in the ACCEPT */
    c->tx_level = -1;
    c->s_prev_lv = c->ok_lv = -1;
    c->rx_mk = 0xFF;    /* no M round heard yet: id 0 can name the very first one */
    c->rx_data_lv = -1;
    c->snr_data_mode = -1;
    c->max_level = CAR_NLEVELS - 1;
    c->ladder = NULL;
    c->io.max_keydown_ms = io->max_keydown_ms ? clamp_keydown_ms(io->max_keydown_ms) : g_max_keydown_ms;
}

void car_set_bandwidth(car_t *c, int bw_hz, int floor_mode)
{
    car_set_ladder(c, bw_hz, floor_mode, false);
}
void car_set_ladder(car_t *c, int bw_hz, int floor_mode, bool fsk)
{
    c->ladder = ladder_for(bw_hz, floor_mode, fsk);
}

/* The top rung of each session bandwidth (car_set_bandwidth): BW500's is
 * level 6, the third of its 9-carrier modes in DATAC3's 562 Hz; BW2300's
 * and BW2750's level 7, 64-QAM.  An unknown bandwidth gets the full
 * ladder, as before. */
static const struct { int bw_hz; int top_mode; } BW_TOP[] = {
    { ARQ_BANDWIDTH_NARROW_HZ,   FREEDV_MODE_QAM16N2  },
    { ARQ_BANDWIDTH_FULL_HZ,     FREEDV_MODE_QAM64C2  },
    { ARQ_BANDWIDTH_TACTICAL_HZ, FREEDV_MODE_QAM64C2W },
};

int car_max_level_for_bw(int bw_hz)
{
    for (size_t i = 0; i < sizeof(BW_TOP) / sizeof(BW_TOP[0]); i++)
        if (BW_TOP[i].bw_hz == bw_hz)
            return level_of_mode(BW_TOP[i].top_mode);
    return CAR_NLEVELS - 1;
}

void car_set_max_level(car_t *c, int lv)
{
    c->max_level = lv < 0 ? 0 : lv >= CAR_NLEVELS ? CAR_NLEVELS - 1 : lv;
    c->snr_level = cap_level(c, c->snr_level);
    c->peer_snr_level = cap_level(c, c->peer_snr_level);
}

/* The session's piece size, as both ends know it: from the rung the callee's
 * ACCEPT starts the caller's rounds on (0 too when it hears the caller below
 * the control mode).  The callee takes it from the level it put in its last
 * ACCEPT, the caller from the level it read: a session starting on the
 * floor cuts its pieces for MFSK frames (CAR_PIECE_FLOOR).  A callee
 * re-measures on a repeated CALL, so a caller decoding an ACCEPT just as it
 * re-CALLs could read another level than the callee's last; the stream is
 * delivered ahead of the block check, so pieces read at the wrong size
 * would reach the application.  The FSM folds this size into the session
 * seed (car_seed), and two ends that disagree decode none of each other's
 * frames: the session dies of silence, nothing delivered. */
int car_piece_for_start(int caller_start_level)
{
    return caller_start_level == 0 ? CAR_PIECE_FLOOR : CAR_PIECE;
}

int car_piece(const car_t *c) { return piece_of(c); }

int car_ui_tx_mode(const car_t *c) { return c->last_nf > 0 && c->last_lv >= 0 && c->last_lv < CAR_NLEVELS ? lmode(c, c->last_lv) : -1; }
int car_ui_rx_mode(const car_t *c) { return c->rx_data_lv >= 0 ? lmode(c, c->rx_data_lv) : -1; }
bool car_ui_peer_snr(const car_t *c, float *db, uint64_t *at_ms)
{
    if (!c->peer_snr_ms || isnan(c->peer_snr_db)) return false;
    *db = c->peer_snr_db;
    *at_ms = c->peer_snr_ms == 1 ? 0 : c->peer_snr_ms;   /* 1: the connect's (car_seed_snr) */
    return true;
}
int car_ui_peer_mode(const car_t *c)
{
    return c->peer_level_known && c->peer_snr_level >= 0 && c->peer_snr_level < CAR_NLEVELS
           ? lmode(c, c->peer_snr_level) : -1;
}

/* The caller: the session's timing master.  The callee's ACCEPT named the
 * rung it starts my rounds on (tx_level); I start its on what I measured. */
void car_start_sender(car_t *c, uint64_t now)
{
    c->master = true;
    c->heard_ms = now;
    /* The ACCEPT is our first poll. As for a decoded carousel frame,
     * leave its sender a turnaround guard even without carrier sense. */
    c->last_carrier_ms = now;
    c->piece = car_piece_for_start(c->peer_snr_level);
    c->tx_level = cap_tx(c, c->peer_snr_level); c->tx_n = 1;
    c->poll_level = c->snr_level; c->poll_n = 1;
    c->phase = PH_IDLE;
    c->phase_start = now;
    c->m_state = MS_WAIT;
    /* Decide what to send when we may key, not before the application
     * has had a chance to write during the turnaround. */
    arm(c, CAR_T_M, now + CARRIER_CHECK_MS);
}

/* The callee: it keys only in slots, so it starts by listening -- for the
 * caller's control, and for its rounds on the rung the ACCEPT gave them. */
void car_start_receiver(car_t *c, uint64_t now)
{
    c->master = false;
    c->heard_ms = now;
    c->piece = car_piece_for_start(c->snr_level);
    c->poll_level = c->snr_level; c->poll_n = 1;
    bind_rx(c, c->ctl_deaf && c->io.pattern ? 0 : c->poll_level);
    s_heard_m(c, now);
}

static void note_peer_ctl_deaf(car_t *c, bool deaf)
{
    if (c->peer_ctl_deaf == CAR_DEAF_MFSK_TX) return;
    if (deaf != (c->peer_ctl_deaf != 0)) {
        c->peer_ctl_deaf = deaf;
        car_trace(c, "the peer hears me %s the control mode: control on %s",
                  deaf ? "below" : "above", deaf ? "MFSK" : "the control mode");
        /* A peer that decodes my OFDM again ends my CAR_DEAF_HARD too: what
         * kills the control mode where the SNR does not say so -- a Doppler
         * spread, a multipath -- is the path's, the same both ways.  Else a
         * receiver whose probe got through still heard its sender only on
         * MFSK, and its polls stayed 13.5 s MFSK frames to the end. */
        if (!deaf && c->ctl_deaf == CAR_DEAF_HARD) {
            c->ctl_deaf = c->snr_ema < CTL_DEAF_OFF_DB ? CAR_DEAF_SNR : 0;
            car_trace(c, "the peer hears my OFDM: so do I, by the SNR (%.1f dB)", c->snr_ema);
        }
    }
}

/* A DISCONNECT has no further carousel rounds to measure the link on.
 * Require reports in both directions within one turn, and the same
 * headroom we leave when allowing for a short control reply. A report
 * at time 1 is the connect's, not a reading from the data exchange. */
bool car_short_disconnect(const car_t *c, uint64_t now)
{
    /* A later ABORT or LISTEN OFF can cancel every remaining retry.
     * If ours is the first notice of the hang-up, it must reach as
     * deep as before. Only shorten the response to a peer's M_END. */
    if (!c || !peer_ended(c, c->end_req == CAR_END_WISH) ||
        c->ladder == LADDER_500 || c->ctl_deaf || ctl_on_floor(c)) return false;
    if (c->peer_snr_ms <= 1 || now - c->peer_snr_ms > TURN_QUANTUM_MS ||
        !c->snr_valid || !c->snr_ms || now - c->snr_ms > TURN_QUANTUM_MS) return false;
    const float line = ARQ_SNR_MIN_CTL_FAST_DB + CTL_FAST_MARGIN_DB;
    /* As on the rungs (#501), use the data estimate while data is
     * coming. A sudden fade can cost the ordinary retry. */
    float db = peer_hears_me_db(c);
    return c->peer_snr_db >= line && c->snr_ema >= line && c->snr_last >= line &&
           (isnan(db) || db >= line);
}

bool car_peer_ctl_deaf(const car_t *c) { return c && ctl_on_floor(c); }

/* The peer hears my control mode, but not by much: how it last said it hears
 * me, moved by my own readings since where I have them (peer_hears_me_db),
 * is below CTL_LOSS_OFF_DB (-3 dB), the band where on air DATAC16 got
 * through only part of the time (ctl_deaf_on_asks).  False with no report. */
bool car_peer_hears_ctl_marginal(const car_t *c)
{
    if (!c || !c->peer_snr_ms || isnan(c->peer_snr_db)) return false;
    float db = peer_hears_me_db(c);
    if (isnan(db)) db = c->peer_snr_db;
    return db < CTL_LOSS_OFF_DB;
}

void car_seed_ctl_deaf(car_t *c, uint8_t mine, uint8_t peers)
{
    c->ctl_deaf = mine;
    c->peer_ctl_deaf = peers;
    car_trace(c, "at connect: I hear the peer %s the control mode, it hears me %s it",
              mine == CAR_DEAF_MFSK_TX ? "only on MFSK (it transmits nothing else):" : mine ? "below" : "above",
              peers == CAR_DEAF_MFSK_TX ? "on MFSK only, for I transmit nothing else: below" : peers ? "below" : "above");
}

/* Without it the caller's first control frames said "no reading" (it had
 * heard the ACCEPT, which the FSM takes, but no carousel frame), so a callee
 * told it was heard below the control mode got no dB to go by when the
 * channel rose (peer_hears_me_db).  At time 0: any reading of the session's
 * own is newer. */
void car_seed_snr(car_t *c, float mine, float peers)
{
    /* The peer's report stands without a reading of mine (peer_snr_mine NAN:
     * peer_hears_me_db gives NAN, and the report is used raw, until the
     * peer's next report), and 0 dB is a report: whole dB, the ACCEPT's
     * code.  NAN is none. */
    if (!isnan(peers)) {
        bool have_mine = isfinite(mine);
        c->peer_snr_db = peers;
        c->peer_snr_ms = 1;            /* the connect's: older than any reading to come */
        c->peer_snr_mine = have_mine ? mine : NAN;
    }
    if (!isfinite(mine)) return;
    /* Deaf at connect though my reading says the control mode works: the
     * connect got through on MFSK only (arq_fsm.c), and the reading is not to
     * be trusted for it (CAR_DEAF_HARD). */
    if (c->ctl_deaf == CAR_DEAF_SNR && mine >= CTL_DEAF_OFF_DB) c->ctl_deaf = CAR_DEAF_HARD;
    c->snr_ema = c->snr_last = mine;
    c->snr_ms = 0;
    c->snr_valid = true;
}

bool car_on_frame(car_t *c, uint64_t now, const uint8_t *bytes, size_t len, int mode, bool control,
                  float snr_db, uint32_t age_ms)
{
    msg_t m;
    c->last_carrier_ms = now;
    /* Times below are the frame's own: when it ended, not when it decoded. */
    uint64_t when = now > age_ms ? now - age_ms : now;
    c->rx_late = age_ms > d_of_mode(control ? ARQ_CONTROL_MODE : mode);
    if (c->rx_late) car_trace(c, "rx frame decoded %u ms late: data only", age_ms);
    now = when;
    if (isfinite(snr_db)) {
        float ema = c->snr_valid ? 0.7f * c->snr_ema + 0.3f * snr_db : snr_db;
        /* A control-mode frame's reading, with a data frame of the peer's
         * heard within CTL_READING_DATA_MS, does not move the rung estimate:
         * the data frames' readings are what the rungs carry.  The narrow
         * control frame reads low on a selective channel -- on MPD (NW8L's
         * IONOS) ~10 dB under the wide modes at 25-35 dB -- and two such
         * readings snapped the estimate to 2-3 dB, gating DATAC17 and
         * QAM16C2 while QAM16C2 delivered 90 % (#501).  It still counts for
         * the deafness test below, as it would have moved the estimate: that
         * asks whether the control mode gets through, and its own reading
         * says so.  With no data frame lately -- at connect, between
         * transfers -- the control frames are all there is, as before. */
        bool ctl_only = control && c->snr_valid && c->peer_data_ms &&
                        now - c->peer_data_ms < CTL_READING_DATA_MS;
        /* After S_FALLBACK_MS with nothing of the peer's decoded, the
         * estimate is from before the silence, and the silence says the
         * channel fell: the first reading after it counts whatever its mode,
         * and a lower one is taken as it is.  Smoothed from the estimate of
         * before, a -6 dB MFSK frame after 3 dB read -2.5, above the control
         * mode, and the peer's control went back on a DATAC16 that did not
         * get through, for another 90 s of silence (sim, step:3:-6:60 with
         * the control mode 4 dB low: message traffic unfinished in 1 h on
         * 10 seeds of 10).  On NW8L's IONOS MPD at -10 dB the caller, 144 s
         * without a decode, read -8.1 on DATAC16 and kept -6.8, above the
         * control mode, while the callee's answers on it went unheard. */
        if (c->snr_valid && now >= c->heard_ms + S_FALLBACK_MS) {
            ctl_only = false;
            if (snr_db < ema) ema = snr_db;
        }
        if (!ctl_only) {
            c->snr_ema = ema;
            /* How far a data frame's reading moves from the last one of its
             * mode (link_steady); a step of the channel is one move, not
             * fading: capped. */
            if (!control) {
                if (c->snr_data_mode == mode) {
                    float d = fminf(fabsf(snr_db - c->snr_data_last), SNR_MOVE_CAP_DB);
                    c->snr_move = c->snr_moves ? 0.7f * c->snr_move + 0.3f * d : d;
                    if (c->snr_moves < 255) c->snr_moves++;
                }
                c->snr_data_last = snr_db;
                c->snr_data_mode = mode;
            }
            /* Two readings in a row more than SNR_GATE_DB to one side of the
             * smoothed one move it to the nearer of them: smoothing is for a
             * noisy estimate, not for a channel that has moved.  In the sim,
             * step:-12:10, two MFSK frames at +10 dB read -0.8 smoothed, and the
             * session climbed DATAC3, DATAC1, DATAC17 one exchange each.  One
             * reading alone does not move it: a lucky frame does not open the
             * ladder.  The margin keeps fading out of it: with none, fade:5 8 KB
             * took 2.8 % longer; with 2 dB 0.2 %; with 3-8 dB the same as
             * without the rule, and the steps gained as much (120 seeds). */
            if (c->snr_valid) {
                float lo = c->snr_last < snr_db ? c->snr_last : snr_db;
                float hi = c->snr_last < snr_db ? snr_db : c->snr_last;
                if (lo > c->snr_ema + SNR_GATE_DB) c->snr_ema = lo;
                else if (hi < c->snr_ema - SNR_GATE_DB) c->snr_ema = hi;
            }
            c->snr_last = snr_db;
            c->snr_ms = now;
            c->snr_valid = true;
            ema = c->snr_ema;
        }
        if (c->ctl_deaf == CAR_DEAF_LOSS) {
            /* At BW500 keep the bounded hold: a strong MFSK answer or
             * data frame does not say DATAC16 works again (#863). Else
             * count the reading as it would have moved the estimate,
             * control readings included, as for the test below (#545). */
            if (c->ladder != LADDER_500 && ema >= CTL_LOSS_OFF_DB) {
                c->ctl_deaf = 0;
                car_trace(c, "I hear the peer well above the control mode (%.1f dB): control on it again",
                          ema);
            }
        } else if (c->ctl_deaf != CAR_DEAF_MFSK_TX &&
                   !(c->ctl_deaf == CAR_DEAF_HARD && (mercury_mode_is_mfsk(mode) || mercury_mode_is_psk(mode)))) {
            /* Deaf by evidence, only an OFDM frame decoded says the control
             * mode works again: a PSK3 frame, differential, gets through a
             * Doppler spread DATAC16 does not (#628 review). */
            bool was = c->ctl_deaf != 0;
            /* An MFSK frame's reading alone says I went deaf: 13.8 s of
             * tones average a fade out, and after the channel fell below
             * the control mode it is the one reading there is.  Smoothed, a
             * -9 dB frame after 0 dB read -2.7, I said I heard the peer, and
             * it put its control back on the control mode for another 90 s
             * of silence (sim, stepa:0:-9:20:12, the Winlink exchange of
             * #431: the client's 74 bytes took 311 s). */
            float db = !was && mercury_mode_is_mfsk(mode) && snr_db < ema ? snr_db : ema;
            bool deaf = was ? db < CTL_DEAF_OFF_DB : db < CTL_DEAF_ON_DB;
            c->ctl_deaf = deaf ? CAR_DEAF_SNR : 0;
            if (deaf != was)
                car_trace(c, "I hear the peer %s the control mode (%.1f dB)", deaf ? "below" : "above", db);
        }
    }
    bool ctl = control && decode_ctl(c, bytes, len, &m);
    bool marked = floor_marked(bytes, len, control);
    if (marked) ctl = decode_ctl(c, bytes + 1, len - 1, &m);   /* control, on the floor */
    if (control || marked) {
        if (!ctl) return false;
        if (control && mode == ARQ_CONTROL_MODE) c->datac16_ms = now;
        peer_heard(c, now);
        note_peer_ctl_deaf(c, m.ctl_deaf);
        c->peer_short = m.short_rung; c->peer_backlog = m.backlog;
        if (c->master) m_on_ctl(c, now, &m);
        else           s_on_ctl(c, now, &m, control ? ARQ_CONTROL_MODE : mode);
        return m.type == M_POLL && peer_ended(c, m.ending);
    }
    int lv = frame_level(c, mode);
    if (lv < 0 || !decode_data(bytes, len, &m, piece_of(c))) return false;
    if (m.left >= peer_keydown_cap(c, lv)) return false;   /* corrupt: no keydown on the rung is that long */
    peer_heard(c, now);
    note_peer_ctl_deaf(c, m.ctl_deaf);
    msg_t k;
    bool ending = false;
    if (m.has_ctl && lv == c->rx_level && decode_ctl(c, m.ctl, CAR_POLL_BYTES, &k) && k.type == M_POLL && k.h_n) {
        /* the poll first: it says what the round it rides in is */
        k.inline_end = now + after_frame_ms(c, lv, m.left) + TAIL_MS;
        c->peer_short = k.short_rung; c->peer_backlog = k.backlog;
        if (c->master) m_on_ctl(c, now, &k);
        else           s_on_ctl(c, now, &k, mode);
        ending = k.ending;
    }
    if (c->master) m_on_data(c, now, &m, lv);
    else           s_on_data(c, now, &m, lv);
    return peer_ended(c, ending);
}

void car_on_tx_done(car_t *c, uint64_t now)
{
    c->tx_busy = false;
    /* Asks unanswered are silence of another kind: S answers an ask on the
     * control mode, which I hear, not with a fast round multipath may take
     * (SILENT_MS).  After two, S's not hearing me is the one way left, and
     * S listens at the floor from S_FALLBACK_MS: go there then.  The
     * client of a Winlink exchange (#431) asked on DATAC16 for 150 s while
     * the RMS, deaf to it, already listened on MFSK (sim, stepa:0:-9:20:12:
     * 74 bytes in 213 s). */
    uint64_t silent = c->master && c->reqs >= 2 ? S_FALLBACK_MS : SILENT_MS;
    if (c->io.pattern && now >= c->heard_ms + silent && !(c->ctl_deaf && c->peer_ctl_deaf)) {
        car_trace(c, "nothing of the peer's decoded in %d s: control at the floor",
                  (int)((now - c->heard_ms) / 1000));
        if (c->ctl_deaf != CAR_DEAF_MFSK_TX) c->ctl_deaf = CAR_DEAF_SNR;
        if (c->peer_ctl_deaf != CAR_DEAF_MFSK_TX) c->peer_ctl_deaf = CAR_DEAF_SNR;
        /* Below the control mode is below DATAC15 too (CTL_DEAF_ON_DB): my
         * rounds go to the floor with my control, or the next went on the
         * rung the peer could no longer hear (sim, stepa:0:-9:20:12: one
         * more lost round, 22 s). */
        if (c->tx_level > 0) { c->tx_level = 0; c->tx_n = 1; }
    }
    if (!c->master) {                        /* S: its next slot is armed */
        c->s_tx_end = now;
        /* A poll moved my decoder to a rung M's rounds have not come on
         * yet.  If that round never comes, M goes back to the last rung it
         * came on: by then, listen there.  M waits out my answer slot first,
         * so this is in time. */
        if (c->s_asked_new) {
            c->s_asked_new = false;
            /* ...the round M may send: one frame more than I asked for when
             * the rest of its data fits in it (round_n).  Sized as asked, the
             * fallback came 1.2 s before the end of M's two-frame answer to a
             * one-frame probe, and I left the rung under it: QAM16C2 scored
             * dead at 12 dB (sim, cliff:12, UUCP-like script, seed 1). */
            int n = asked_n(c) < peer_keydown_cap(c, c->poll_level) ? asked_n(c) + 1 : asked_n(c);
            uint64_t round_end = now + D_OFDM_MS + TURN_G_MS + LEAD_MAX_MS +
                                 round_air(c, c->poll_level, n) + TAIL_MS + d_of_mode(lmode(c, c->poll_level));
            arm(c, CAR_T_W, round_end);
        }
        return;
    }
    m_log_add(c, now);
    /* My last ack after my application hung up opens no slot (M_END, #585) */
    if (c->m_kind == KD_DONE && c->hung_up) c->mlog[c->nmlog - 1].done = 0xFF;
    c->m_state = MS_WAIT;
    /* Decide when S's response slot is over, or once its answer is heard. */
    arm(c, CAR_T_M, mslot_hi(c, &c->mlog[c->nmlog - 1], 0) + TURN_G_MS);
    m_watch(c, now);                         /* ...and the air in it, for its continuations */
}

/* A pattern carries no id and a detector can false-alarm, so one is taken
 * only when it could be the answer: no sooner than its sender could key after
 * my keydown (a turnaround, or M's guard) plus the pattern's own air, and on
 * M, within the slot my keydown opened.  A BREAK the explorer heard 1.2 s
 * after a keydown made S send a round into M's (car_explore, cliff:-5 and
 * cliff:-9 both ways). */
#define PAT_MIN_MS (110 + PATTERN_AIR_MS)
/* ...less this much: my keydown's end is when I learn of it (TX_COMPLETE,
 * once the sound card has played out), and that is late on the air by its
 * playback latency, where the peer dates it from its decode.  With no
 * allowance but the detector's own ~0.24 s, a pattern keyed on time came in
 * early: on air (N3JXB to KG9NI, 1.9.25, 2026-11-23) 6 of 12 were ignored,
 * detected 1.41-1.45 s after KG9NI's PTT OFF against a bound of 1.45 s --
 * KG9NI's TX_COMPLETE ~0.25 s after its audio ended.  Still above 1.2 s,
 * where the explorer's spurious BREAK made S send a round into M's. */
#define PAT_LATE_END_MS 200
static bool pattern_in_time(const car_t *c, uint64_t now)
{
    if (c->master) {
        if (!c->nmlog) return false;
        const car_mlog_t *l = &c->mlog[c->nmlog - 1];
        return now + PAT_LATE_END_MS >= l->e + TG_MS + PAT_MIN_MS && now <= mslot_hi(c, l, 0) + D_PAT_MS;
    }
    if (!c->s_tx_end || now + PAT_LATE_END_MS < c->s_tx_end + TURN_G_MS + PAT_MIN_MS) return false;
    /* ...and before my next slot, where I would have gone on regardless */
    return !c->anc.on || now < c->anc.eh + TG_MS + (uint64_t)c->anc.i * c->anc.p;
}

void car_on_pattern(car_t *c, uint64_t now, int kind)
{
    c->last_carrier_ms = now;
    peer_heard(c, now);
    c->rx_late = false;
    if (c->tx_busy || !(c->floor_waiting || c->pat_waiting)) return;
    if (!pattern_in_time(c, now)) {
        car_trace(c, "pattern %s out of time: ignored", kind == CAR_PATTERN_BREAK ? "BREAK" : "ACK");
        return;
    }
    if (!tx_on_pattern(c, kind)) return;
    if (c->master) {
        c->s_answered = true;
        c->ok_lv = c->last_lv; c->fell_back = false;
        c->s_prev_lv = c->last_lv;      /* S stays where my round came */
        if (c->m_kind == KD_BOTH) c->status_seen = true;   /* S had no round to send, or it would have */
        /* the answer to my round: my latest keydown */
        m_heard_end(c, now, c->nmlog ? c->mlog[c->nmlog - 1].mk : -1, false, 0);
    } else {
        /* M's answer to my round: my next round is its response.  A pattern
         * names no keydown; my rounds keep the poll id they follow. */
        s_heard_m(c, now);
        c->ok_lv = c->last_lv;
        s_anchor(c, ANC_PATTERN, 0xFF, now, D_PAT_MS, c->tx_level == 0 && c->io.pattern ? K_FLOOR : 0, r_floor_ms(c));
    }
}

bool car_expect_pattern(const car_t *c)
{
    return (c->floor_waiting || c->pat_waiting) && !c->tx_busy;
}

/* What data the application gives me waits for when it cannot go at once.
 * On air a command typed at N3JXB took 2-11 s to key and the log said
 * nothing: it came while M waited out K7EK's answer slot, and was planned only
 * when that ended, so no hold was logged (#495).  The keydown that carries it
 * is in the log, so the wait reads off the timestamps. */
static const char *app_wait_why(const car_t *c)
{
    if (!c->master)              return "the peer's next keydown: I key only in its slots";
    if (c->tx_busy)              return "my keydown on the air, then the peer's answer slot";
    if (!c->m_keyed && c->m_state == MS_WAIT) return "the ACCEPT turnaround guard";
    if (c->m_state == MS_WAIT)   return "the peer's answer slot";
    return "a time clear of the peer's slots";
}

void car_on_app_data(car_t *c, uint64_t now)
{
    c->idle = false;
    /* An ack or an answer waiting for my application: it came. */
    if (c->master && c->plan == KD_DONE && !c->tx_busy) { c->plan_not_before = 0; m_try(c, now); return; }
    if (!c->master && c->anc.on && c->anc.waited && c->anc.i == 0 && !c->tx_busy) { s_slot(c, now); return; }
    if (c->master && c->m_state == MS_IDLE && !c->tx_busy) {
        c->m_state = MS_WAIT;
        arm(c, CAR_T_M, now);
        return;
    }
    /* Only for data that starts a send: not for each piece of a stream
     * already going out in blocks. */
    if (!c->nsb) car_trace(c, "tx: my application's data waits for %s", app_wait_why(c));
}

/* Wait for M's next keydown before scoring an untried rung. Usually
 * only with SNR to spare. Also for the first single PSK3 probe up from
 * MFSK2K at its threshold: losing the poll alone can otherwise keep the
 * rest of a file on MFSK2K. A REQ naming a lost PSK3 frame scores it
 * itself; don't charge it here as well. BW500 has another ladder. */
static bool hold_probe_score(const car_t *c)
{
    int lv = c->poll_level;
    if (c->rung[lv].rounds || c->rung[lv].probe_at) return false;
    if (fade_unsure(c, lv)) return false;
    if (!level_marginal(c, lv)) return true;
    return c->s_prev_lv == 1 && asked_n(c) == 1 &&
           lmode(c, 1) == MERCURY_MODE_MFSK_W2 && lmode(c, lv) == MERCURY_MODE_PSK3 &&
           c->snr_ema >= ARQ_SNR_MIN_PSK3_DB;
}

void car_on_time(car_t *c, uint64_t now)
{
    for (;;) {
        int due = -1;
        for (int t = 0; t < CAR_NTIMERS; t++)
            if (c->deadline[t] && c->deadline[t] <= now && (due < 0 || c->deadline[t] < c->deadline[due]))
                due = t;
        if (due < 0) return;
        c->deadline[due] = 0;
        if (due == CAR_T_M) m_timer(c, now);
        else if (due == CAR_T_S) s_slot(c, now);
        else if (due == CAR_T_W && c->master) m_watch(c, now);
        else if (due == CAR_T_F && c->master) ctl_loss_expired(c);
        else if (due == CAR_T_W) {
            /* Not off the floor once the silence fallback is due: M's control
             * comes there after its own silence (SILENT_MS), and going back to
             * the rung of an older poll took S off it for good (explorer,
             * cliff:-5, a floor poll and two handovers lost: M sent MFSK
             * control for 20 minutes to an S on DATAC4). */
            if (c->rx_level == 0 && now >= c->heard_ms + S_FALLBACK_MS) {
                car_trace(c, "rx: nothing from the peer in %d s -- staying at the floor",
                          (int)((now - c->heard_ms) / 1000));
            } else if (c->rx_level == c->poll_level && c->s_prev_lv >= 0 && c->poll_level != c->s_prev_lv) {
                /* Not off the floor when I asked for it: the round is scored
                 * as any other, but I go on listening there.  An M that has
                 * my poll stays: a floor round with no answer is followed by
                 * more of them (floor_silent), and nothing else decodes the
                 * floor in a session.  On air (N3JXB-1 -> K7EK, 24 Dec 2026,
                 * M read at -5.9 dB) I went back to MFSK2K 9 s into M's
                 * second floor round, missed the third whole, and came back
                 * on my own silence 2 s into the fourth.  An M that never had
                 * the poll asks again on its control: the control mode, which
                 * I decode on any rung, or the floor, and there I must be
                 * (sim, step:0:-10:60, messages: back on DATAC3 I missed it
                 * until my own silence, 65 s later). */
                bool stay = c->poll_level == 0 && c->io.pattern;
                if (stay) car_trace(c, "rx: no round on the floor -- staying there");
                else car_trace(c, "rx: no round on lv=%d -- back to lv=%d", c->poll_level, c->s_prev_lv);
                /* s_settle_probe resolves this at the next answer. */
                if (hold_probe_score(c)) {
                    c->rung[c->poll_level].probe_at = now ? now : 1;   /* 0 would read as unmeasured */
                } else {
                    c->round_seen = 0; c->round_frames = asked_n(c);
                    rx_measure(c, c->poll_level, now);
                }
                if (!stay) bind_rx(c, c->s_prev_lv);
            }
        }
        else if (c->rx_level != 0) {
            car_trace(c, "rx: nothing from the peer in %d s -- listening at the floor", (int)(S_FALLBACK_MS / 1000));
            bind_rx(c, 0);
        }
    }
}

/* Three exchanges at the rung in use, either way: enough for a lost round to
 * be asked about and answered.  A fixed 30 s drain dropped the last UUCP
 * reply at the floor, where one exchange takes 40-50 s (on air, car29 at
 * 2 %: the final 36 bytes; the caller's uucico failed). */
uint64_t car_drain_budget_ms(const car_t *c)
{
    int lv = c->tx_level >= 0 ? c->tx_level : 0;
    if (c->poll_level < lv) lv = c->poll_level;          /* the slower way */
    uint64_t exchange = (uint64_t)s_round_ms(c, lv, peer_keydown_cap(c, lv)) + s_ctl_ms(c) + 2 * TG_MS +
                        D_MFSK_MS + 2 * TURN_G_MS;
    return 3 * exchange;
}

uint64_t car_answer_due_ms(const car_t *c, uint64_t keyed_by)
{
    uint64_t due = 0;
    if (!c || !c->master) return 0;
    /* Whether I am still waiting or have planned my next keydown, it waits
     * for these slots too (m_free_from). */
    for (int j = 0; j < c->nmlog; j++) {
        const car_mlog_t *l = &c->mlog[j];
        if (l->e > keyed_by || (l->done & 1u)) continue;
        uint64_t hi = mslot_hi(c, l, 0) + TURN_G_MS;   /* as car_on_tx_done arms CAR_T_M */
        if (hi > due) due = hi;
    }
    return due;
}

uint64_t car_peer_keydown_until(const car_t *c)
{
    /* A frame of M's round, decoded with more of the keydown still to come
     * (its left; a poll carrying its round, the round's size), anchors the
     * keydown's end, and my first slot after it (s_on_data, s_on_ctl).  Not
     * yet into that slot, M is on the air until then. */
    if (!c || c->master || !c->anc.on || c->anc.i != 0) return 0;
    if (c->anc.kind != ANC_ROUND && c->anc.kind != ANC_BOTH) return 0;
    return c->anc.eh;
}

uint32_t car_unsensed_round_ms(const car_t *c)
{
    if (!c) return 0;
    uint32_t ms = 0;
    if (c->poll_n > 0 && mercury_mode_is_psk(lmode(c, c->poll_level)))
        ms = s_round_ms(c, c->poll_level, c->poll_n);
    /* The peer's keydown opens with the short control frame when it hears
     * me well, by the reading I report of it (ctl_mode); that reading only
     * moves by the path's changes since, which mine follows too, so a
     * margin under the gate covers it.  Not to a peer whose control goes on
     * the floor.  Only where the peer answers my keydown: the callee always
     * does, in my slots; the caller, unless nothing is in flight either way
     * (car_is_idle), when it keys next on its own idle timer, out of the
     * reply window this covers.  Held into that timer's poll, the short
     * frame alone and unsensed, the callee's out-of-turn DISCONNECT met it:
     * callers told 342 -> 317 of 360 (#629 review, ctl_loss_abort_told). */
    if ((c->master || !car_is_idle(c)) &&
        !peer_ctl_on_floor(c) && !(my_snr(c) < ARQ_SNR_MIN_CTL_FAST_DB - CTL_FAST_MARGIN_DB))
        ms += (uint32_t)mode_air(ARQ_CONTROL_MODE_FAST) + CHAIN_GAP_MS;
    return ms;
}

/* My silence moves my control to the floor at the end of the first keydown
 * of mine at or after heard_ms + SILENT_MS -- or + S_FALLBACK_MS once two
 * asks in a row are unanswered (car_on_tx_done) -- and in silence I key at
 * least once a floor exchange: my poll, S's slot for its answer, the guards
 * and the ask again (~37 s at 2300 Hz, ~64 s at 500 Hz; in the sim, nvis, M
 * keyed every ~34 s).  So the move is over by heard_ms + SILENT_MS + one
 * exchange, with no state kept for it.  S, bound to a rung above, may have
 * decoded that keydown, and listens at the floor only S_FALLBACK_MS after it
 * (plus its decode): my MFSK polls before then are not heard.  The first
 * poll of mine keyed once S is there starts within one exchange and is over
 * one poll later; its answer is waited for as any other (car_answer_due_ms).
 * The lost-peer watchdog counted only from the last frame heard: with the
 * default 150 s silence, 240 s left 90 s after the move, the very time S's
 * fallback takes, and the session ended 1.9 s before S listened at the floor
 * (sim, nvis, a B2F-shaped exchange, seed 68: the FF never sent).
 * specs/rungs/FloorSilence.tla, FloorSilence_Lost.cfg; mutant Mut_fs_oldmark.
 *
 * SILENT_MS even with reqs >= 2: reqs is what it is now, not at the move.
 * Two asks may go unanswered only after heard_ms + S_FALLBACK_MS, and the
 * move then comes on the SILENT_MS branch; the bound on S_FALLBACK_MS ended
 * such a session at the 240 s mark (sim, fade:-5, seed 1147: reqs reached 2
 * at 158 s, the move at 162 s).  The cost is on a vanished peer: the caller
 * ends later (specs/rungs/README.md, FloorSilence).
 *
 * Not covered: a poll held off the air by listen-before-talk, or kept back
 * by the continuation slots of a floor poll that asked for more than one
 * frame, may start later than one exchange after S listens at the floor.
 * Such a session ends at this mark, not earlier than before #623.
 *
 * Before the move too: the bound is one, whether my control is on the floor
 * yet or not.  Held back until it was, the mark stayed at 240 s whenever my
 * silence had not moved my control by then, and with silence_fallback_s at
 * ~230 or more it often had not: the move comes at the first keydown end at
 * or after heard_ms + SILENT_MS, up to an exchange later, and the session
 * ended with the floor never tried (sim, fade:-5, silence 230, seed 1173:
 * the last frame heard at 225.46 s, my last keydown before the mark ended at
 * 455.25 s, 0.2 s short of the rule, and the watchdog ended it at 472 s).
 * specs/rungs/FloorSilence_Late.cfg; mutant Mut_fs_floorgate.
 *
 * S, the same race from my side: M's silence counts from the last frame of
 * mine it heard, at most the decode of my last keydown (s_tx_end), so M's
 * control is on the floor by s_tx_end + D_MFSK_MS + SILENT_MS + one exchange,
 * and I listen there by heard_ms + S_FALLBACK_MS.  M's first floor poll after
 * both is keyed within one exchange and over one poll (and my decode) later.
 * My last keydown can come well after the last frame I heard -- an answer
 * slot, a poll of mine M missed -- and 240 s from the frame I heard ended
 * the session 1.2-7.4 s into that poll (sim, BW500, fade:-5, seeds 2211,
 * 2473, 2763: M polled the floor at 519.7 s, S gave up at 520.9 s).  The
 * same not-covered cases as M's. */
uint64_t car_recover_by_ms(const car_t *c)
{
    if (!c || !c->io.pattern) return 0;
    uint64_t poll = s_ctl_for(c, true);                  /* a control frame at the floor */
    uint64_t exchange = poll + TG_MS + D_MFSK_MS + poll + 2 * TURN_G_MS + IDLE_POLL_MIN_MS;
    if (!c->master) {
        if (!c->s_tx_end) return 0;
        uint64_t moved_by = c->s_tx_end + D_MFSK_MS + SILENT_MS + exchange;   /* M's control */
        uint64_t floor_by = c->heard_ms + S_FALLBACK_MS;                       /* my decoder */
        return (moved_by > floor_by ? moved_by : floor_by) + exchange + poll + D_MFSK_MS;
    }
    uint64_t moved_by = c->heard_ms + SILENT_MS + exchange;   /* either branch of the rule */
    return moved_by + D_MFSK_MS + S_FALLBACK_MS + exchange + poll;
}

bool car_is_master(const car_t *c) { return c && c->master; }
bool car_peer_ending(const car_t *c) { return c && c->master && c->end_req == CAR_END_WISH; }
bool car_caller_hung_up(const car_t *c) { return c && !c->master && !c->anc.on && c->anc.kind == ANC_END; }

uint64_t car_free_at(const car_t *c, uint64_t now, uint64_t len)
{
    return c->master ? m_free_from(c, now, len) : now;
}

/* A keydown of mine that ended at end while the session tears down (one cut
 * by an ABORT, say); the peer may answer it tg later, as the session's
 * control (MFSK to a control-deaf end), up to D late: the longest control
 * answer there is, the floor frame. */
void car_log_ctl(car_t *c, uint64_t end, uint32_t tg)
{
    if (!c->master) return;
    m_note(c, KD_REQ, s_ctl_ms(c), my_ctl_d(c), 0, 0);
    m_log_add(c, end);
    c->mlog[c->nmlog - 1].tg = tg;
}

/* My DISCONNECT, which ended at end: the peer answers it on the control mode,
 * or the floor when my last frames told it I am deaf to the control mode, as
 * a poll's slot (m_key_plan).  car_log_ctl's floor-sized slot held a lost
 * DISCONNECT's retry 30 s after it at 500 Hz (26.6 s of MFSK), past BPQ32's
 * ABORT, and the retry never went (on air, KG9NI and K7EK, 40 m, 16 and 17
 * Nov 2026: the callee to its 240 s watchdog, three times). */
void car_log_disconnect(car_t *c, uint64_t end, uint32_t tg)
{
    if (!c->master) return;
    m_note(c, KD_REQ, s_ctl_for(c, c->ctl_deaf), my_ctl_d(c), 0, 0);
    m_log_add(c, end);
    c->mlog[c->nmlog - 1].tg = tg;
}

void car_wish_end(car_t *c)
{
    if (c->master) {
        if (!c->hung_up)
            car_trace(c, "ending: my application has hung up -- my ack says so, no slot after it");
        c->hung_up = true;
        return;
    }
    if (c->end_req) return;
    c->end_req = CAR_END_WISH;
    car_trace(c, "ending: my application has hung up -- my polls say so");
}

bool car_owes_ack(const car_t *c)
{
    /* Every poll records what it acknowledges (send_poll_ex, send_pattern),
     * the caller's DONE among them.  The caller once had no owed ack here:
     * its DISCONNECT, keyed inside the DONE's grace, took the DONE's place,
     * and the callee logged its last bytes unconfirmed, all delivered (#585). */
    return c->deliver_seq != c->seq_at_ask;
}

bool car_keyed(const car_t *c) { return c->tx_busy; }

void car_request_end(car_t *c)
{
    if (c->master) return;
    c->end_req = CAR_END_SLOT;
    car_trace(c, "ending: the DISCONNECT goes in my next slot");
}

/* A callee that has left the session lingers (arq_fsm.c, ARQ_TD_LINGER): the
 * caller never heard it go, keys on by its slot rule, and is answered only
 * where the session's S would key -- in the response slot of a keydown whose
 * end S decoded in time (s_anchor, s_on_ctl, s_on_data), and only with a
 * keydown the slot M keeps for it holds.  So: a control frame (not one with
 * a round behind it, nor an M_END ack, which opens no slot), or the last
 * frame of a round (left 0).  The slot M keeps is m_key_plan's: S's control
 * on the mode the frame's control-deaf bit says, or the round a poll asks
 * for if longer.  An earlier frame of a round can carry the poll that sized
 * the slot (KD_BOTH): the round's end alone gives the round's slot, which
 * is never longer.  Answered a guard after the frame, the PR's first rule
 * keyed a 13.5 s DISCONNECT over the second frame of a two-frame floor
 * round (specs/turns, LINGER; Mut_lingerdecode).  Reads c, changes nothing. */
bool car_linger_slot(const car_t *c, uint64_t now, const uint8_t *bytes, size_t len, int mode, bool control,
                     uint32_t age_ms, uint64_t *open_ms, uint32_t *room_ms, bool *peer_deaf)
{
    if (!c || c->master || age_ms > d_of_mode(control ? ARQ_CONTROL_MODE : mode)) return false;
    uint64_t end = (now > age_ms ? now - age_ms : now) + TAIL_MS;
    msg_t m;
    bool ctl = control && decode_ctl(c, bytes, len, &m);
    bool marked = floor_marked(bytes, len, control);
    if (marked) ctl = decode_ctl(c, bytes + 1, len - 1, &m);
    uint32_t room;
    if (control || marked) {
        if (!ctl || m.h_n || (m.type == M_POLL && m.ending) || m.type == M_STATUS) return false;
        room = s_ctl_for(c, m.ctl_deaf);
        if (m.type == M_POLL && m.n && s_round_ms(c, m.level, m.n) > room) room = s_round_ms(c, m.level, m.n);
    } else {
        int lv = frame_level(c, mode);
        if (lv < 0 || !decode_data(bytes, len, &m, piece_of(c))) return false;
        if (m.left) return false;                /* the round goes on */
        room = s_ctl_for(c, m.ctl_deaf);
        if (s_pat_ms() > room) room = s_pat_ms();
    }
    *open_ms = end + TG_MS;
    *room_ms = room;
    *peer_deaf = m.ctl_deaf;
    return true;
}

/* How long a keydown of one frame on mode is, as the slot bounds count it. */
uint32_t car_keydown_ms(int mode) { return LEAD_MAX_MS + (uint32_t)mode_air(mode) + TAIL_MS; }
