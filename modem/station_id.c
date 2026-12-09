/* Mercury station ID frame: build and parse (station_id.h, #754).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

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
