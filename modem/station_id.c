/* Mercury station ID frame: build and parse (station_id.h, #754).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "station_id.h"
#include "framer.h"

#define STATION_ID_HEADER ((uint8_t)((PACKET_TYPE_STATION << PACKET_TYPE_SHIFT) | STATION_ID_LAYOUT))

/* The wire alphabet: upper-case letters, digits, '-' (SSID) and '/'
 * (portable prefix or suffix). */
static bool in_alphabet(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '/';
}

int station_id_build(uint8_t out[STATION_ID_LEN], const char *call)
{
    char up[STATION_ID_CALL_MAX];
    size_t n = 0;

    if (!out || !call || !call[0])
        return -1;
    for (; call[n]; n++)
    {
        if (n >= STATION_ID_CALL_MAX)
            return -1;
        char c = call[n];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - ('a' - 'A'));
        if (!in_alphabet(c))
            return -1;
        up[n] = c;
    }

    memset(out, 0, STATION_ID_LEN);
    out[0] = STATION_ID_HEADER;
    memcpy(out + 1, up, n);
    return STATION_ID_LEN;
}

int station_id_parse(const uint8_t *buf, size_t len,
                     char call[STATION_ID_CALL_MAX + 1])
{
    size_t n = 0;

    if (!buf || !call || len < STATION_ID_LEN || buf[0] != STATION_ID_HEADER)
        return -1;
    const uint8_t *p = buf + 1;
    while (n < STATION_ID_CALL_MAX && p[n] != 0)
    {
        if (!in_alphabet((char)p[n]))
            return -1;
        n++;
    }
    if (n == 0)
        return -1;
    for (size_t i = n; i < STATION_ID_CALL_MAX; i++)
        if (p[i] != 0)
            return -1;   /* only NULs after the callsign */

    memcpy(call, p, n);
    call[n] = '\0';
    return 0;
}

void station_id_format(const char *call, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    snprintf(out, out_size, "CALL=%s", call ? call : "");
}

/* --- The switch ----------------------------------------------------------- */

static const char *const mode_names[] = {
    [STATION_ID_DISABLED]  = "disabled",
    [STATION_ID_ALLOW]     = "allow",
    [STATION_ID_ALWAYS_ON] = "always_on",
};

int station_id_mode_from_name(const char *name, station_id_mode_t *out)
{
    if (!name || !out)
        return -1;
    for (int m = 0; m < (int)(sizeof(mode_names) / sizeof(mode_names[0])); m++)
        if (!strcasecmp(name, mode_names[m]))
        {
            *out = (station_id_mode_t)m;
            return 0;
        }
    return -1;
}

const char *station_id_mode_name(station_id_mode_t mode)
{
    if ((int)mode < 0 || (int)mode >= (int)(sizeof(mode_names) / sizeof(mode_names[0])))
        return "?";
    return mode_names[mode];
}

bool station_id_mode_on(station_id_mode_t mode, bool host_cwid_on)
{
    return mode == STATION_ID_ALWAYS_ON || (mode == STATION_ID_ALLOW && host_cwid_on);
}

/* --- The schedule --------------------------------------------------------- */

void station_id_sched_init(station_id_sched_t *s)
{
    memset(s, 0, sizeof(*s));
}

void station_id_owe_end(station_id_sched_t *s, bool callee, uint64_t now_ms)
{
    s->owed = STATION_ID_OWED_END;
    s->callee = callee;
    s->owed_since_ms = now_ms;
}

bool station_id_owe_call(station_id_sched_t *s, uint64_t now_ms)
{
    if (!station_id_clear(s))
        return false;
    s->owed = STATION_ID_OWED_CALL;
    s->callee = false;
    s->owed_since_ms = now_ms;
    return true;
}

void station_id_unowe(station_id_sched_t *s, station_id_owed_t which)
{
    if (s->owed == which)
        s->owed = STATION_ID_OWED_NONE;
}

void station_id_aired(station_id_sched_t *s)
{
    s->on_air = false;
}

static uint64_t later(uint64_t a, uint64_t b) { return a > b ? a : b; }

/* The time from `from` to `now`, none if `from` is later.  The ARQ's loop
 * takes `now` before it dispatches, and the ID can be owed in that dispatch
 * with a newer clock: a plain now - from would wrap there and drop the ID
 * at once (#754 review). */
static uint64_t since(uint64_t now, uint64_t from) { return now > from ? now - from : 0; }

station_id_step_t station_id_step(station_id_sched_t *s, uint64_t now_ms,
                                  bool idle, bool sensed)
{
    if (sensed)
        s->heard_ms = now_ms;
    /* The end of a session's ARQ counts as the end of a keydown: the quiet
     * and the waits run from there (IdIdle: TdEnds, TailEnds, AnsEnds). */
    if (idle && !s->idle)
        s->idle_since_ms = now_ms;
    s->idle = idle;
    if (s->owed == STATION_ID_OWED_NONE || s->on_air || !idle)
        return STATION_ID_WAIT;

    uint64_t quiet_from = later(s->heard_ms, s->idle_since_ms);
    uint64_t wait_ms = s->owed == STATION_ID_OWED_END
                     ? (s->callee ? STATION_ID_CALLEE_WAIT_MS : STATION_ID_CALLER_WAIT_MS)
                     : 0;
    if (!sensed && since(now_ms, quiet_from) >= STATION_ID_QUIET_MS &&
        since(now_ms, s->idle_since_ms) >= wait_ms)
    {
        s->owed = STATION_ID_OWED_NONE;
        s->on_air = true;
        return STATION_ID_KEY;
    }
    /* The drop time runs while the station is idle with the ID owed. */
    uint64_t drop_ms = s->owed == STATION_ID_OWED_END ? STATION_ID_END_DROP_MS
                                                      : STATION_ID_CALL_DROP_MS;
    if (since(now_ms, later(s->idle_since_ms, s->owed_since_ms)) >= drop_ms)
    {
        s->owed = STATION_ID_OWED_NONE;
        return STATION_ID_DROP;
    }
    return STATION_ID_WAIT;
}
