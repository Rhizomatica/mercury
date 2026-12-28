/* libFuzzer target: the carousel's payload-compression backend (#803).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * car_comp_decode() reads coded bytes that came off the air (inside a segment of a
 * compressed block) and writes decoded bytes into a caller buffer.  Two properties:
 *
 *   A. Any bytes, into a fresh model: it returns a length no larger than the buffer, or
 *      (size_t)-1, and never reads or writes outside them.
 *   B. What the encoder wrote, the decoder gives back, segment after segment through a
 *      model that carries across them (the carousel's order, one model a direction): a
 *      round trip that differs, or an encoder that overran its room, is a bug.
 *
 * The first input byte picks A or B; in B the next bytes pick the first segment's room.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "car_comp.h"

#define APP_MAX 20000        /* the carousel's CAR_COMP_READ_MAX is 18432 */

static uint8_t g_out[APP_MAX];
static uint8_t g_enc[4096];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    uint8_t sel = data[0];
    data++; size--;

    void *dm = car_comp_open();
    if (!dm)
        return 0;

    if (sel & 1) {                                   /* A: arbitrary coded bytes */
        size_t n = car_comp_decode(dm, data, size, g_out, sizeof g_out);
        if (n != (size_t)-1 && n > sizeof g_out)
            __builtin_trap();
        car_comp_free(dm);
        return 0;
    }

    void *em = car_comp_open();                      /* B: a round trip, segment by segment */
    if (!em) {
        car_comp_free(dm);
        return 0;
    }
    size_t room = 12 + (size_t)(data[0] % 200);      /* a segment's coded room */
    data++; size--;
    size_t off = 0;
    for (int seg = 0; seg < 8 && off < size; seg++) {
        size_t used = 0;
        size_t avail = size - off > 0xFFFF ? 0xFFFF : size - off;     /* the API's limit */
        size_t clen = car_comp_encode(em, data + off, avail, g_enc, room, &used);
        if (clen == (size_t)-1 || (clen != 0 && clen > room))
            __builtin_trap();                        /* the encoder overran its room */
        if (clen == 0)
            break;                                   /* not even one byte fits */
        size_t dec = car_comp_decode(dm, g_enc, clen, g_out, sizeof g_out);
        if (dec != used || memcmp(g_out, data + off, used) != 0)
            __builtin_trap();                        /* the round trip differs */
        off += used;
        room = 12 + (room * 7 + seg) % 200;          /* a different room for the next one */
    }
    car_comp_free(em);
    car_comp_free(dm);
    return 0;
}
