/* Receive diversity: one frame heard by more than one receiver.  See
 * rx_diversity.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "rx_diversity.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool     used;      /* slot holds a frame                               */
    bool     matched;   /* another branch's copy already paired with it      */
    bool     answered;  /* delivered timed: answerable (rxdiv_admit_ex)      */
    int      branch;
    int      mode;
    size_t   len;
    uint64_t hash;
    uint64_t end_ms;
} rxdiv_entry_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static rxdiv_entry_t   g_hist[RXDIV_HISTORY];
static int             g_next;
static uint32_t        g_default_delay_ms;
/* Per branch: the latest measured delays (signed: an extra receiver can even
 * decode first when the main path's decoder is the one running behind). */
static int32_t         g_delay[RXDIV_MAX_BRANCHES][RXDIV_DELAY_SAMPLES];
static int             g_ndelay[RXDIV_MAX_BRANCHES];
static int             g_delay_pos[RXDIV_MAX_BRANCHES];
static rxdiv_stats_t   g_stats;
/* Per branch: a measurement under the estimate, not yet reported. */
static struct { bool pending; int32_t d, lo; } g_drop[RXDIV_MAX_BRANCHES];
/* Our transmitted payloads (rxdiv_note_tx): a ring. */
static struct { bool used; size_t len; uint64_t hash, at_ms; } g_tx[RXDIV_TX_HISTORY];
static int             g_tx_next;

static uint64_t frame_hash(const uint8_t *b, size_t n, int mode)
{
    uint64_t h = 1469598103934665603ULL;               /* FNV-1a 64 */
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    h ^= (uint64_t)(uint32_t)mode; h *= 1099511628211ULL;
    h ^= (uint64_t)n;              h *= 1099511628211ULL;
    return h;
}

static uint64_t bytes_hash(const uint8_t *b, size_t n)
{
    uint64_t h = 1469598103934665603ULL;               /* FNV-1a 64 */
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

static int cmp_i32(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return (x > y) - (x < y);
}

/* Delay of `branch` behind the main radio, signed; caller holds the lock. */
static int32_t delay_locked(int branch)
{
    if (branch <= 0) return 0;
    int n = g_ndelay[branch];
    if (n == 0) return (int32_t)g_default_delay_ms;
    int32_t v[RXDIV_DELAY_SAMPLES];
    memcpy(v, g_delay[branch], sizeof(int32_t) * (size_t)n);
    qsort(v, (size_t)n, sizeof(int32_t), cmp_i32);
    return v[n / 2];
}

static void record_delay_locked(int branch, int32_t d)
{
    if (branch <= 0 || branch >= RXDIV_MAX_BRANCHES) return;
    int n = g_ndelay[branch];
    if (n >= RXDIV_ANCHOR_MIN_PAIRS)
    {
        int32_t lo = g_delay[branch][0];
        for (int i = 1; i < n; i++)
            if (g_delay[branch][i] < lo) lo = g_delay[branch][i];
        if ((int64_t)d < (int64_t)lo - RXDIV_ANCHOR_MARGIN_MS)
        {
            g_stats.delay_drops[branch]++;
            g_drop[branch].pending = true;
            g_drop[branch].d = d;
            g_drop[branch].lo = lo;
        }
    }
    g_delay[branch][g_delay_pos[branch]] = d;
    g_delay_pos[branch] = (g_delay_pos[branch] + 1) % RXDIV_DELAY_SAMPLES;
    if (g_ndelay[branch] < RXDIV_DELAY_SAMPLES) g_ndelay[branch]++;
}

void rxdiv_reset(uint32_t default_delay_ms)
{
    pthread_mutex_lock(&g_lock);
    memset(g_hist, 0, sizeof(g_hist));
    memset(g_delay, 0, sizeof(g_delay));
    memset(g_ndelay, 0, sizeof(g_ndelay));
    memset(g_delay_pos, 0, sizeof(g_delay_pos));
    memset(&g_stats, 0, sizeof(g_stats));
    memset(g_drop, 0, sizeof(g_drop));
    memset(g_tx, 0, sizeof(g_tx));
    g_tx_next = 0;
    g_next = 0;
    g_default_delay_ms = default_delay_ms;
    pthread_mutex_unlock(&g_lock);
}

bool rxdiv_admit(int branch, const uint8_t *bytes, size_t len, int mode, uint64_t end_ms)
{
    return rxdiv_admit_ex(branch, bytes, len, mode, end_ms, true, NULL, NULL);
}

bool rxdiv_admit_ex(int branch, const uint8_t *bytes, size_t len, int mode, uint64_t end_ms,
                    bool answered, bool *own, bool *again)
{
    if (own) *own = false;
    if (again) *again = false;
    if (branch < 0 || branch >= RXDIV_MAX_BRANCHES || !bytes)
        return true;

    uint64_t h = frame_hash(bytes, len, mode);
    pthread_mutex_lock(&g_lock);

    /* An extra receiver hearing our own transmission: never the peer's. */
    if (branch > 0 && len > 2)
    {
        uint64_t ph = bytes_hash(bytes, len - 2);
        for (int i = 0; i < RXDIV_TX_HISTORY; i++)
            if (g_tx[i].used && g_tx[i].len == len - 2 && g_tx[i].hash == ph &&
                end_ms + RXDIV_TX_MEMORY_MS >= g_tx[i].at_ms &&
                end_ms <= g_tx[i].at_ms + RXDIV_TX_MEMORY_MS)
            {
                g_stats.own[branch]++;
                if (own) *own = true;
                pthread_mutex_unlock(&g_lock);
                return false;
            }
    }

    /* Where this copy would be expected for each earlier one: the difference
     * of the two branches' delays.  Best match: the closest to it. */
    int best = -1;
    int64_t best_err = 0;
    for (int i = 0; i < RXDIV_HISTORY; i++)
    {
        rxdiv_entry_t *e = &g_hist[i];
        if (!e->used || e->matched || e->branch == branch) continue;
        if (e->hash != h || e->mode != mode || e->len != len) continue;
        int64_t gap = (int64_t)end_ms - (int64_t)e->end_ms;
        if (gap > RXDIV_FORGET_MS || gap < -RXDIV_FORGET_MS) continue;
        int64_t expect = (int64_t)delay_locked(branch) - (int64_t)delay_locked(e->branch);
        bool measured = (branch == 0 || g_ndelay[branch] > 0) &&
                        (e->branch == 0 || g_ndelay[e->branch] > 0);
        int64_t tol = measured ? RXDIV_TOL_MEASURED_MS : RXDIV_TOL_DEFAULT_MS;
        int64_t err = gap - expect;
        if (err < 0) err = -err;
        if (err > tol) continue;
        if (best < 0 || err < best_err) { best = i; best_err = err; }
    }

    if (best >= 0)
    {
        rxdiv_entry_t *e = &g_hist[best];
        e->matched = true;
        /* A pair with the main radio measures the extra branch's delay. */
        int64_t gap = (int64_t)end_ms - (int64_t)e->end_ms;
        if (e->branch == 0) record_delay_locked(branch, (int32_t)gap);
        else if (branch == 0) record_delay_locked(e->branch, (int32_t)-gap);
        if (branch == 0 && e->branch > 0)
        {
            if (again) *again = true;
            if (!e->answered)
            {
                /* The extra receiver's copy went up as data only: this one
                 * is the frame's answer. */
                g_stats.again[e->branch]++;
                pthread_mutex_unlock(&g_lock);
                return true;
            }
        }
        g_stats.dropped[branch]++;
        pthread_mutex_unlock(&g_lock);
        return false;
    }

    rxdiv_entry_t *slot = &g_hist[g_next];
    g_next = (g_next + 1) % RXDIV_HISTORY;
    slot->used = true;
    slot->matched = false;
    slot->answered = branch == 0 || answered;
    slot->branch = branch;
    slot->mode = mode;
    slot->len = len;
    slot->hash = h;
    slot->end_ms = end_ms;
    g_stats.delivered[branch]++;
    pthread_mutex_unlock(&g_lock);
    return true;
}

uint32_t rxdiv_branch_delay_ms(int branch)
{
    if (branch <= 0 || branch >= RXDIV_MAX_BRANCHES) return 0;
    pthread_mutex_lock(&g_lock);
    int32_t d = delay_locked(branch);
    pthread_mutex_unlock(&g_lock);
    return d > 0 ? (uint32_t)d : 0;
}

int32_t rxdiv_branch_delay_signed_ms(int branch)
{
    if (branch <= 0 || branch >= RXDIV_MAX_BRANCHES) return 0;
    pthread_mutex_lock(&g_lock);
    int32_t d = delay_locked(branch);
    pthread_mutex_unlock(&g_lock);
    return d;
}

int rxdiv_branch_delay_range(int branch, int32_t *lo, int32_t *hi)
{
    int32_t l = 0, h = 0;
    int n = 0;
    if (branch > 0 && branch < RXDIV_MAX_BRANCHES)
    {
        pthread_mutex_lock(&g_lock);
        n = g_ndelay[branch];
        for (int i = 0; i < n; i++)
        {
            int32_t d = g_delay[branch][i];
            if (i == 0 || d < l) l = d;
            if (i == 0 || d > h) h = d;
        }
        pthread_mutex_unlock(&g_lock);
    }
    if (lo) *lo = l;
    if (hi) *hi = h;
    return n;
}

bool rxdiv_take_delay_drop(int branch, int32_t *d, int32_t *lo)
{
    if (branch <= 0 || branch >= RXDIV_MAX_BRANCHES) return false;
    pthread_mutex_lock(&g_lock);
    bool p = g_drop[branch].pending;
    int32_t dd = g_drop[branch].d, ll = g_drop[branch].lo;
    g_drop[branch].pending = false;
    pthread_mutex_unlock(&g_lock);
    if (p)
    {
        if (d) *d = dd;
        if (lo) *lo = ll;
    }
    return p;
}

void rxdiv_note_tx(const uint8_t *payload, size_t len, uint64_t now_ms)
{
    if (!payload || !len) return;
    uint64_t h = bytes_hash(payload, len);
    pthread_mutex_lock(&g_lock);
    g_tx[g_tx_next].used = true;
    g_tx[g_tx_next].len = len;
    g_tx[g_tx_next].hash = h;
    g_tx[g_tx_next].at_ms = now_ms;
    g_tx_next = (g_tx_next + 1) % RXDIV_TX_HISTORY;
    pthread_mutex_unlock(&g_lock);
}

bool rxdiv_branch_delay_measured(int branch)
{
    if (branch <= 0 || branch >= RXDIV_MAX_BRANCHES) return false;
    pthread_mutex_lock(&g_lock);
    bool m = g_ndelay[branch] > 0;
    pthread_mutex_unlock(&g_lock);
    return m;
}

void rxdiv_get_stats(rxdiv_stats_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_lock);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}
