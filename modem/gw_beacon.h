/* Mercury gateway beacon
 *
 * An opt-in station message (packet type 0x07, layout 2) that a gateway sends
 * by itself every [beacon] interval_s while it listens for calls: its
 * callsign, the dial frequency it listens on, its 4-character grid and its
 * bandwidth, in one 14-byte DATAC16 frame that every running Mercury decodes.
 * Discussion #553.
 *
 * Wire layout (all integers little-endian):
 *
 *   offset size field
 *     0     1   header 0xE2 (PACKET_TYPE_STATION << 5 | GW_BEACON_LAYOUT)
 *     1     6   callsign, base 40, as the HERMES position beacon packs it
 *               (hermes-radio-daemon docs/BEACON-FORMAT.md §5): up to 9
 *               characters, 0-9 A-Z - / .
 *     7     4   dial frequency in Hz, 0 = unknown
 *    11     2   grid: ((F1*18 + F2)*10 + D1)*10 + D2, plus 1; 0 = none
 *    13     1   bits 0-1 bandwidth (1 = 500, 2 = 2300, 3 = 2750 Hz, 0 =
 *               unknown); bits 2-7 the services offered (GW_BEACON_SVC_*),
 *               any number of them, all zero = not said
 *
 * The build/parse half is pure, for unit tests; the scheduler keeps its
 * state here and is driven by the modem's TX thread (gw_beacon_due).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_GW_BEACON_H
#define MERCURY_GW_BEACON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GW_BEACON_LAYOUT      2
#define GW_BEACON_LEN         14
#define GW_BEACON_CALL_MAX    9      /* base-40 callsign, 48 bits */

#define GW_BEACON_INTERVAL_DEFAULT_S 900
#define GW_BEACON_INTERVAL_MIN_S     300     /* a floor the operator can't lower */
#define GW_BEACON_INTERVAL_MAX_S     14400
/* One beacon per station: after a host's station frame (radiod's position
 * beacon, layouts 0/1) the gateway beacon holds this long, so it never runs
 * alongside a host that beacons, whatever the two intervals. */
#define GW_BEACON_HOST_HOLD_S        (2 * GW_BEACON_INTERVAL_MAX_S)

/* Services, bits 2-7 of byte 13 (discussion #553). */
#define GW_BEACON_SVC_RMS     (1u << 2)   /* Winlink RMS gateway       */
#define GW_BEACON_SVC_P2P     (1u << 3)   /* Winlink peer to peer      */
#define GW_BEACON_SVC_BBS     (1u << 4)   /* BBS (BPQ32, LinBPQ, ...)  */
#define GW_BEACON_SVC_HERMES  (1u << 5)   /* HERMES / UUCP             */
#define GW_BEACON_SVC_CHAT    (1u << 6)   /* keyboard chat             */
#define GW_BEACON_SVC_OTHER   (1u << 7)   /* something else            */
#define GW_BEACON_SVC_MASK    0xFCu

typedef struct {
    char     call[GW_BEACON_CALL_MAX + 1];
    uint32_t frequency_hz;   /* 0 = unknown */
    char     grid[7];        /* 4 characters (6 accepted, the first 4 sent),
                              * "" = none */
    int      bw_hz;          /* 500, 2300, 2750; 0 = unknown */
    uint8_t  services;       /* GW_BEACON_SVC_* bits; 0 = not said */
} gw_beacon_t;

/* Build the 14-byte frame.  Returns GW_BEACON_LEN, or -1 for a callsign that
 * does not fit (empty, over 9 characters, a character outside the alphabet)
 * or a malformed grid.  A grid of 6 characters is sent as its first 4. */
int gw_beacon_build(uint8_t out[GW_BEACON_LEN], const gw_beacon_t *b);

/* Parse a frame of at least GW_BEACON_LEN bytes.  0 on success, -1 if it is
 * not a layout-2 station message or a field is out of range. */
int gw_beacon_parse(const uint8_t *buf, size_t len, gw_beacon_t *out);

/* "CALL=K6ORJ FREQ=7102500 GRID=CM87 BW=2300 SVC=RMS,P2P" (FREQ/GRID/BW/SVC
 * omitted when unknown), for MONITOR lines and the log. */
void gw_beacon_format(const gw_beacon_t *b, char *out, size_t out_size);

/* Parse a comma- or space-separated list of service names (rms, p2p, bbs,
 * hermes, chat, other; case ignored) into GW_BEACON_SVC_* bits.  "" is 0.
 * Returns 0, or -1 at the first unknown name (*mask is then left unset). */
int gw_beacon_services_parse(const char *list, uint8_t *mask);

/* The names of the bits set, "RMS,P2P" style; "" for none. */
void gw_beacon_services_format(uint8_t mask, char *out, size_t out_size);

/* True for a Maidenhead locator of 4 or 6 characters (AA00 or AA00aa). */
bool gw_beacon_grid_valid(const char *grid);

/* ---- schedule ---------------------------------------------------------- */

/* Set from [beacon] at start.  interval_s is clamped to
 * GW_BEACON_INTERVAL_MIN_S..MAX_S; frequency_hz 0 reads the radio;
 * services is GW_BEACON_SVC_* bits. */
void gw_beacon_configure(bool enabled, int interval_s, const char *grid,
                         uint32_t frequency_hz, uint8_t services);
bool gw_beacon_enabled(void);
void gw_beacon_get_config(int *interval_s, char grid[5], uint32_t *frequency_hz,
                          uint8_t *services);

/* Called by the TX thread on each pass.  `idle` is true when Mercury listens
 * for calls with no session, carousel or station message under way.  Returns
 * true once per interval, when a beacon is due and `idle`; a due beacon that
 * finds Mercury busy is retried 30-90 s later, never queued behind the
 * session.  The first is due 30-150 s after the beacon is enabled, and each
 * later one interval_s +/- 10 % after the one before, so that gateways
 * started together drift apart; the gap never goes below
 * GW_BEACON_INTERVAL_MIN_S.  While a host's station frames hold it
 * (gw_beacon_host_sent), it is never due; it resumes 30-150 s after the
 * hold ends. */
bool gw_beacon_due(uint64_t now_ms, bool idle);

/* Does sending this station frame (its header byte) hold the gateway beacon?
 * True for a host's beacons; false for Mercury's own layouts, the gateway
 * beacon (2) and the station ID (3, #754): a station ID after each session
 * must not silence the beacon for GW_BEACON_HOST_HOLD_S. */
bool gw_beacon_frame_holds(uint8_t header);

/* A host's station frame (gw_beacon_frame_holds) just went on the air: hold
 * the gateway beacon for GW_BEACON_HOST_HOLD_S from now_ms.
 * Returns true when this starts a hold (none was running), for a log line. */
bool gw_beacon_host_sent(uint64_t now_ms);

/* Tests only: restart the schedule and seed its randomness. */
void gw_beacon_reset(uint32_t seed);

#endif /* MERCURY_GW_BEACON_H */
