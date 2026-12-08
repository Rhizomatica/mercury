/* rx_blanker -- impulse noise blanker for captured audio.
 *
 * Static crashes, power-line and switching-supply noise reach the receiver as
 * impulses: after the radio's IF filter each is a burst ~1-2 ms long that can
 * stand 20-40 dB over the noise floor (an S3 floor with S7-S9 peaks).  A
 * frame's decoder spreads such a burst over every carrier and every symbol it
 * touches; zeroed instead, the burst costs the frame only the few ms of signal
 * under it, which the LDPC code carries.
 *
 * Per block (5 ms) the median of |x| measures the floor: a burst shorter than
 * half a block does not move a median.  The reference is the median of the
 * last RX_BLANKER_RING block medians (160 ms), so it follows a fade; a block
 * whose median jumps, and the two after it too, resets it (a frame starting,
 * a fade coming up), so a level change is never mistaken for impulses; one
 * or two raised blocks are an impulse's ring, kept out of the reference.
 * A block is judged once the two after it are in.  A sample over k_sigma
 * times the floor's sigma is an impulse.  Zeroed with it is the ring around
 * it: the samples either side whose envelope (max |x| within 3 samples)
 * stays over k_low sigmas, up to max_ext samples each way -- so a strong
 * impulse loses its whole ring and a weak one only a few samples.  (A count of
 * samples over k_sigma cannot tell a level change from impulses: a 40 dB
 * impulse rings over it for most of a block.)
 *
 * The output runs RX_BLANKER_DELAY samples (25 ms) behind the input: the
 * two blocks of lookahead, and room to follow a ring back before the
 * impulse's peak.
 *
 * All state is in the rx_blanker_t, one per audio stream.  libm only.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RX_BLANKER_H
#define RX_BLANKER_H

#include <stdbool.h>
#include <stdint.h>

#define RX_BLANKER_BLOCK  40      /* 5 ms at 8 kHz                              */
#define RX_BLANKER_RING   32      /* block medians in the floor's reference     */
#ifndef RX_BLANKER_LOOKAHEAD
#define RX_BLANKER_LOOKAHEAD 2    /* blocks: a level change holds this long     */
#endif
#define RX_BLANKER_DELAY  ((RX_BLANKER_LOOKAHEAD + 1) * RX_BLANKER_BLOCK + 48 + 32)
                                  /* the output's lag: the lookahead, a ring's
                                     reach back (48) and margin                */
#define RX_BLANKER_HIST   1024    /* history kept, a power of two > DELAY + BLOCK */

typedef struct {
    float    k_sigma;             /* an impulse: over this many sigmas         */
    float    k_low;               /* its ring: envelope over this many sigmas  */
    float    jump;                /* a block median this many times the
                                     reference resets it (level change)        */
    int      max_ext;             /* ring followed at most this far each way   */

    int16_t  hist[RX_BLANKER_HIST];
    uint8_t  zero[RX_BLANKER_HIST];
    uint64_t n;                   /* samples in so far                         */
    float    med[RX_BLANKER_LOOKAHEAD + 1];   /* the last blocks' medians      */

    float    ring[RX_BLANKER_RING];
    int      rpos, rcount;
    float    ref;                 /* the floor's median |x|                    */

    uint64_t blanked, impulses, level_blocks;   /* level_blocks: resets */
} rx_blanker_t;

/* NULL when off: nothing allocated, and the process calls pass audio through. */
rx_blanker_t *rx_blanker_new(bool on);
void rx_blanker_free(rx_blanker_t *b);

/* In place, cnt samples in and cnt out, delayed by RX_BLANKER_DELAY (the
 * first RX_BLANKER_DELAY out are silence).  b == NULL: untouched. */
void rx_blanker_process(rx_blanker_t *b, int16_t *x, int cnt);

/* The receive path is flushed (our keydown ended, or a backlog was dropped):
 * what is still in the delay line is from before the flush and comes out as
 * zeros (RX_BLANKER_DELAY of them), not counted as blanked.  The floor's
 * reference is kept: the noise is the same after the gap.  b == NULL: no-op. */
void rx_blanker_flush(rx_blanker_t *b);

#endif
