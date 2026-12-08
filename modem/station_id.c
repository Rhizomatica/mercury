/* Mercury station ID frame: build and parse (station_id.h, #754).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <string.h>

#include "station_id.h"
#include "framer.h"

#define STATION_ID_HEADER ((uint8_t)((PACKET_TYPE_STATION << PACKET_TYPE_SHIFT) | STATION_ID_LAYOUT))

/* datalink_arq/arith.c (no header of its own; arq_protocol.c declares them
 * the same way).  arithmetic_encode() writes up to 4096 bytes. */
extern void init_model(void);
extern int  arithmetic_encode(const char *msg, uint8_t *output);
extern int  arithmetic_decode(uint8_t *input, int max_len, char *output, int max_output);

#define ARITH_BUF 4096

/* Upper-case `call` into out; -1 if empty, too long, or outside the coder's
 * alphabet (checked here: arithmetic_encode() prints to stderr on a bad
 * character, and a host's typo should not). */
static int normalise(const char *call, char out[STATION_ID_CALL_MAX + 1])
{
    size_t n = 0;
    if (!call || !call[0])
        return -1;
    for (; call[n]; n++)
    {
        if (n >= STATION_ID_CALL_MAX)
            return -1;
        char c = call[n];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - ('a' - 'A'));
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'))
            return -1;
        out[n] = c;
    }
    out[n] = '\0';
    return 0;
}

int station_id_build(uint8_t out[STATION_ID_LEN], const char *call)
{
    char up[STATION_ID_CALL_MAX + 1];
    uint8_t tmp[ARITH_BUF];

    if (!out || normalise(call, up) != 0)
        return -1;
    init_model();
    int enc = arithmetic_encode(up, tmp);
    if (enc <= 0 || enc > STATION_ID_ENC_MAX)
        return -1;   /* a truncated code decodes to another callsign */

    memset(out, 0, STATION_ID_LEN);
    out[0] = STATION_ID_HEADER;
    memcpy(out + 1, tmp, (size_t)enc);
    return STATION_ID_LEN;
}

int station_id_parse(const uint8_t *buf, size_t len,
                     char call[STATION_ID_CALL_MAX + 1])
{
    uint8_t payload[STATION_ID_ENC_MAX];
    char dec[STATION_ID_CALL_MAX + 2];   /* one more: a longer decode is refused */
    uint8_t again[STATION_ID_LEN];

    if (!buf || !call || len < STATION_ID_LEN || buf[0] != STATION_ID_HEADER)
        return -1;
    memcpy(payload, buf + 1, sizeof(payload));
    init_model();
    if (arithmetic_decode(payload, (int)sizeof(payload), dec, (int)sizeof(dec)) < 0)
        return -1;
    /* Canonical form only: the decoder reads any bytes as some string, so
     * the frame must be the one this callsign builds, padding included. */
    if (station_id_build(again, dec) != STATION_ID_LEN ||
        memcmp(again, buf, STATION_ID_LEN) != 0)
        return -1;
    memcpy(call, dec, strlen(dec) + 1);
    return 0;
}

void station_id_format(const char *call, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    snprintf(out, out_size, "CALL=%s", call ? call : "");
}
