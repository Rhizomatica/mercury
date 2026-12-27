/* Mercury gateway beacon: frame layout and schedule (see gw_beacon.h).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <time.h>

#include "gw_beacon.h"
#include "framer.h"
#include "station_id.h"   /* STATION_ID_LAYOUT */

#define GW_BEACON_HEADER ((uint8_t)((PACKET_TYPE_STATION << PACKET_TYPE_SHIFT) | GW_BEACON_LAYOUT))

/* ---- callsign, base 40 (BEACON-FORMAT.md §5) ---- */

static int b40_index(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return 1 + (c - 'A');
    if (c >= '0' && c <= '9') return 27 + (c - '0');
    if (c == '-') return 37;
    if (c == '/') return 38;
    if (c == '.') return 39;
    return -1;                  /* a space, too: a callsign has none */
}

static const char b40_alphabet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";

static int call_pack(const char *call, uint64_t *out)
{
    size_t n = strlen(call);
    if (n == 0 || n > GW_BEACON_CALL_MAX)
        return -1;
    uint64_t v = 0;
    for (size_t i = n; i-- > 0;)
    {
        int idx = b40_index(call[i]);
        if (idx < 0)
            return -1;
        v = v * 40 + (uint64_t)idx;
    }
    *out = v;
    return 0;
}

static int call_unpack(uint64_t v, char out[GW_BEACON_CALL_MAX + 1])
{
    uint64_t limit = 1;
    for (int i = 0; i < GW_BEACON_CALL_MAX; i++) limit *= 40;
    if (v == 0 || v >= limit)
        return -1;
    int n = 0;
    while (v > 0)
    {
        int idx = (int)(v % 40);
        v /= 40;
        if (idx == 0)           /* a space before the last character */
            return -1;
        out[n++] = b40_alphabet[idx];
    }
    out[n] = '\0';
    return 0;
}

/* ---- grid ---- */

bool gw_beacon_grid_valid(const char *g)
{
    if (!g) return false;
    size_t n = strlen(g);
    if (n != 4 && n != 6) return false;
    for (int i = 0; i < 2; i++)
    {
        char c = g[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c < 'A' || c > 'R') return false;
    }
    if (g[2] < '0' || g[2] > '9' || g[3] < '0' || g[3] > '9') return false;
    if (n == 6)
        for (int i = 4; i < 6; i++)
        {
            char c = g[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c < 'a' || c > 'x') return false;
        }
    return true;
}

static uint16_t grid_pack(const char *g)
{
    int f1 = (g[0] | 0x20) - 'a', f2 = (g[1] | 0x20) - 'a';
    return (uint16_t)(((f1 * 18 + f2) * 10 + (g[2] - '0')) * 10 + (g[3] - '0') + 1);
}

static int grid_unpack(uint16_t v, char out[5])
{
    if (v == 0) { out[0] = '\0'; return 0; }
    v--;
    if (v >= 18 * 18 * 100) return -1;
    out[3] = (char)('0' + v % 10); v /= 10;
    out[2] = (char)('0' + v % 10); v /= 10;
    out[1] = (char)('A' + v % 18); v /= 18;
    out[0] = (char)('A' + v);
    out[4] = '\0';
    return 0;
}

/* ---- bandwidth ---- */

static uint8_t bw_token(int hz)
{
    switch (hz) { case 500: return 1; case 2300: return 2; case 2750: return 3; default: return 0; }
}

static int bw_hz(uint8_t token)
{
    static const int hz[4] = { 0, 500, 2300, 2750 };
    return hz[token & 3];
}

/* ---- services ---- */

static const struct { const char *name; uint8_t code; } svc_names[] = {
    { "HERMES", GW_BEACON_SVC_HERMES },
    { "UUCP",   GW_BEACON_SVC_UUCP   },
    { "NNCP",   GW_BEACON_SVC_NNCP   },
    { "CHAT",   GW_BEACON_SVC_CHAT   },
    { "RMS",    GW_BEACON_SVC_RMS    },
    { "P2P",    GW_BEACON_SVC_P2P    },
    { "BBS",    GW_BEACON_SVC_BBS    },
    { "OTHER",  GW_BEACON_SVC_OTHER  },
    { "DTN",    GW_BEACON_SVC_DTN    },
};
#define SVC_N ((int)(sizeof(svc_names) / sizeof(svc_names[0])))
#define SVC_SHIFT 2

const char *gw_beacon_service_name(uint8_t code)
{
    for (int i = 0; i < SVC_N; i++)
        if (svc_names[i].code == code)
            return svc_names[i].name;
    return NULL;
}

int gw_beacon_services_parse(const char *list, uint64_t *set)
{
    if (!list || !set)
        return -1;
    uint64_t m = 0;
    const char *p = list;
    while (*p)
    {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        size_t n = 0;
        while (p[n] && p[n] != ',' && !isspace((unsigned char)p[n])) n++;
        int i;
        for (i = 0; i < SVC_N; i++)
            if (strlen(svc_names[i].name) == n && strncasecmp(p, svc_names[i].name, n) == 0)
                break;
        if (i == SVC_N)
            return -1;
        m |= GW_BEACON_SVC_BIT(svc_names[i].code);
        p += n;
    }
    *set = m;
    return 0;
}

void gw_beacon_services_format(uint64_t set, char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    out[0] = '\0';
    size_t n = 0;
    for (unsigned c = 1; c <= GW_BEACON_SVC_MAX; c++)
        if (set & GW_BEACON_SVC_BIT(c))
        {
            const char *name = gw_beacon_service_name((uint8_t)c);
            char num[4];
            if (!name) { snprintf(num, sizeof(num), "%u", c); name = num; }
            int w = snprintf(out + n, out_size - n, "%s%s", n ? "," : "", name);
            if (w < 0 || (size_t)w >= out_size - n) return;
            n += (size_t)w;
        }
}

/* ---- frame ---- */

int gw_beacon_build(uint8_t out[GW_BEACON_LEN], const gw_beacon_t *b)
{
    uint64_t call;
    if (!out || !b || call_pack(b->call, &call) != 0)
        return -1;
    uint16_t grid = 0;
    if (b->grid[0])
    {
        if (!gw_beacon_grid_valid(b->grid))
            return -1;
        grid = grid_pack(b->grid);
    }

    memset(out, 0, GW_BEACON_LEN);
    out[0] = GW_BEACON_HEADER;
    for (int i = 0; i < 6; i++) out[1 + i] = (uint8_t)(call >> (8 * i));
    for (int i = 0; i < 4; i++) out[7 + i] = (uint8_t)(b->frequency_hz >> (8 * i));
    out[11] = (uint8_t)grid;
    out[12] = (uint8_t)(grid >> 8);
    out[13] = (uint8_t)(bw_token(b->bw_hz) | ((b->service & GW_BEACON_SVC_MAX) << SVC_SHIFT));
    return GW_BEACON_LEN;
}

int gw_beacon_parse(const uint8_t *buf, size_t len, gw_beacon_t *out)
{
    if (!buf || !out || len < GW_BEACON_LEN || buf[0] != GW_BEACON_HEADER)
        return -1;
    uint64_t call = 0;
    for (int i = 5; i >= 0; i--) call = (call << 8) | buf[1 + i];
    if (call_unpack(call, out->call) != 0)
        return -1;
    out->frequency_hz = (uint32_t)buf[7] | ((uint32_t)buf[8] << 8) |
                        ((uint32_t)buf[9] << 16) | ((uint32_t)buf[10] << 24);
    if (grid_unpack((uint16_t)(buf[11] | (buf[12] << 8)), out->grid) != 0)
        return -1;
    out->bw_hz = bw_hz(buf[13]);
    out->service = (uint8_t)(buf[13] >> SVC_SHIFT);
    return 0;
}

void gw_beacon_format(const gw_beacon_t *b, char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    int n = snprintf(out, out_size, "CALL=%s", b->call);
    if (n > 0 && (size_t)n < out_size && b->frequency_hz)
        n += snprintf(out + n, out_size - (size_t)n, " FREQ=%u", (unsigned)b->frequency_hz);
    if (n > 0 && (size_t)n < out_size && b->grid[0])
        n += snprintf(out + n, out_size - (size_t)n, " GRID=%s", b->grid);
    if (n > 0 && (size_t)n < out_size && b->bw_hz)
        n += snprintf(out + n, out_size - (size_t)n, " BW=%d", b->bw_hz);
    if (n > 0 && (size_t)n < out_size && b->service)
    {
        /* A code this release doesn't know (a newer sender's): its number */
        const char *name = gw_beacon_service_name(b->service);
        if (name)
            snprintf(out + n, out_size - (size_t)n, " SVC=%s", name);
        else
            snprintf(out + n, out_size - (size_t)n, " SVC=%u", (unsigned)b->service);
    }
}

/* ---- schedule ---- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool     g_enabled;
static int      g_interval_s = GW_BEACON_INTERVAL_DEFAULT_S;
static char     g_grid[5];
static uint32_t g_frequency_hz;
static uint64_t g_services;       /* GW_BEACON_SVC_BIT set */
static uint8_t  g_last_service;   /* the code the last beacon named */
static uint64_t g_next_ms;          /* 0: not scheduled yet */
static uint64_t g_host_until_ms;    /* held until then by a host's beacons; 0: no hold */
static uint32_t g_rng;

static uint32_t rng_next(void)
{
    if (g_rng == 0)
        g_rng = (uint32_t)time(NULL) ^ (uint32_t)(uintptr_t)&g_rng ^ 0x9e3779b9u;
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* lo..hi seconds, as ms */
static uint64_t rand_ms(uint32_t lo_s, uint32_t hi_s)
{
    uint32_t span_ms = (hi_s - lo_s) * 1000u;
    return (uint64_t)lo_s * 1000u + (span_ms ? rng_next() % (span_ms + 1) : 0);
}

void gw_beacon_configure(bool enabled, int interval_s, const char *grid,
                         uint32_t frequency_hz, uint64_t services)
{
    if (interval_s < GW_BEACON_INTERVAL_MIN_S) interval_s = GW_BEACON_INTERVAL_MIN_S;
    if (interval_s > GW_BEACON_INTERVAL_MAX_S) interval_s = GW_BEACON_INTERVAL_MAX_S;
    pthread_mutex_lock(&g_lock);
    g_enabled = enabled;
    g_interval_s = interval_s;
    g_grid[0] = '\0';
    if (grid && gw_beacon_grid_valid(grid))
    {
        for (int i = 0; i < 4; i++)
            g_grid[i] = (char)(i < 2 ? (grid[i] & ~0x20) : grid[i]);
        g_grid[4] = '\0';
    }
    g_frequency_hz = frequency_hz;
    g_services = services & ~GW_BEACON_SVC_BIT(0);   /* codes 1..63 */
    g_last_service = GW_BEACON_SVC_NONE;
    g_next_ms = 0;
    g_host_until_ms = 0;
    pthread_mutex_unlock(&g_lock);
}

bool gw_beacon_enabled(void)
{
    pthread_mutex_lock(&g_lock);
    bool on = g_enabled;
    pthread_mutex_unlock(&g_lock);
    return on;
}

void gw_beacon_get_config(int *interval_s, char grid[5], uint32_t *frequency_hz,
                          uint64_t *services)
{
    pthread_mutex_lock(&g_lock);
    if (interval_s) *interval_s = g_interval_s;
    if (grid) memcpy(grid, g_grid, 5);
    if (frequency_hz) *frequency_hz = g_frequency_hz;
    if (services) *services = g_services;
    pthread_mutex_unlock(&g_lock);
}

uint8_t gw_beacon_next_service(void)
{
    pthread_mutex_lock(&g_lock);
    uint8_t code = GW_BEACON_SVC_NONE;
    for (unsigned i = 1; i <= GW_BEACON_SVC_MAX; i++)
    {
        unsigned c = (g_last_service + i - 1) % GW_BEACON_SVC_MAX + 1;   /* after the last, wrapping */
        if (g_services & GW_BEACON_SVC_BIT(c)) { code = (uint8_t)c; break; }
    }
    pthread_mutex_unlock(&g_lock);
    return code;
}

void gw_beacon_service_sent(uint8_t code)
{
    pthread_mutex_lock(&g_lock);
    g_last_service = code;
    pthread_mutex_unlock(&g_lock);
}

bool gw_beacon_due(uint64_t now_ms, bool idle)
{
    bool due = false;
    pthread_mutex_lock(&g_lock);
    if (g_enabled && g_host_until_ms != 0 && now_ms < g_host_until_ms)
    {
        /* A host beacons for this station: not this one. */
        if (g_next_ms == 0 || g_next_ms < g_host_until_ms)
            g_next_ms = g_host_until_ms + rand_ms(30, 150);
    }
    else if (g_enabled)
    {
        if (g_next_ms == 0)
            g_next_ms = now_ms + rand_ms(30, 150);
        else if (now_ms >= g_next_ms)
        {
            if (idle)
            {
                /* +/- 10 %, but never under the floor: at the floor the
                 * jitter only goes up. */
                uint32_t tenth = (uint32_t)g_interval_s / 10u;
                uint32_t lo = (uint32_t)g_interval_s - tenth;
                if (lo < GW_BEACON_INTERVAL_MIN_S)
                    lo = GW_BEACON_INTERVAL_MIN_S;
                g_next_ms = now_ms + rand_ms(lo, (uint32_t)g_interval_s + tenth);
                due = true;
            }
            else
                g_next_ms = now_ms + rand_ms(30, 90);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return due;
}

bool gw_beacon_frame_holds(uint8_t header)
{
    if (frame_header_packet_type(header) != PACKET_TYPE_STATION)
        return false;
    uint8_t layout = frame_header_extension(header);
    return layout != GW_BEACON_LAYOUT && layout != STATION_ID_LAYOUT;
}

bool gw_beacon_host_sent(uint64_t now_ms)
{
    pthread_mutex_lock(&g_lock);
    bool starts = g_host_until_ms == 0 || now_ms >= g_host_until_ms;
    g_host_until_ms = now_ms + (uint64_t)GW_BEACON_HOST_HOLD_S * 1000u;
    pthread_mutex_unlock(&g_lock);
    return starts;
}

void gw_beacon_reset(uint32_t seed)
{
    pthread_mutex_lock(&g_lock);
    g_next_ms = 0;
    g_host_until_ms = 0;
    g_rng = seed;
    pthread_mutex_unlock(&g_lock);
}
