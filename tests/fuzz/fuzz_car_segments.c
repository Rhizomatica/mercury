/* libFuzzer target: a compressed carousel block as it arrives off the air (#803).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * deliver_in_order() (carousel.c, static: this file includes it) reads a received
 * block's pieces: for a compressed block, a tag byte and then segments, each a
 * 2-byte length and that many bytes of the backend's coded stream, which it decodes
 * and hands to the application as they arrive.  Whatever the bytes, it must stay
 * inside the block, decode only what has fully arrived, hand the application no more
 * than a segment's worth at a time, and end the session (car_failed) on a bad
 * segment instead of reading on.
 *
 * The input is the block's bytes (tag first).  Two fixed bytes before it pick how many
 * of its pieces have arrived and whether the block is complete.  It is delivered in
 * two steps, as a block is: the pieces that came, then the whole block.
 */
#include "../../datalink_arq/carousel.c"

#include <stdlib.h>

static size_t g_delivered;

static void deliver_cb(void *ctx, const uint8_t *buf, size_t len)
{
    (void)ctx; (void)buf;
    g_delivered += len;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static car_t car;
    if (size < 3)
        return 0;
    uint8_t arrived_pct = data[0], flags = data[1];
    data += 2; size -= 2;

    car_io_t io;
    memset(&io, 0, sizeof io);
    io.deliver = deliver_cb;
    car_init(&car, &io, 4, 4);
    car.comp_ds = car_comp_open();
    car.comp_app = malloc(CAR_COMP_READ_MAX);
    if (!car.comp_ds || !car.comp_app) {
        car_comp_free(car.comp_ds); car.comp_ds = NULL;
        free(car.comp_app); car.comp_app = NULL;
        return 0;
    }
    car.comp = true;
    g_delivered = 0;

    int P = piece_of(&car);
    size_t maxlen = (size_t)CAR_MAX_K * P - BLOCK_CHECK;       /* a block's bytes, without its check */
    if (size > maxlen)
        size = maxlen;

    car_rblock_t *r = &car.rb[car.rbase % CAR_WIN];
    memset(r, 0, sizeof *r);
    r->known = true;
    r->id = car.rbase;
    r->len = (int)size + BLOCK_CHECK;
    r->K = (r->len + P - 1) / P;
    for (size_t o = 0; o < size; o++)
        r->piece[o / P][o % P] = data[o];
    int arrived = (int)((unsigned)r->K * arrived_pct / 255u);   /* 0..K data pieces, in order */
    for (int i = 0; i < arrived && i < r->K; i++)
        r->got[i] = true;

    deliver_in_order(&car);                                      /* the pieces that came */
    {
        car_rblock_t *rr = &car.rb[car.rbase % CAR_WIN];
        if (rr->known && rr->delivered > rr->len)               /* its segment parser ran past the block */
            __builtin_trap();
    }
    if (flags & 1) {                                             /* then the rest, repaired */
        car_rblock_t *rr = &car.rb[car.rbase % CAR_WIN];
        if (rr->known) {
            for (int i = 0; i < rr->K; i++)
                rr->got[i] = true;
            rr->done = true;
            deliver_in_order(&car);
        }
    }
    /* a segment is at least 3 bytes (its length and one coded byte) and the decoder is
     * handed at most CAR_COMP_READ_MAX bytes of output per segment: more than that
     * delivered means it read outside the block or decoded past its buffer */
    if (g_delivered > (size / 3 + 1) * (size_t)CAR_COMP_READ_MAX)
        __builtin_trap();

    car_comp_free(car.comp_ds);
    car.comp_ds = NULL;
    free(car.comp_app);
    car.comp_app = NULL;
    car.comp = false;
    return 0;
}
