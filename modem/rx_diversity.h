/* Receive diversity: one frame heard by more than one receiver (#532).
 *
 * With an extra receiver (a second radio, an SDR on the LAN) every decoder
 * set hands its CRC-valid frames to the same funnel, process_received_frame.
 * A frame both receivers decoded would then reach the ARQ layer twice: a
 * repeated data piece is harmless, a repeated poll is answered twice.  This
 * module decides, per frame, whether it is the first copy (deliver) or the
 * other receiver's copy of one already delivered (drop).  That is selection
 * diversity: whichever receiver decodes a frame first delivers it.
 *
 * Branch 0 is the main radio, branches 1..RXDIV_MAX_BRANCHES-1 the extra
 * receivers.  Frames from the SAME branch are never compared: the main
 * path's behaviour, repeats included, is exactly what it was.  A frame is a
 * duplicate only when an earlier, still unmatched frame with the same bytes
 * and mode came from ANOTHER branch, at the time the other branch's copy is
 * expected.  The match consumes that earlier frame, so a genuine repeat of
 * the frame later on is delivered as usual.
 *
 * The time compared is the frame's END as each branch saw it (now minus the
 * decoder's own backlog).  An extra receiver hears it later than the main
 * radio by its transport delay (SDR buffering, the network): each matched
 * pair is a measurement of that delay, and the median of the latest ones is
 * the branch's delay.  Until a branch has one, the configured default stands
 * with a wider tolerance.  rxdiv_branch_delay_ms() gives it to the caller,
 * which adds it to the frame's age so the ARQ layer times its answers from
 * when the frame was really on the air.
 *
 * Pure logic with its own lock: no audio, no ARQ.  Pinned by
 * tests/modem/test_rx_diversity.c.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_RX_DIVERSITY_H
#define MERCURY_RX_DIVERSITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RXDIV_MAX_BRANCHES   4
#define RXDIV_HISTORY        32   /* frames remembered across all branches     */
#define RXDIV_DELAY_SAMPLES  9    /* matched pairs the delay median runs over  */

/* How far a copy may land from where the branch's delay puts it.  Measured:
 * the two decoders see the frame end at chunk granularity (tens of ms) plus
 * the transport's jitter.  Unmeasured, the default delay is only a guess. */
#define RXDIV_TOL_MEASURED_MS   600
#define RXDIV_TOL_DEFAULT_MS    2000

/* Older than this a frame can no longer match: past every tolerance. */
#define RXDIV_FORGET_MS         10000

/* Our own transmitted frames, remembered so an extra receiver's copy of one
 * is never delivered as the peer's (it hears our transmitter at full
 * strength).  Long enough for the longest frame (MFSK500's 26 s) and any
 * delay; frames are remembered by their payload alone (no CRC, no mode). */
#define RXDIV_TX_HISTORY        64
#define RXDIV_TX_MEMORY_MS      60000

/* How modem.c times an extra receiver's frames from its measured delay
 * (div_frame_age): only with this many measurements, and from the lowest of
 * them less this margin, so the error is late while the delay stays in its
 * recent range.  A measurement that falls further below than the margin
 * means the estimate was early until then (a network SDR's buffer reset,
 * say): it is counted and kept for the caller to report
 * (rxdiv_take_delay_drop). */
#define RXDIV_ANCHOR_MIN_PAIRS  3
#define RXDIV_ANCHOR_MARGIN_MS  100

/* Reset everything, and set the delay an extra branch is assumed to have
 * before any pair has been measured (ms; negative is taken as 0). */
void rxdiv_reset(uint32_t default_delay_ms);

/* A CRC-valid frame from `branch` (bytes as the decoder gives them, CRC
 * last), whose end the branch's decoder placed at end_ms (a monotonic clock:
 * now minus the decode's age).  Returns true when it is the first copy and
 * must be delivered, false when it is another branch's copy of a frame
 * already delivered, or (extra branches) one of our own transmitted frames
 * (rxdiv_note_tx).  Branches out of range are delivered and not
 * remembered. */
bool rxdiv_admit(int branch, const uint8_t *bytes, size_t len, int mode, uint64_t end_ms);
/* The same, with two more things:
 *
 * answered: whether this copy, if delivered, goes up timed so that it can
 * be answered (always, for the main radio; for an extra receiver only once
 * its delay is known well enough, modem.c div_frame_age).  An extra
 * receiver's copy that went up as data only does not swallow the main
 * radio's copy after it: that one is delivered too (*again), as the one
 * the frame is answered from.  The frame then reaches ARQ twice, once too
 * late to answer and once in time, which every consumer takes as a repeat.
 *
 * *own (when not NULL) says whether a refusal was one of our own frames
 * rather than a duplicate; *again (when not NULL) whether a delivery is
 * the main radio's copy of a frame an extra receiver delivered first. */
bool rxdiv_admit_ex(int branch, const uint8_t *bytes, size_t len, int mode, uint64_t end_ms,
                    bool answered, bool *own, bool *again);

/* The delay of `branch` behind the main radio, in ms: measured if any pair
 * has been, else the default.  0 for branch 0, and 0 for a branch ahead of
 * the main radio (an offset: its frames are not older than they say). */
uint32_t rxdiv_branch_delay_ms(int branch);
/* The same, signed, for the log: negative when `branch` decodes ahead. */
int32_t rxdiv_branch_delay_signed_ms(int branch);
/* Whether that delay is a measurement. */
bool rxdiv_branch_delay_measured(int branch);
/* The spread of the measurements: the lowest and highest of the latest
 * RXDIV_DELAY_SAMPLES, signed (negative: the extra receiver decodes ahead
 * of the main radio), and how many there are.  0
 * (and *lo = *hi = 0) when none: the caller decides whether a frame's age
 * is known well enough to time an answer from (modem.c). */
int rxdiv_branch_delay_range(int branch, int32_t *lo, int32_t *hi);

/* Whether a measurement of `branch` fell more than RXDIV_ANCHOR_MARGIN_MS
 * below the lowest of the RXDIV_ANCHOR_MIN_PAIRS or more before it, since
 * the last call: if so, true with that measurement in *d and the lowest it
 * fell below in *lo (both ms, signed), and the event is
 * cleared.  The estimate itself follows at once: the measurement is in the
 * range from then on. */
bool rxdiv_take_delay_drop(int branch, int32_t *d, int32_t *lo);

/* A frame we transmitted: its payload, the bytes before the CRC, at now_ms.
 * rxdiv_admit() then refuses an extra branch's frame with the same payload
 * (bytes less its last two, the CRC) for RXDIV_TX_MEMORY_MS, whatever the
 * delay: our own transmission heard back is never the peer's. */
void rxdiv_note_tx(const uint8_t *payload, size_t len, uint64_t now_ms);

/* Counters, for the log and the tests. */
typedef struct {
    uint32_t delivered[RXDIV_MAX_BRANCHES];  /* first copies, per branch       */
    uint32_t dropped[RXDIV_MAX_BRANCHES];    /* duplicates, per branch         */
    uint32_t own[RXDIV_MAX_BRANCHES];        /* our own frames heard back      */
    uint32_t delay_drops[RXDIV_MAX_BRANCHES];/* measurements below the estimate */
    uint32_t again[RXDIV_MAX_BRANCHES];      /* extra branch b's data-only copies
                                                the main radio's copy followed,
                                                delivered (not in delivered[0]) */
} rxdiv_stats_t;
/* From those: frames an extra branch alone decoded (no main copy so far)
 * are delivered[b] - dropped[0] - again[b] (one extra branch); frames both
 * decoded, dropped[0] + dropped[b] + again[b]; the main radio alone,
 * delivered[0] - dropped[b]. */
void rxdiv_get_stats(rxdiv_stats_t *out);

#endif /* MERCURY_RX_DIVERSITY_H */
