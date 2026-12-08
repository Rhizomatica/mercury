# Plan: station ID during and after an ARQ session (#754)

Status: step 1 (the frame) in progress on `feature/station-id-frame`; the
rest is a draft.  Base: `mercuryv2` at c08ef72a.  Reply on the issue:
https://github.com/Rhizomatica/mercury/issues/754#issuecomment-7519412628

## The problem

Today only a CALL or a CQ puts a callsign on the air.  The callee never sends
its own (an ACCEPT carries CRC16s, rounds and DISCONNECT carry the session
id), and `CWID ON` is answered `OK` and does nothing
(`data_interfaces/tcp_interfaces.c`, `docs/TNC.md` "CWID").  US 47 CFR
§97.119(a) asks for an ID every 10 minutes during a communication and at its
end, and ITU RR 25.9 asks for one "at short intervals".  The host can't fill
the gap: broadcasts and the gateway beacon give way to ARQ, and audio the host
plays itself would land on Mercury's turns.

## Goal

With ID on, each station of a session:

1. sends its callsign at least once every `id_interval_s` (default 540 s,
   which leaves margin under 10 minutes), counted from the last time it sent
   its callsign.  The caller's CALL counts.  The callee's ACCEPT does not;
2. sends it once at the end of the session, whatever ended it;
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
      1    13   arithmetic_encode(callsign), as the CQ frame encodes it

- arith coding rather than base 40: base 40 holds 9 characters, the CQ
  encoder about 14, and an ID must fit every callsign that can CALL.
- Not a CQ frame: a CQ invites a call, and hosts and monitors would report
  it as one.
- Never encrypted: station messages sit outside the session's AEAD.
- Every listening Mercury already routes station frames to
  `broadcast_rx_frame()` at any mode (`modem/modem.c`, `PACKET_TYPE_STATION`)
  and `monitor_frame.c` names them.  Extend both to show layout 3 as
  `STATION LAYOUT=3 CALL=<call>`.
- **Open:** check that layout 3 is free in hermes-radio-daemon
  `docs/BEACON-FORMAT.md` before taking it.

Mode: DATAC16 (3.74 s).  That's about 0.7 % of airtime at one ID per 540 s.
At the MFSK floor the peer can't decode DATAC16, but the ID's job is to be
on the air, and third parties with a better path can still hear it.
Send it on PSKC (1.42 s) only if every listener can decode PSKC; otherwise
DATAC16.

CW (the US form nobody disputes) is phase 3: the same scheduling with a
different frame, see below.

### Where the ID goes in a session: first in a keydown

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

### End of session

Clean teardown (`CAROUSEL-TURNS.md` §8 "Teardown"): one end sends
DISCONNECT and the other answers with an ACK pattern.

- **The DISCONNECT sender** puts the ID first in its first DISCONNECT
  keydown.  Not in retries: one ID at the end is enough.  For M the
  DISCONNECT is keyed clear of S's slots, and L includes the ID.  For S the
  DISCONNECT goes in a slot, which needs `id-ok`, so M marks the keydown that
  answers S's end request (`car_request_end` → slot).  Without room, S sends
  the ID after the session as below.
- **The answerer** sends its ACK pattern as today, then its ID **after the
  session is over**, through the idle TX path, at least
  `retry_interval_s(DATAC16)` after the pattern.  The peer's DISCONNECT retry
  can then land in that wait without colliding.
- **Any other end** (lost-peer watchdog, ABORT, DISCONNECT with nothing heard
  for 120 s, link loss): queue one ID through the idle TX path.

Idle-path ID: a one-shot like `gw_beacon_due()`.  It goes out when Mercury is
idle, before any beacon, and never into a new session's CALL/ACCEPT.  If a
new CALL or ACCEPT goes out first, it carries the callsign in the CALL case
only, so the callee's pending ID still goes out next time Mercury is idle.

### Timer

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

- `CWID ON|OFF` turns it on and off for the run.  Pat sends `CWID ON` at
  every start, so Pat users get ID with no changes.
- `mercury.ini`, `[arq]`: `station_id = off|frame|cw` (default `off`; the
  open question is whether the default should become `frame`) and
  `station_id_interval_s = 540` (clamped to 60..600).
- Control port, async:
  - `IDSENT <call>`: this station's ID has left the radio (on TX-complete).
  - `IDHEARD <call> <snr>`: a layout-3 station message from another station,
    in or out of a session.
  Both are new lines.  Hosts that don't know them ignore unknown lines
  (check Pat and BPQ32 do; otherwise send them only after a `CWID ON`).
- Update `docs/TNC.md` "CWID", `mercury.1`, `mercury.ini.example`, and add
  a `docs/STATION-ID.md` that says what is and isn't covered, as
  `GATEWAY-BEACON.md` does.

### Phase 3: CW

A pseudo-mode `MERCURY_MODE_CWID` in the modem: the frame's bytes are the
callsign, and the modem renders "DE <call>" as a keyed tone (raised-cosine
edges, a few ms, to keep the spectrum clean) at the audio centre frequency,
default 20 WPM.  Its airtime is fixed for a given callsign, so R1 and the
FreeFor bounds work as for any frame.  CW is long ("DE PU2XYZ" is about
5-6 s at 20 WPM, against 3.74 s of DATAC16), so it costs more airtime.  The
same `id_frame()` callback returns a CW frame when `station_id = cw`.  Nobody
decodes it, so there is no `IDHEARD` for CW.

## Steps

1. **Frame.**  `modem/station_id.[ch]`: build/parse/format layout 3, with
   unit tests modelled on `tests/modem/test_gw_beacon.c`, and the MONITOR
   line (`STATION LAYOUT=3 CALL=<call>`).  The RX path → `IDHEARD` goes
   with the other control-port lines in step 5.  The same PR makes the
   arithmetic model a constant table: `init_model()` rewrote a shared
   `cum_freq` while the monitor decoders (#758) and the ARQ thread code
   callsigns in parallel.  Before merge: the layout-3 entry in
   hermes-radio-daemon `docs/BEACON-FORMAT.md`, where 3-30 are reserved
   today.  That PR also makes radiod decode and show layouts 2 and 3, not
   drop them (#760).
2. **End-of-session ID through the idle path.**  This needs no carousel
   change and covers "at the end" plus the callee's missing ID.  It can
   ship on its own and is the smallest useful PR.  The station-message path
   holds the gateway beacon for 8 hours after any host station frame
   (#760).  Layout 3 is exempt (`gw_beacon_frame_holds()`, in step 1), so
   an ID after each session does not silence the beacon.  Keep it that way
   if the ID moves to another TX path.
3. **M in-session.**  The ID goes first in M's keydown when due, counted in
   FreeFor and `max_keydown_ms`.  Model first (Verification, TLA+).
4. **S in-session.**  The `id-ok` grant (a spare bit, or a new field or
   frame type: there is no minor revision left), S putting its ID first, M
   closing the grant when it hears it.  Model first, with mutants.
5. **Control port and config.**  `CWID`, ini keys, `IDSENT`/`IDHEARD`,
   docs.
6. **CW mode** (phase 3).

## Verification

- Unit (done in step 1): the layout-3 round trip, callsigns of 1-15 characters, refusal of
  ones that don't fit.
- `tests/sim/carousel_bench.c` with ID on at a short interval (60 s) across
  the channel set: `car_overruns` and `car_slot_reserved` stay 0, sessions
  complete, and throughput loss is about the ID airtime share.
- **TLA+, before the code of steps 2-4, with mutants as every ARQ change
  gets.**  A larger r and L in `specs/turns` covers only the lengths.  The
  grant changes who may key for how long, so it needs its own model:
  - `specs/turns` + grant: M grants or not, S uses the grant or not, M
    stops on hearing S's ID.  NoOverlap must hold.  Mutants it must catch:
    S IDs without a grant; M grants on the wire but logs the old r; the ID
    keyed after the last frame instead of first; M's ID not counted in L.
  - `specs/teardown` + the ID first in the first DISCONNECT keydown, and the
    answerer's ID after the session.  Mutants: the ID in every retry, the
    ID after the DISCONNECT frame, the answerer IDing before the
    DISCONNECT retry interval.
- Mixed versions: a new caller with an old callee and the reverse.  No
  failed sessions; the old end shows `STATION LAYOUT=3` as unknown.
- Over the air: armysarge offered to test with MercuryChat.

## Open questions

- The layout-3 entry in the HERMES station-message registry (3-30 are
  reserved, none assigned), together with radiod decoding layouts 2 and 3.
- Is there a spare `id-ok` bit that older stations ignore, or does it need
  a new field or frame type?  (No minor revision is left.)
- Default on or off?  Off is safe for existing deployments, but regulators
  expect ID whatever the settings.
- PSKC instead of DATAC16 on a good link: does every listener decode PSKC?
