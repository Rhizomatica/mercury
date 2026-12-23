# Carousel turns: who may key, and when

Status: implemented in `datalink_arq/carousel.c` (branch carousel-turns),
checked in the sim, by the explorer and on the real-modem harness; on-air
validation pending.  The model is `specs/turns/CarouselTurns.tla`.

## 1. Why

The carousel's blocks, erasure code, integrity check and session binding are
proved safe (`specs/carousel`, TLAPS): a collision can cost airtime, but
never data.  What still collides is the turn-taking.  Both stations key on
timers of their own when they hear nothing:

- the sender repeats an unanswered handover, nudges a silent receiver, and
  continues a floor stream on silence;
- the receiver re-polls after an empty window, and hands over after its turn
  quantum.

On a half-duplex HF channel, "I hear nothing" does not mean "the peer is
silent".  A fade, a lost header or a decoder bound to the wrong mode all hide
the peer.  The residual collisions in the sim, with NAV headers on, come down
to two such timers meeting.  Over 120 seeds both ways (CAR_TRACE_OVERLAP,
2026-10-06), they fall into three classes:

1. A station holds for the peer's turn and cannot decode the peer's repeated
   handovers.  Its 90 s silence nudge falls 0.9 s before a repeat, inside the
   NAV header's detection time.  This is 6 of 10 at fade −5 dB.
2. The receiver's poll is lost; its re-poll lands in the sender's handover
   repeat, unsensed in the fade.  This is 4 at fade −5 dB.
3. Both ends are below the control mode.  A lost pattern ACK leaves the
   receiver to hand over 2.1 s into the sender's floor continuation.  This is
   3 at fade −9 dB.

Every fix so far has added a timer rule that predicts the peer's timers, or
a sensing aid (the NAV header) that can itself be lost.  This design removes
the cause: only one station ever keys on a timer.

## 2. The rules

The **caller is the session's only timing master (M)**; the **callee (S)
only answers**.  The roles never change during a session, whichever way the
data flows.

**S keys only in a slot.**  S may key only in a slot anchored to the end of
an M keydown it decoded:
- the *response slot* starts Tg after that end;
- *continuation slots* follow, the i-th starting i·P(r) after the response
  slot, for i = 1..K, with P(r) = r + A.  Only a poll at the floor that asks
  for more than one frame has them; a poll for one frame (an idle ask, a
  probe) has the response slot alone, and both ends read which from the
  poll (`poll_k`; specs/turns, `ONE`).

Within this rule:
- S learns an M keydown's end only by decoding one of its frames.  It anchors
  to the end as it learned it, which is at most D late.  A decode later than
  D is still used as data but is not answered.
- Each S keydown is at most r long, the length the M keydown allowed.
- S keys at most once per slot, or not at all (no data, or nothing to
  continue).
- A newer decoded M keydown replaces the anchor.  S has no other timer that
  keys.

**M keys only where S cannot be.**  M may start a keydown of length L at s
only if [s − G, s + L + G) misses, for every recent M keydown k and every
slot i = 0..K of it, the interval in which S could be on the air:

    [E_k + Tg + i·P(r_k),  E_k + Tg + D + i·P(r_k) + r_k)

The exception is a slot M has heard S's keydown in, end to end.  S keys once
per slot, so that slot is over, and S's frames name the M keydown and slot
they answer.  E_k is the end of M's own keydown, which M knows exactly.  M
never relies on sensing or on hearing S for *when* it may key; hearing S only
changes *what* M sends, and lets it reuse a slot early.

That is the whole protocol for who may key and when.  Everything else (what
the keydowns carry, which rung, how much) is unchanged carousel.

## 3. Requirements on frames and modem

- **R1. Every frame states its position in its keydown** (frames left after
  it), and every mode's airtime is fixed.  A receiver that decodes any frame
  of a keydown therefore knows when the keydown ends.  The carousel's frame
  header already carries `left`, and control frames gain it.
- **R2. An M keydown states r**, the longest S keydown it allows.  This
  follows from the poll's rung and frame count, or is a control frame's
  airtime (DATAC16, or the MFSK control frame when S is control-deaf), or a
  pattern.
- **R3. An S keydown states which M keydown and which slot it answers**: the
  poll id and the slot index.
- **R4. The modem timestamps every decode** with the age of the frame's end
  (capture position against now).  S answers only if the age is at most D
  (A1, §5); otherwise the frame is data, not a timing reference.
- **R5. S keys at its slot time**, anchor + Tg + i·P(r), with bounded
  transmit latency.  That latency counts in D.
- **R6. M's "end of my keydown" is when its audio has left**, the TX-complete
  event after the drain and the tail.

## 4. The carousel on these rules

- **Connect.** CALL is M's keydown; ACCEPT is S's response.  This is
  unchanged.
- **Callee → caller data.** M polls ("n frames at rung lv"), and S's round is
  its response.
  - At the floor, S continues in slots 1..K while it hears nothing.  That
    keeps the floor's "silence means keep going" and its speed.
  - M answers between S's keydowns with a pattern ACK/BREAK or a poll, in the
    gaps the slots leave (A ≥ D + 2G + M's answer).
  - A poll S does not hear leaves S on the old slots, and M keeps clear of
    them (they stay in M's log).
- **Caller → callee data.** M sends its round; S's response is the status it
  sends today as a receiver (base/need, the rung and size it wants next) or a
  pattern.  M follows that status in its next round.  The receiver of each
  direction still chooses the rung.
- **Both ways.** One M keydown can carry M's round and a poll for S's round.
  S's response then carries its status and its round.  M's scheduling policy
  decides how to alternate directions; it replaces the turn quantum and the
  handover.
- **Disconnect.** M sends DISCONNECT and S answers with an ACK pattern.  S
  asks for it by a flag in a response.
- **Silence.** S never keys without an anchor, so a lost session makes it go
  quiet, never talk blindly.  M gives up after its own timeout.

**What goes away:**
- the handover and its repeats;
- the sender's silence nudge and peer-turn hold;
- the receiver's re-polls and its waits on the sender's timers
  (`clear_of_peer_nudge`, `clear_of_peer_handover_repeat`, floor hold,
  preamble hold);
- in-session dependence on carrier sense and on NAV headers.

NAV may stay to warn third-party stations.

## 5. Assumptions

- **A1. Decode latency.** Every decode of an M keydown happens within D of
  its end, including the error of the end computed from R1.  D also covers
  S's transmit latency (R5).  Each rung needs its own D (MFSK decodes later).
- **A2. Clocks.** The two clocks run at the same rate within the guard G over
  one slot pattern: K·P(r) is at most a few minutes, and 50 ppm over 5 min is
  15 ms.
- **A3. Durations.** M's computed slot bounds use the true airtimes of S's
  possible keydowns (R1, R2).

None of these involve sensing, a fade, or the other station's timers.

## 6. The model

`specs/turns/CarouselTurns.tla` runs in discrete time with two half-duplex
stations.  The channel loses any M keydown, S decodes any time up to D after
the end, and S's keydowns are any length up to r, or absent.  M keys anything
at any time FreeFor allows.  It may learn that a slot is over at the earliest
possible moment, as S's keydown ends.

- **NoOverlap:** the two are never on the air together.
- **MNotShutOut:** off the air, M can always key its shortest keydown within
  one whole slot pattern.

| config | constants | result |
|---|---|---|
| `CarouselTurns.cfg` | Tg=1 D=2 G=1 K=2 A=5, M lengths {1,3}, r {1,3}, H=40 | no error, 18.5 M distinct states (644 s) |
| `CarouselTurns_mfsk.cfg` | D=3 A=6, r {2,4}, H=48 (slow decode, long answers) | no error, 27.1 M distinct states (1216 s) |

Each mutant breaks one rule.  Each must fail, which shows the model can see a
collision:

| mutant | broken rule | expected |
|---|---|---|
| `nogrid` | M minds only the response slot | NoOverlap violated (3098 states) |
| `late` | S answers a decode D+1 late | NoOverlap violated (1089 states) |
| `long` | S keys longer than allowed | NoOverlap violated (1966 states) |
| `blind` | S also keys on a silence timer, as today | NoOverlap violated (425 states) |
| `reuse` | S keys twice in a slot M took as over | NoOverlap violated (625 states) |

## 7. Results

TLC (`/opt/TLA+Toolbox/tla2tools.jar`, 2026-10-05 build), 2026-10-06:
- both configurations: no overlap, and M never shut out, in every reachable
  state;
- every mutant: a counterexample within seconds.  So each rule in §2 is
  needed: dropping any one of them lets the stations collide.
- `blind` is today's design in miniature: a callee keying on a silence timer
  of its own.

What the model does not cover, and step 2 must:
- the content of keydowns, and whether data progresses (the carousel's block
  layer, already proved);
- M's choice of what to send in a gap;
- the values of K and A for speed.

Liveness of the timing itself is the `MNotShutOut` invariant: M always gets
a gap.

## 8. The implementation (step 2)

What the rules became in `carousel.c`, beyond §2-§4:

- **M's log** (`mlog`): every keydown with its end, the longest answer r, the
  lateness d, its continuations k and their period p.  `m_free_from()` is
  FreeFor.  S's frames name the keydown they answer (poll id) and the slot
  (3 bits in the data header, a pattern-anchor flag): M closes that slot and
  every slot of older keydowns, which S has abandoned.
  A status saying S has nothing closes all of its poll's slots: S continues
  only after a round of its own, and it sent none (#384: idle polls at the
  floor were held ~87 s apart for continuations S would never use).
- **S's anchor** (`anc`): on any decoded M keydown; slot 0 answers, floor
  continuations (K = 2) carry on a stream when nothing is heard.  A frame
  decoded later than its mode's D anchors nothing (R4, `car_on_frame`'s
  age).
- **Patterns** are taken only when they can be the answer: no sooner than
  their sender could key, within the slot the keydown opened (a spurious
  BREAK otherwise made S key into M).
- **Lost answers**: M waits out S's slot, then asks with a REQ (it carries
  the round's rung, so S can score a loss); a round on a rung S had not had
  yet is first resent on the last one S answered on, where S, hearing
  nothing, went back to listening.  S falls back to listening at the floor
  after 90 s of nothing from M.  An idle poll unanswered is asked again 3 s
  after M decides so, in the first gap clear of the slots it opened (at the
  floor, an idle ask has none: it asks for one frame), not at the idle
  backoff (up to 60 s): three of those fill the 240 s lost-peer watchdog,
  and a lossy link lost three in a row often enough to end idle sessions.
  With continuation slots after each idle ask, those of a few lost asks
  stacked, and a try took 9-35 s (sim, a fifth of frames lost: 30 of 100
  idle sessions ended in 30 min; with none, 5).
- **Both ways in one exchange** above the floor on a clean link: M's poll
  carries M's round after it, S answers with its poll and its round.  At
  the floor, or lossy, M takes turns of at least two rounds.
- **Teardown**: the caller's DISCONNECT is keyed clear of S's slots and its
  reply slot logged; the callee sends its own only in a slot.  With nothing heard from the peer in 120 s, the caller sends one
  DISCONNECT, not three, and the callee, with no slot to send in, ends at
  once: the peer's own lost-peer watchdog (240 s, idle or not; on either
  end not before `car_recover_by_ms`, #623) ends its end.
  Either end answers the other's DISCONNECT with an ACK pattern keyed by the
  session (0.64 s, where
  a DISCONNECT frame is 3.7 s, 13.5 s at the floor), which only an end whose
  DISCONNECT is out takes as the answer.
- **NAV headers** are not sent in a session; the bounds count a 300 ms lead
  margin.
- **Inline polls** (branch carousel-nvis): a poll may ride in the first frame
  of a round, marked by a segment header with K - 1 = 127, instead of a
  control frame (3.7 s of DATAC16 for 14 bytes).  Only where the peer
  listens: normally the rung the sender's last round was answered on.
  At the opening, the ACCEPT names where S listens; M can offer a reply
  in its first keydown if the request is small (at most 90 bytes) and
  fits beside the poll in the first frame, including the block check
  and any compression tag. If the proposed reply jumps more than one
  rung above the request into QAM (rung 6 or higher), M waits for a
  separate report: a strong reverse path can hide S hearing M poorly.
  M's poll names where M listens, so S can
  inline the first answer too.  Neither exception applies to later
  probes.  S keeps M's opening rung for the next request, which may be
  a file rather than another short message.  M's round
  then *offers* S its turn: S with data answers with its round and its poll
  inline; S with none answers M's round as before (a poll or a pattern).  M
  also makes a one-frame offer at level 0 when only the return needs
  MFSK. The opening request still has to fit on the faster accepted rung.
  S can then carry its ACK in the requested floor frame. If that frame
  does not finish S's reply, S listens for a pattern from M just as
  after a separate floor round. A local cap on
  S's transmitter alone does not mean M listens there. M still budgets
  both frames for a peer sending a separate poll, including after a loss.
  Otherwise M offers on a clean link (`both_ok`); after the opening, to a peer that
  has sent all it had and sent within 120 s -- request/response traffic,
  as UUCP's.  A peer with more to send goes by turns.  The timing rules
  are unchanged: an offering
  keydown allows S an answer as long as a control frame and the round M
  asked for, like any both-ways keydown, and S keys only in its slot.
  Request/response in the sim (`CAR_CHAT=<exchanges>:<bytes>`): two
  keydowns an exchange instead of four; 10 x 200 bytes 16-32 % faster on
  awgn, cliff and step channels, 8 % on fade:0, equal at the deep end; bulk
  one way unchanged in every cell, both ways 2-14 % faster or within noise.
  The CALL mark became 0xAA.
- **Checked from outside** (#352): M compares every keydown it sends with the
  length its FreeFor check allowed (`car_overruns`), and the sim checks that
  every keydown of S's lies inside a slot M's log still holds
  (`car_slot_reserved`) -- NoOverlap, whatever either end hears.  The tests
  and the explorer fail on either.  Frame counts a keydown on the rung
  cannot hold mark a corrupt frame (a flipped poll size once stretched S's
  answer 72 s past its slot).
- **The application's answer** (carousel-next): a request/response
  application answers a delivery within about a second (UUCP on air:
  0.14-0.89 s).  After a delivery that completed the peer's direction, M's
  ack-only DONE waits up to 1 s for data to carry (M keying later is always
  within FreeFor), and S's answer may start up to min(D/2, 1 s) late in its
  slot (which holds a start up to D late).  Both key at once when the data
  comes.  On air every such wait caught the answer (11 of 11).

Measured (sim, 20 seeds x 22 cells x one and both ways, against mercuryv2
0701ef1): faster in 27 of 44 cells, slower in 14 (at most +14.7 %, flat
25 % loss both ways); 0 collisions.  120 seeds x 8 deep cells both ways,
with and without NAV: all complete, 0 collisions (mercuryv2: 7-11 seeds
of 120 collide at fade -5).  Harness: all tests pass.

## 9. Next

1. Implement behind `car_io_t`: M's slot log and FreeFor, and S's anchor and
   slots.  Remove the handover and the blind timers.  Blocks, rungs,
   integrity and modes are unchanged.
2. Sim A/B against today's carousel over 120 seeds: overlaps (must be 0 with
   any sensing failure, so the explorer's sensing-failure sets must pass) and
   time.  Then car_explore, the real-modem harness, and on air.
3. Choose K and A for performance (the floor's speed); they do not affect
   safety.
