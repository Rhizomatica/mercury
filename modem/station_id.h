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
 * Below the frame: when a station with no session keys it (step 2 of the
 * plan), as a pure schedule that datalink_arq/arq.c drives, and the switch
 * ([arq] station_id and the host's CWID).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MERCURY_STATION_ID_H
#define MERCURY_STATION_ID_H

#include <stdbool.h>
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

/* --- The switch ([arq] station_id, STATION-ID-PLAN.md) ------------------ */

typedef enum {
    STATION_ID_DISABLED = 0,   /* never; the host's CWID ON changes nothing  */
    STATION_ID_ALLOW,          /* the host decides: on after CWID ON, off
                                * after CWID OFF, off until it says (default) */
    STATION_ID_ALWAYS_ON,      /* always, whatever the host says             */
} station_id_mode_t;

#define STATION_ID_MODE_DEFAULT STATION_ID_ALLOW

/* "disabled", "allow", "always_on" (case ignored).  0, or -1 for anything
 * else. */
int station_id_mode_from_name(const char *name, station_id_mode_t *out);
const char *station_id_mode_name(station_id_mode_t mode);
/* Whether the ID is on, from the setting and the host's last CWID. */
bool station_id_mode_on(station_id_mode_t mode, bool host_cwid_on);

/* --- When it is keyed: only from a station with no session ---------------
 *
 * One ID is owed before a call of ours (the host's CONNECT is held until it
 * is out or dropped), and one when a session that reached CONNECTED has
 * ended, whatever ended it.  It is keyed once the station has had no session
 * for the wait, and nothing has been sensed on the channel for
 * STATION_ID_QUIET_MS; never over a signal.  Still owed after the drop time,
 * it is dropped.  specs/teardown/IdIdle.tla is the rule, EndId.tla the two
 * waits.
 *
 * The 5 s of quiet is ARQ_CALL_DECODE_WAIT_MS (arq_protocol.h): a CALL on the
 * MFSK floor decodes up to 4.5 s after its end, and an ID keyed sooner would
 * be on the air as that session begins.  arq.c checks the two agree. */
#define STATION_ID_QUIET_MS        5000
#define STATION_ID_CALLER_WAIT_MS  5000   /* the caller's end ID, after the ARQ  */
#define STATION_ID_CALLEE_WAIT_MS  8000   /* the callee's, so it follows the
                                           * caller's (7.5 s at least, EndId)   */
#define STATION_ID_CALL_DROP_MS   10000   /* before a call: then the call goes   */
#define STATION_ID_END_DROP_MS    60000   /* after a session: the linger's length */

typedef enum {
    STATION_ID_OWED_NONE = 0,
    STATION_ID_OWED_CALL,      /* before the host's CONNECT                    */
    STATION_ID_OWED_END,       /* after a session                              */
} station_id_owed_t;

typedef struct {
    station_id_owed_t owed;
    bool     callee;           /* OWED_END: this station answered the session */
    bool     on_air;           /* keyed, its end not yet seen                 */
    bool     idle;             /* the station had no session at the last step */
    uint64_t idle_since_ms;    /* ...since then                               */
    uint64_t owed_since_ms;    /* when the ID now owed became owed            */
    uint64_t heard_ms;         /* the last time anything was sensed; 0: never */
} station_id_sched_t;

typedef enum {
    STATION_ID_WAIT = 0,       /* nothing to do now                           */
    STATION_ID_KEY,            /* key it now (on_air is set)                  */
    STATION_ID_DROP,           /* it is dropped (owed is cleared)             */
} station_id_step_t;

void station_id_sched_init(station_id_sched_t *s);
/* A session that reached CONNECTED has ended (the host told).  Its ARQ may
 * still be finishing: the ID waits for that. */
void station_id_owe_end(station_id_sched_t *s, bool callee, uint64_t now_ms);
/* The host's CONNECT is held: an ID before it, unless one is owed or on the
 * air already, which then stands for it.  Returns whether one was added. */
bool station_id_owe_call(station_id_sched_t *s, uint64_t now_ms);
/* The ID owed, if not yet keyed, is not sent: the host hung up before its
 * call (only OWED_CALL), a CALL was answered, LISTEN OFF... */
void station_id_unowe(station_id_sched_t *s, station_id_owed_t which);
/* Its keydown is over (or never happened). */
void station_id_aired(station_id_sched_t *s);
/* Every pass: whether the station has no session (arq_fsm_finished) and
 * whether anything is sensed on the channel now (a decoder on a frame, the
 * busy detector, our own keying). */
station_id_step_t station_id_step(station_id_sched_t *s, uint64_t now_ms,
                                  bool idle, bool sensed);
/* The CONNECT held behind it may go: nothing owed, nothing on the air. */
static inline bool station_id_clear(const station_id_sched_t *s)
{
    return s->owed == STATION_ID_OWED_NONE && !s->on_air;
}

#endif /* MERCURY_STATION_ID_H */
