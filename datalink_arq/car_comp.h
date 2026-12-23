/* car_comp -- the carousel's payload-compression backend, PPMd var.H (#506).
 *
 * One adaptive model per session direction, carried across every block.  The
 * caller encodes a block's payload through the sending model and the range
 * coder is flushed at the block's end, so a block's bytes are self-delimiting
 * given the model and a block still decodes on its own bytes (the floor's
 * included); the receiver decodes the blocks through its own model in the
 * same order, which the window already guarantees.
 *
 * Whether a block compresses is measured, not guessed: the coder spends
 * -log2 p(byte | the bytes before it) bits on each byte, within a few bytes a
 * segment, so the encoded length is the data's information as this model, the
 * one the receiver has, sees it.  No estimate made beforehand can be better
 * than that length, and it costs nothing extra, for the model must take the
 * bytes whichever way they go.  car_comp_wins compares it with the same room
 * filled with the bytes as they are, and the block goes the way that carries
 * more.  So no block is behind a plain one by more than its tag byte, whatever
 * the data, and there is nothing to tune.
 *
 * A model cannot be un-fed: by the time the sender can tell that a block did
 * not shrink, the bytes encoded have gone through its model.  The block is
 * then sent stored, filled to its room, the bytes the coder did not reach are
 * absorbed (car_comp_absorb), and the receiver feeds all the stored bytes
 * through its own model, so the two models stay equal.
 *
 * The code is the LZMA SDK 23.01's PPMd7, vendored in ppmd7/ (public domain):
 * no library, no build flag.  The order and the model's memory are fixed at
 * compile time and both ends must agree, so they are not configurable.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef CAR_COMP_H
#define CAR_COMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The model's order and memory (compile time).  A session holds two models,
 * one per direction: 2 x CAR_COMP_MEM while compression is on, nothing when it
 * is off. */
#ifndef CAR_COMP_ORDER
#define CAR_COMP_ORDER 6
#endif
#ifndef CAR_COMP_MEM
#define CAR_COMP_MEM (4u << 20)
#endif

/* A model for one direction of a session, or NULL on allocation failure. */
void *car_comp_open(void);
void  car_comp_free(void *model);

/* Encode the next block: as many of the @avail bytes at @in (up to 0xFFFF) as
 * fit in @out_cap through the sending model, and no more -- the block is
 * filled whatever the ratio, with no trial and no estimate.  *@used is how
 * many bytes the model has consumed, and the block carries exactly those.
 * @return the encoded length (a 2-byte count of the bytes, then the range
 * coder's bytes), never more than @out_cap, or 0 (and *@used 0, the model
 * untouched) if not even one byte fits.  (size_t)-1 if the output overran
 * @out_cap, which the reserve before each symbol rules out: the model has then
 * taken *@used bytes it cannot give back, and the caller must end the session.
 * The bytes are consumed whatever the caller then does (car_comp_wins). */
size_t car_comp_encode(void *model, const uint8_t *in, size_t avail,
                       uint8_t *out, size_t out_cap, size_t *used);

/* Decode the next block through the receiving model, in order.  @out holds
 * at least @app_max bytes.  @return the decoded length, or (size_t)-1 on any
 * error (bad length, truncated or trailing coder bytes). */
size_t car_comp_decode(void *model, const uint8_t *in, size_t len,
                       uint8_t *out, size_t app_max);

/* Does the encoded form carry the block?  @coded bytes hold @used of the
 * application's; stored, the block would hold @raw (the queued bytes, at most
 * the room).  The form that carries more goes, and the shorter one when they
 * carry the same.  False: absorb the bytes from @used to @raw, and store @raw. */
static inline bool car_comp_wins(size_t used, size_t coded, size_t raw)
{
    return used > raw || (used == raw && coded < raw);
}

/* A stored block's bytes, in order, through a model: the receiver's, all of
 * them, and the sender's, those it did not encode. */
void car_comp_absorb(void *model, const uint8_t *in, size_t len);

/* An upper bound on the encoded size of @len bytes. */
size_t car_comp_bound(size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CAR_COMP_H */
