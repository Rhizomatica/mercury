/* Mercury station ID frame
 *
 * A station message (packet type 0x07, layout 3) that names the station
 * keying it, so a session's stations can identify during and after it
 * (#754, datalink_arq/STATION-ID-PLAN.md).  One 14-byte frame on the control
 * mode, never encrypted, that every running Mercury decodes like any station
 * message.
 *
 * Wire layout:
 *
 *   offset size field
 *     0     1   header 0xE3 (PACKET_TYPE_STATION << 5 | STATION_ID_LAYOUT)
 *     1    13   the callsign, 7-bit ASCII (A-Z 0-9 '-' '/'), NUL-padded
 *
 * ASCII, not the CQ frame's arithmetic code nor the gateway beacon's base 40:
 * a US station identifies a data emission "by a RTTY emission using a
 * specified digital code" (47 CFR 97.119(b)(3)), and ASCII is one of those
 * (97.309(a)); a 38-symbol arithmetic code is not.  Not a CQ frame: a CQ
 * invites a call.
 *
 * Only this half for now: build, parse, format.  Nothing sends the frame yet.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_STATION_ID_H
#define MERCURY_STATION_ID_H

#include <stddef.h>
#include <stdint.h>

#define STATION_ID_LAYOUT    3
#define STATION_ID_LEN       14
#define STATION_ID_CALL_MAX  (STATION_ID_LEN - 1)   /* 13 ASCII characters */

/* Build the 14-byte frame for `call` (lower case is sent upper case; A-Z
 * 0-9 '-' '/').  Returns STATION_ID_LEN, or -1 for a callsign that is empty,
 * longer than STATION_ID_CALL_MAX, or has a character outside the alphabet.
 * CALLSIGN_MAX_SIZE allows 15 characters: a 14- or 15-character MYCALL can't
 * be sent as an ID, and is to be refused when the ID is switched on. */
int station_id_build(uint8_t out[STATION_ID_LEN], const char *call);

/* Parse a frame of at least STATION_ID_LEN bytes into `call`.  0 on
 * success; -1 if it is not a layout-3 station message, or its payload is not
 * 1-13 characters of the alphabet (upper case) followed only by NULs, so a
 * corrupt or foreign frame never names a station. */
int station_id_parse(const uint8_t *buf, size_t len,
                     char call[STATION_ID_CALL_MAX + 1]);

/* "CALL=VP2V/W1ABC-15", for MONITOR lines and the log. */
void station_id_format(const char *call, char *out, size_t out_size);

#endif /* MERCURY_STATION_ID_H */
