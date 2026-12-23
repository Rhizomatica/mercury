/* The frame a decoder is locked onto: when it began, pass by pass of the RX loop.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RX_INFLIGHT_H_
#define RX_INFLIGHT_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

/* Clock of the main radio's control and payload decoders, in 8 kHz
 * samples. Their workers can be at different points in the same stream.
 * Only the dispatcher changes cursor and blocked_through. */
typedef struct {
    int64_t cursor, blocked_through;
    _Atomic int64_t head;
    _Atomic int64_t psk3_end;
} rx_pair_t;

/* A flush separates the old and new streams by more than the overlap
 * window, even if a decoder is still finishing an old frame. */
static inline void rx_pair_flush(rx_pair_t *p)
{
    atomic_store(&p->head, 0);
    p->cursor += 8000;
}

/* Publish only after writing both rings. A zero or changing head makes
 * the snapshot unusable; the workers never wait for the dispatcher. */
static inline void rx_pair_begin(rx_pair_t *p, int samples)
{
    atomic_store(&p->head, 0);
    p->cursor += samples;
}

static inline void rx_pair_publish(rx_pair_t *p, int dropped_capacity, bool flushing)
{
    if (dropped_capacity)
        p->blocked_through = p->cursor + dropped_capacity;
    /* At exactly one ring after a drop a worker may still be holding
     * the last old chunk. One further successful write proves it has
     * read newer audio. */
    if (!flushing && p->cursor > p->blocked_through)
        atomic_store(&p->head, p->cursor);
}

static inline int64_t rx_pair_chunk_end(const rx_pair_t *p, int64_t before, int queued)
{
    return before && before == atomic_load(&p->head) ? before - queued : 0;
}

/* How long a lock outlives its decoder's last report.  A worker that stops
 * (rebound, flushed, stalled) says nothing more, and its lock must not stay
 * "in flight" for good.  The same bound as ARQ_ARRIVAL_STALE_MS. */
#define RX_INFLIGHT_STALE_MS 750

/* When the frame a decoder is locked onto began, after one pass of the RX loop;
 * 0 when there is none.
 *
 * The loop passes every 20 ms, and an MFSK decoder reports every 40 ms (80 ms
 * at 500 Hz).  A pass with no report is no news: read as "no lock", it reset
 * the start on every other pass, and every LISTEN OFF logged "0.0 s into" a
 * frame (774 of 774 lines, K7EK and KG9NI, 19-20 Nov 2026). */
static inline uint64_t rx_inflight_next(uint64_t since, uint64_t heard, bool reported,
                                        bool sync, bool decoded, uint64_t now)
{
    if (!reported)
        return since && now - heard >= RX_INFLIGHT_STALE_MS ? 0 : since;
    if (sync && !decoded)
        return since ? since : now;
    return 0;
}

#endif
