# Plan: station ID during and after an ARQ session (#754)

Status: step 1 (the frame) is merged (#759).  Step 2, the ID before a call and
after a session, has its models (`specs/teardown/IdIdle.tla`, `EndId.tla`,
#791) and its code (#800): `datalink_arq/arq.c` ("Station ID"), the schedule in
`modem/station_id.c`, `docs/STATION-ID.md`.  Step 3, the ID during a long session, changes the ARQ and gets
its own plan and model later; what is here about it is a draft.  Unparked
2026-12-09: station ID is legally required for amateur use, and Mercury sends
none.  Reply on the issue:
https://github.com/Rhizomatica/mercury/issues/754#issuecomment-7519412628

## The problem

Today only a CALL or a CQ puts a callsign on the air.  The callee never sends
its own (an ACCEPT carries CRC16s, rounds and DISCONNECT carry the session
id), and `CWID ON` is answered `OK` and does nothing
(`data_interfaces/tcp_interfaces.c`, `docs/TNC.md` "CWID").  US 47 CFR
§97.119(a) asks for the callsign "at the end of each communication, and at
least every 10 minutes during a communication"; ITU RR 25.9 asks for it "at
short intervals".  For data emissions §97.119(b)(3) asks for the ID "by a
RTTY emission using a specified digital code", and §97.309(a) lists those
codes (Baudot, AMTOR, ASCII), plus any publicly documented technique that
uses one of them (CLOVER, G-TOR, PacTOR).  Brazil's current rule is
unconfirmed (Resolução 697/2018 is revoked and had no ID clause).  The host can't fill
the gap: broadcasts and the gateway beacon give way to ARQ, and audio the host
plays itself would land on Mercury's turns.

## Goal

With ID on, each station of a session (1 is step 3, the rest step 2):

1. sends its callsign at least once every `id_interval_s` (default 540 s,
   which leaves margin under 10 minutes), counted from the last time it sent
   its callsign.  The caller's CALL counts.  The callee's ACCEPT does not;
2. sends it once after the session, whatever ended it; the caller also sends
   it once before the call;
3. tells its host each time it sent its ID, and tells it when it hears
   another station's ID.

Nothing changes with ID off, and the protocol is unchanged for a peer that
doesn't know the ID.

## Design

### The ID frame: a station message, layout 3

Reuse `PACKET_TYPE_STATION` (0x07).  The gateway beacon is layout 2
(`modem/gw_beacon.h`).  Add layout 3, "station ID", in one 14-byte frame on
the control mode:

    offset size field
      0     1   0xE3  (PACKET_TYPE_STATION << 5 | 3)
      1    13   the callsign, 7-bit ASCII (A-Z 0-9 '-' '/'), NUL-padded

- ASCII, not the CQ frame's arithmetic code: ASCII is a specified code
  (§97.309(a)), carried in a publicly documented modem, the PacTOR case
  §97.309(a)(4) names.  A 38-symbol arithmetic code isn't a specified code,
  so read strictly an ID coded with it might not count.  The CALL stays
  arithmetic-coded: changing it is a protocol break, and the ID frame is
  what satisfies §97.119.
- Thirteen characters cover any callsign with an SSID or a portable prefix
  (`VP2V/W1ABC-15`).  `CALLSIGN_MAX_SIZE` allows 15: a 14- or 15-character
  MYCALL gets no ID, not one split over two frames ("Configuration and
  control port").  Nobody has one.
- The parser takes only the alphabet followed by NULs, so a corrupt frame
  never names a station; the modem's CRC guards the rest.
- Not a CQ frame: a CQ invites a call, and hosts and monitors would report
  it as one.
- Never encrypted: station messages sit outside the session's AEAD.
- Every listening Mercury already routes station frames to
  `broadcast_rx_frame()` at any mode (`modem/modem.c`, `PACKET_TYPE_STATION`)
  and `monitor_frame.c` names them.  Extend both to show layout 3 as
  `STATION LAYOUT=3 CALL=<call>`.
- Layout 3 is registered in hermes-radio-daemon `docs/BEACON-FORMAT.md`
  (hermes-radio-daemon #192, merged).

Mode: DATAC16 (3.74 s).  That's about 0.7 % of airtime at one ID per 540 s.
At the MFSK floor the peer can't decode DATAC16, but the ID's job is to be
on the air, and third parties with a better path can still hear it.
Send it on PSKC (1.42 s) only if every listener can decode PSKC; otherwise
DATAC16.

### Where the ID goes in a session: first in a keydown (step 3, draft)

`docs/CAROUSEL-TURNS.md` R1: each carousel frame states how many frames
follow it, so a peer that decodes any frame knows when the keydown ends and
anchors its slot there.  A frame appended after the last carousel frame
would therefore be keyed after the peer's anchor: the peer's slot opens
while we are still on the air.  So the ID frame always goes **first** in a
keydown:

- The carousel frames after it still state `left` correctly, and the end
  the peer computes is right.
- A station frame anchors nothing (it isn't a carousel frame), so a peer
  that decodes only the ID still behaves correctly.
- The keydown is longer by the ID frame and its gap.  That has to count in
  every bound that measures a keydown, so the ID goes in **inside
  carousel.c**, where the keydown is built, and not bolted on in the
  runtime's `keydown()` callback.

**Caller (M).**  M keys on its own timers and checks every keydown against
`m_free_from()` (FreeFor) and `car_overruns`.  When M's ID is due, its next
keydown is built with the ID first, and L includes it in the FreeFor check
and in `max_keydown_ms` (#445).  Nothing else changes.

**Callee (S).**  S may key only in a slot, and each S keydown is at most r,
the length M's keydown allowed (R2).  An ID needs room S doesn't have, so M
grants it:

- The **session layer** (`arq.c`), not the carousel, keeps when S last
  sent its callsign: the time of the ACCEPT, then each S ID the RX path
  hands up (a layout-3 station message naming the peer).  No new `car_t`
  member: the carousel asks the runtime through a `car_io_t` callback as it
  builds each keydown (`id_grant()`, true when S's ID is due), and stores
  nothing.  Adding carousel state needs Rafael's OK first.
- Once S's ID is due (the same `id_interval_s`), M marks its keydowns
  `id-ok` and allows r + T_id (T_id = ID frame airtime + gap).  M's slot log
  already records r for each keydown, so the grant is just a larger r there.
- S with `id-ok` and its own ID due puts the ID first in its answer.  S with
  `id-ok` and no ID due answers as before: r is an upper bound.
- M stops marking once it decodes S's ID, or after `id-ok` keydowns covering
  the slack (default 60 s).  If S's ID never gets through, M keeps marking
  each interval; S still IDs at the end of the session.
- On S, the grant must last from M's keydown to S's slot.  Fold it into
  the r S already derives for that slot (R2) rather than keeping a flag.
  If S's anchor (`anc`) holds no r of its own, ask before adding a member.
- **Where `id-ok` goes on the wire.**  There is no minor revision left:
  `ARQ_CONNECT_MINOR` is 3, the last value its two bits hold, and each of
  minors 1-3 pairs with a release in the field (#719).  So it needs a spare
  bit in the poll or round header (carousel.c, `car_frame` / poll encoders),
  or a new field or frame type.  A spare bit needs no negotiation if older
  stations ignore it, rather than reject the frame (check that):
  - an older S ignores the grant.  r is an upper bound, so M has just
    reserved more air than S used;
  - an older M never grants, so a newer S has no room to ID in-session.  S
    logs one warning per session and falls back to the end-of-session ID.

Inline polls (round + poll in one keydown) and patterns: an ID goes before
them like any other frame.  A pattern-only answer (ACK/BREAK, 0.64 s) with
an ID becomes ID + pattern.  The pattern's timing anchor is its end, which
the pattern decoder already measures.  Check that in `car_on_pattern`.

### Outside the session: before the call and after the end (step 2)

Rafael's rule (2026-12-14, #791): **the ID is its own keydown, sent only when
this station has no session.  No ARQ code, frame, slot or timer changes for
it.**  Whatever the peer still sends by then changes neither end's outcome, so
an overlap can garble an ID and never break a transfer.

**"No session"** is the ARQ completely finished, not just `DISCONNECTED` at the
host.  It is read from the session, not added to it: `LISTENING` or
`DISCONNECTED`, with
- no teardown step left (`ARQ_TD_NONE`: no reply owed to the peer's DISCONNECT,
  no `ARQ_TD_LINGER`, no `ARQ_TD_HOLDING`);
- no seed (`crc_seed` 0), which also covers the ACCEPT fallback after its hold;
- no DISCONNECT due for a stale ACCEPT (`deadline_ms`), no CONNECT deferred, and
  nothing on the air.

`arq_session_active()` is not enough: it is false through all of these.

**Before the call.**  The host's CONNECT is held in `arq.c`, ahead of the FSM,
until the station has no session; then the ID goes alone, and the CONNECT goes
to the FSM, which calls as today.
- **A CONNECT during a teardown or a linger is held the same way** (Rafael,
  2026-12-15, #791).  The teardown or the linger runs to its end as if no
  CONNECT had come, a path the ARQ already has; then one ID goes out, and the
  CONNECT goes to the FSM.  That ID both ends the last session and starts the
  new call, so no ID is ever owed across a call of ours.  The cost, only with
  the ID on: a redial during a linger waits for its end (up to
  `ARQ_LINGER_MS`, 60 s), then the ID.  The host is held by `PENDING` through
  the linger, so most hosts won't redial then.
- Dropped after **10 s** of a busy channel, and the call goes without it.
- The host's DISCONNECT or ABORT meanwhile cancels both, if not yet keyed.
- A CALL that decodes meanwhile is answered by the FSM as today, and the held
  CONNECT ends that answer at once, as below.  The ID still goes before the
  call.

What holding it means for the code step, since the FSM no longer sees the
CONNECT during the teardown:
- **The old session's `DISCONNECTED`.**  Today the FSM leaves it out when a
  CONNECT is deferred (`notify_session_ended`): sent after the CONNECT, it reads
  as "your call failed".  `arq.c` does the same while it holds a CONNECT, so the
  host's next status is the new call's.
- **The host's bytes.**  `arq.c` already flushes the old session's queue at a
  CONNECT during a teardown.  That stays, and from the CONNECT on the old
  session takes no more bytes from the queue: what the host writes next is for
  the new call, and must not go out in the old session's drain.
- **The host's connect timeout** now covers the rest of the teardown or the
  linger, then 5 s and the ID.  Checked (2026-12-17): neither has one.
  Pat's VARA driver (n8jja/Pat-Vara v1.2.0, `vara/transport.go`) waits for
  `CONNECTED` or `DISCONNECTED` with no deadline; Pat cancels it only when
  the user aborts.  LinBPQ's (`VARA.c`) waits out a busy channel before
  it sends the CONNECT, then waits for the answer, bounded only by the
  port's session time limit.  Pat drops the TNC after 2 min with no line,
  but Mercury's `IAMALIVE` goes from the TCP thread whatever the ARQ does.
- **An answer in progress (`ACCEPTING`, or the ACCEPT fallback after it).**
  Held, the CONNECT would wait for the caller, or up to 240 s
  (`ARQ_CAR_PEER_LOST_MS`) for the fallback to end.  Instead (Rafael,
  2026-12-15, #791) `arq.c` ends the answer at once through the host's hang-up
  path, which both states already have (`APP_DISCONNECT`: `fsm_accepting`,
  `fsm_listening`).  Its `DISCONNECTED` is left out as above, and then the ID
  goes, and the CONNECT.  Today the CONNECT abandons the answer the same way.

**After the end.**  Every session that reached `CONNECTED` owes one ID, whatever
ended it.  A call that never connected owes none: the caller has sent its own
before the CALL.  An answerer whose ACCEPTs went unanswered sends none either:
its host may have been released, and the radio retuned, well before the
fallback ends.
- The **caller** keys it **5 s** after its ARQ has finished, the **callee** **8 s**
  after, so it hears the caller's and goes after it.
- Still owed after **60 s** (the linger's length), it is dropped.
- A CALL for us first is answered, and the ID still owed is dropped, with a log
  line that says why (Rafael, 2026-12-15, #791).  It is not carried past that
  session: the ID owed at its end covers it.

**When it may key, in both cases:** nothing sensed for **5 s**
(`ARQ_CALL_DECODE_WAIT_MS`), and nothing sensed now.  It is never keyed over a
signal, unlike a station message (`ARQ_CHANNEL_DEFER_MAX`); dropped, it leaves a
log line that says why.  The 5 s is not only for a clean ID: a CALL on MFSK
decodes up to 4.5 s after its end, and an ID keyed before that would be on the
air as the session begins.

**The host is held** with `PENDING` from the session's end until the ID is out
or dropped, then `CANCELPENDING`, as the linger does (`linger_hold`), and only
with the ID on.  After a linger the hold goes on with no `CANCELPENDING` in
between.  It is about 9 s for the caller and 12 to 18 s for the callee on a quiet
channel, and at most about 64 s, after any linger.  `LISTEN OFF` drops the ID,
with a log line.

`specs/teardown/IdIdle.tla` checks these rules and `EndId.tla` the two waits
(`specs/teardown/README.md`).

The idle path: a one-shot like `gw_beacon_due()`, before any beacon, and not
the station-message queue's own busy rule.

### Timer (step 3, draft)

Both clocks are kept in `arq.c` (the session layer, which owns time):
this station's own ID clock, and on M, when S last identified.
`carousel.c` stays clockless and gets no new `car_t` members.  It asks
through `car_io_t` callbacks as it builds a keydown, the way it reads
`max_keydown_ms`:
- `id_frame()` returns the frame to put first, or 0 frames when none is due;
- `id_grant()` (M only) says whether to mark this keydown `id-ok`.

The runtime restarts this station's clock when the keydown that carried the
ID has ended (`car_on_tx_done`).

### Configuration and control port

- `mercury.ini`, `[arq]`: `station_id = disabled|allow|always_on`, default
  `allow` (Rafael, 2026-12-14 on #754, replacing `disabled`; as VARA does):
  - `disabled`: never sends an ID, and the host's `CWID ON` changes nothing.
  - `allow`: the host decides.  ID is on after `CWID ON` and off after
    `CWID OFF`, starting off.
  - `always_on`: always sends the ID, whatever the host says.
  and
  `station_id_interval_s = 540` (clamped to 60..600, step 3).
- **What the default means for Pat.**  Pat sends `CWID ON` at every start, so
  with `allow` every Pat user sends the ID, wherever they are, until they set
  `disabled`.  `docs/STATION-ID.md` and the release notes say so.
- `CWID ON|OFF` is always answered `OK`, whatever the setting.
- **A bare `CWID`** is answered `CWID ON` or `CWID OFF`: whether Mercury will
  send the ID, from the setting and the host's last `CWID ON|OFF`.  Today it is
  `WRONG`.  Nothing is sent unasked when the state changes, and there is no
  `STATIONID` line.
- **A 14- or 15-character MYCALL** does not fit the frame.  A refusal at
  startup would miss the cases `allow` opens, a `CWID ON` or a `MYCALL` from the
  host later on.  Instead (Rafael, #791): no ID is sent, a log line says why,
  and the bare `CWID` is answered `CWID OFF`.
- Control port, async:
  - `IDSENT <call>`: this station's ID has left the radio (on TX-complete).
  - `IDHEARD <call> <snr>`: a layout-3 station message from another station,
    in or out of a session.
  Both are new lines, sent only after a `CWID ON` (the step 2 code).
  Checked (2026-12-17): Pat-Vara only debug-logs a line it doesn't know,
  and ignores `PENDING`/`CANCELPENDING`.  LinBPQ passes an unknown line to
  a user attached to the port and not connected, as `VARA} IDSENT <call>`,
  and never sends `CWID` itself (a sysop could add it to the port's init
  lines), so under `allow` a BPQ32 station sends no ID unless asked.  Its
  scanner holds 6 scan intervals from each `PENDING`, which Mercury repeats
  while it holds the host after a session.
- Update `docs/TNC.md` "CWID", `mercury.1`, `mercury.ini.example`, and add
  a `docs/STATION-ID.md` that says what is and isn't covered, as
  `GATEWAY-BEACON.md` does.

## Steps

Each step goes through TLA+ with mutants before its code, where it changes
who keys and when (Verification).

1. **Frame** (#759).  `modem/station_id.[ch]`: build/parse/format layout 3,
   the callsign in ASCII, with unit tests and the MONITOR line
   (`STATION LAYOUT=3 CALL=<call>`).  The same PR exempts layout 3 from the
   gateway beacon's 8-hour hold after host station frames (#760,
   `gw_beacon_frame_holds()`), and makes the arithmetic model a constant
   table (`init_model()` rewrote a shared `cum_freq` while the monitor
   decoders, #758, and the ARQ thread code callsigns in parallel).  Before
   merge: the layout-3 entry in hermes-radio-daemon `docs/BEACON-FORMAT.md`
   (#192, merged; documentation only, radiod does not decode layout 3 yet).
2. **The ID before a call and after a session**, with no session on this
   station ("Outside the session" above).  This covers the callee, which today
   never identifies, and the "end of each communication" rule, with no ARQ
   change.  The models come before the code (done, #791); the code follows
   them (`arq.c`, "Station ID").
   Also in this step, since it turns the ID on:
   - the switch: `[arq] station_id = disabled|allow|always_on`, default
     `allow`, with `CWID ON|OFF` acting only under `allow`, and the bare
     `CWID` query;
   - no ID for a 14- or 15-character MYCALL, with a clear log line;
   - `IDSENT`/`IDHEARD` on the control port, and the docs.
   Keep layout 3 exempt from the beacon hold if the ID moves to another TX
   path.
3. **In-session ID every `station_id_interval_s`** (default 540 s),
   separately, with its own plan and model (Rafael, #791).  It matters only for
   sessions over 10 minutes.  M puts its ID first in its
   keydown when due, counted in FreeFor and `max_keydown_ms`; S gets room
   through the `id-ok` grant, which needs a place on the wire (a spare bit,
   or a new field or frame type: there is no minor revision left) and its
   own TLA+ model.

## Verification

- Unit (done in step 1): the exact wire bytes, the round trip for 1-13
  characters including `/` and `-`, refusal of 14-15 characters and of
  characters outside the alphabet, and parser rejection of anything but
  the alphabet followed by NULs.
- `tests/sim/carousel_bench.c` with ID on at a short interval (60 s) across
  the channel set: `car_overruns` and `car_slot_reserved` stay 0, sessions
  complete, and throughput loss is about the ID airtime share.
- **TLA+, before the code of steps 2 and 3, with mutants as every ARQ change
  gets.**  A larger r and L in `specs/turns` covers only the lengths.  The
  grant changes who may key for how long, so it needs its own model:
  - `specs/turns` + grant: M grants or not, S uses the grant or not, M
    stops on hearing S's ID.  NoOverlap must hold.  Mutants it must catch:
    S IDs without a grant; M grants on the wire but logs the old r; the ID
    keyed after the last frame instead of first; M's ID not counted in L.
  - `specs/teardown/IdIdle.tla` (done, step 2): an ID only from a station with
    no session, the host held until it is out.  `EndId.tla` (done): the two ends'
    waits.  Their mutants are in the README.  `SessionTeardown.tla` and
    `specs/turns` do not change for step 2.
- Unit, step 2 (`tests/modem/test_station_id.c`, the schedule): no ID while
  the station has a session, and the 5 s, 8 s, 10 s and 60 s.
- Two daemons, step 2 (`tests/integration/mercury_station_id_test.go`): the
  caller's ID before its CALL, both IDs after the session in order, the
  callee's host held until its ID is out, and a redial during the teardown
  told no DISCONNECTED, with one ID between the two calls.
- Mixed versions (`tests/integration/mercury_station_id_mixed_test.go`,
  run with `MERCURY_OLD_BIN`): a new caller with an old callee and the
  reverse, both sending `CWID ON`.  Against v1.9.28 (2026-12-17) both
  sessions connected, carried data both ways and ended; the new end's ID
  went out 8.7 s (caller) and 11.7 s (callee) after its `DISCONNECTED`;
  the old end said no `IDSENT`/`IDHEARD` and still answered after.
- Over the air: armysarge offered to test with MercuryChat.

## Open questions

- radiod decoding layout 3: hermes-radio-daemon #194 adds layout 2 only.
- Is there a spare `id-ok` bit that older stations ignore, or does it need
  a new field or frame type?  (No minor revision is left.)
- PSKC instead of DATAC16 on a good link: does every listener decode PSKC?
