# specs/turns

**EndGuard** isolates the caller's hangup decision. M_END releases the
callee's response slot only if the callee stays silent. An ordinary DONE
still needs its unsensed tail margin. Each assumption has a collision
mutant in the quick suite.

Compare the two sides of the decision in the two-FSM simulator:

    make -C tests conn_bench
    SIM_HD=1 SIM_CS=250 tests/conn_bench 3 cliff:-10
    SIM_HD=1 SIM_CS=250 tests/conn_bench 3 cliff:-10 during
    SIM_HD=1 SIM_CS=250 tests/conn_bench 3 cliff:-10 after

The default caller hangs up on delivery, before the ack is sent. With
`during` it hangs up while that ack is keyed; with `after`, just after
unkeying. Count the latter two only for `timed=1`. Compare `disc` from
the hang-up, or `wait + disc` from delivery. Check `intact`, `unconf`,
collisions and whether both ends actually finished.

A hang-up during an ordinary DONE can now take longer. The reply slot
was already offered. At the floor, waiting it out can also put the
DISCONNECT into the next continuation slot of an earlier poll, which
must be avoided too. The model checks the first slot, not the size of
this delay. A missed carrier indication cannot revoke either slot.

The turn rules of `docs/CAROUSEL-TURNS.md`, timed: who may key and when, so
that the two stations never transmit together, under any loss.

    java -cp /opt/TLA+Toolbox/tla2tools.jar tlc2.TLC -workers 6 \
        -metadir /tmp/tlc-turns -config CarouselTurns.cfg CarouselTurns.tla

- `CarouselTurns.cfg`: OFDM-like timing.  No error, 26 539 760 distinct
  states (18.5 M before #670's variables).
- `CarouselTurns_mfsk.cfg`: a slow decode and long answers.  No error,
  107 938 386 distinct states (27.1 M before #670, 38 087 905 at ef89da10).
- `CarouselTurns_mfsk500.cfg`: the BW500 floor's 26.2 s frame, 6 units of
  4.5 s, with the same slow decode and spacing.  No error, 107.0 M distinct
  states before #670 (2 h 06 min, 6 workers), 150 691 757 at ef89da10; on
  the current model, still running past 10 h.
- `Mut_*.cfg`: one rule broken each (`nogrid`, `late`, `long`, `blind`,
  `reuse`).  Each must report `Invariant NoOverlap is violated`.

**Counts on the current model (#670, 2026-12-02).**  The model has #679's
`mHead` and `lg`, #670's `hr`, `mW` and `mHc`, and #695's `mQ`, and every
count grows.  The counts below are on the current model, where they say
so.  Rafael's at their own horizons, on 15a28946 merged with mercuryv2
before #695 (the current model with `QUIET = FALSE`; 5 workers, `-Xmx10g`),
all no error, 0 states left:

| config | distinct states | time |
|---|---:|---|
| `CarouselTurns_one.cfg` | 124 460 638 | 2 h 06 min |
| `CarouselTurns_mfsk.cfg` | 107 938 386 | 2 h 04 min |
| `CarouselTurns.cfg` | 26 539 760 | 34 min |
| `CarouselTurns_linger.cfg` | 9 467 267 | 10 min |
| `CarouselTurns_watch.cfg` | 6 217 066 | 31 min |
| `CarouselTurns_watchmiss.cfg` | 6 217 066 | 32 min |
| `CarouselTurns_linger_mfsk.cfg` | 5 722 596 | 11 min |

`_mfsk500` is still running (past 10 h).  The large configs do not exhaust at their own `H`
on an 8-core 15 GB machine, so they were run at `H = 14` (copies of their
`.cfg`s with only the horizon changed).  These are Nate's counts at
15a28946 (32 cores, 24 workers); the rebase onto #695 gives the same
counts with `QUIET = FALSE`:

| config at `H = 14` | distinct states | verdict |
|---|---:|---|
| `CarouselTurns.cfg` | 46 646 | no error |
| `CarouselTurns_mfsk.cfg` | 80 634 | no error |
| `CarouselTurns_mfsk500.cfg` | 90 395 | no error |
| `CarouselTurns_one.cfg` | 235 570 | no error |
| `CarouselTurns_linger_mfsk.cfg` | 71 251 | no error |
| `CarouselTurns_close.cfg` | 1 510 006 | no error |
| `CarouselTurns_watch.cfg` | 1 510 006 | no error |
| `CarouselTurns_watchmiss.cfg` | 1 510 006 | no error |
| `CarouselTurns_linger_close.cfg` | 14 692 991 at depth 34 | not exhausted |

`_close`, `_watch` and `_watchmiss` are one graph at `H = 14`: `_close` and
`_watch` differ only in their horizon, and `_watchmiss` has `_watch`'s graph
(below).  `_linger_close` does not exhaust at `H = 14` either: stopped with
1.57 M states still queued, and growing.

Give each TLC run its own `-metadir`: runs sharing a `states/` directory
delete each other's state.

## One-frame polls (`ONE`)

With `ONE = TRUE`, M may key a poll for one frame: the idle ask, or a probe.
Such a poll has the response slot only, no continuation slots, at both ends,
and each end reads that from the poll itself (`poll_k` in
`datalink_arq/carousel.c`, from the poll's frame count).  With `ONE = FALSE`
the behaviour is exactly the base model's.

Why: with `K` continuation slots after every idle ask at the floor, an ask
that went unanswered held M's next ask off the air until its slots had
passed, and the slots of a few lost asks stacked.  In the sim a try took
9-35 s, so on a lossy link an idle session went 240 s without hearing its
peer, and the watchdog ended it (#407).

- `CarouselTurns_one.cfg`: one-frame polls, otherwise the base timing.  No
  error, 124 460 638 distinct states (70.6 M before #670's variables).
- `Mut_onecont.cfg`: S continues after a one-frame poll, for which M keeps
  no continuation slots.  Violates `NoOverlap`: S keys in slot 1 while M is
  on the air.

## The slot-closing rules (`CLOSE`, `DISC`)

With `CLOSE = TRUE`, M may take a slot as over before its time is up, as
`m_close_slot`, `m_close_from`, `m_close_spent` and `pattern_in_time` in
`datalink_arq/carousel.c` do:

- S's keydown is one of three things:
  - a round, whose frames name the M keydown and the slot;
  - a status saying it has nothing, sent in a response slot;
  - a pattern, which names nothing, sent in a response slot.
- S continues in a later slot only after a round of its own on that anchor
  (`s_slot`: `sent_round`).
- When M hears a round, it closes that slot.  When it hears a status, it
  closes every slot of that keydown.  Either way it also closes every slot
  of every older keydown, because S re-anchors on each keydown it decodes.
- M detects a pattern up to `DP` after the pattern ends.  It takes the
  pattern as the answer to its latest keydown, closing slot 0 and older
  keydowns, only when it is off the air and the pattern is in time: no
  sooner than `Tg + PMIN` after that keydown, and no later than `DP` past its
  response slot.

`PMIN` is in the model's units (a unit is ~4.4 s: the BW500 floor's 26.2 s
frame is 6), so it stands for the code's whole lower bound, `TG_MS +
PAT_MIN_MS` less `PAT_LATE_END_MS`; a change of a few hundred ms stays inside
one unit.  Checked 2026-11-25 for #663 (the bound 200 ms sooner):
`CarouselTurns_close.cfg` with `H = 14` gives the same 686 711 distinct
states, no error, with `PMIN = 1` and with `PMIN = 0` (on the model before
#670; 1 510 006 on the current one).  What the lower bound
guards against is below the model's resolution: a spurious BREAK 1.2 s after
a keydown made S send a round into M's (`car_explore`, cliff:-5 and cliff:-9
both ways), and the explorer is what checks it, at ms resolution.  The code's
earliest pattern taken is 1.25 s after a keydown.

With `DISC = TRUE`, M also keys the FSM's DISCONNECT.  It keys it clear of
S's slots (`car_disconnect_must_wait`) and logs it (`car_log_ctl`).  S
answers it `TgD` after decoding it, in a single slot, and the carousel
closes nothing on that answer.  With `CLOSE` and `DISC` both `FALSE`, the
behaviour is exactly the base model's.

- `CarouselTurns_close.cfg`: the code's rules.  Not exhausted: no error
  through 60.1 M distinct states at depth 50 (H = 24, 5 workers), with
  5.3 M still queued when the run was stopped for lack of memory.
- `Mut_spentany.cfg`: S continues after a status of nothing.  Violates
  `NoOverlap`, because M had closed those slots.
- `Mut_anytime.cfg`: M takes a pattern whenever it hears one.  Violates
  `NoOverlap`.  S's pattern for an older keydown is detected late, after
  M's next short keydown, and is taken as the answer to it.  M then keys
  over S's real answer.
- `Mut_closenewer.cfg`: an answer closes newer keydowns' slots too.
  Violates `NoOverlap`.
- `Mut_nologdisc.cfg`: M does not log its DISCONNECT.  Violates
  `NoOverlap`: S's reply meets M's next keydown.
- `FalsePattern.cfg`: M's pattern detector false-alarms in a response
  window.  Violates `NoOverlap`.  This is a residual risk: a false ACK/BREAK
  closes a slot S may still key in.  The detector's false-alarm rate is
  what bounds it (0 on the bench), and listen-before-talk catches what it
  can.

## Unanswered polls free their slots (`MWatch`, #510)

With `CLOSE = TRUE`, M also watches the response slot of each keydown that
has continuation slots (`m_watch` in `datalink_arq/carousel.c`).  If the slot
is over and no carrier of S's was sensed since it opened, S sent no round in
it, so it cannot continue: S keys a continuation only after a round of its
own on that anchor (`s_slot`: `sent_round`).  M then takes every slot of
that keydown as over.  On air, two floor polls S never heard held M's next
one off the air for 97 s (NW8L-KA8RYU, IONOS MPD at -5 dB).

`MWatch` needs `CLOSE`.  Without it, S continues without a round in the
response slot, and `CarouselTurns.cfg` with the rule added gives a
`NoOverlap` counterexample at once.

### Not after a round M heard (#670)

The premise holds for a poll S never heard.  It does not for a keydown M
keyed after hearing a round of S's (`hr`, logged as `ar`; `car_mlog_t`:
`CAR_LOG_AFTER_ROUND`): S is then mid-stream, and its silence in the
response slot means it missed the keydown and continues the round M heard,
or answered and M missed that, and continues this one.  At the floor M
misses a round whenever its MFSK preamble fades: carrier sense is a
preamble search.  On air (VE4KLM <- K7EK, 2026-11-24 23:51Z and 23:52Z,
1.9.25) the caller freed such a keydown's slots and keyed 1.3 s into the
callee's continuation, twice.  `MWatch` now leaves those slots as they are,
and never frees a keydown whose response slot M heard S finish (`done &
1u` in the code; the model had no need of it while carrier sense was
ideal).

`CSMISS` lets carrier sense miss a whole round of S's in the response slot:
`"after"` only for a keydown logged after a round (the on-air case),
`"any"` for any.

- `CarouselTurns_watchmiss.cfg`: `CarouselTurns_watch.cfg` with `CSMISS =
  "after"`.  No error, 6 217 066 distinct states, the same graph as
  `CarouselTurns_watch.cfg` (5.74 M at ef89da10, without `lg`): with the rule, `MWatch`
  never frees those slots, so a missed carrier there changes nothing M
  does.
- `Mut_freeafter.cfg`: the same with the rule before #670 (`MWatch` frees
  those slots too).  Violates `NoOverlap`: M polls, hears S's round, keys
  Q; S answers Q unheard and unsensed, continues in slot 1, and M, the
  slots freed, keys over the continuation -- the VE4KLM collision.
  A 26-state counterexample (`NoContOverlap`, 0.51 M distinct states).  With
  `NoOverlap` instead the shortest one is that collision's cousin: the
  freed response slot loses its guard, and M keys into the tail of S's
  unheard answer.

- `CarouselTurns_watch.cfg`: the slot-closing rules with `MWatch`, at
  `H = 16` (the full `H = 24` does not exhaust, as for
  `CarouselTurns_close.cfg`).  No error, 6 217 066 distinct states
  with #670's variables (2.15 M before; 5.74 M at ef89da10, without `lg`).
- `Mut_csmiss.cfg`: M's carrier sense misses S's round in the response
  slot, whatever came before it.  Violates `NoOverlap`: M frees the slots,
  then keys over S's continuation.  Since #670 that is a residual risk only
  after rounds of S's M did not hear (`CSMISS = "any"`), next to
  `FalsePattern`'s.  With
  the busy detector off, carrier sense is a decoder in sync, so a round M
  cannot sync on (a deep fade) is not sensed.  The watch samples carrier
  sense once a second from the slot's opening, and a floor round is far
  longer than that and holds sync for its airtime, so a round M can decode
  is seen.  Listen-before-talk then saves a missed one only if M senses the
  continuation before it keys.  In the sim, with `CAR_CS_DECODABLE=1`
  (carrier sense only on decodable frames), the benches had no collisions.

### A round in a slot `MWatch` freed (#670)

`MWatch` frees on silence alone, and with carrier sense that can miss a
round that is a guess.  A round of S's M then hears in one of those slots
proves it wrong: S answered, M missed it, and S is continuing.  M takes
the slots up to that one as over and opens the ones after it again
(`Reopened`; `mW` holds the keydowns `MWatch` freed, `CAR_LOG_WATCHED` in
`car_mlog_t`).  Left freed, M's next keydown went over the next one: on
air, VE4KLM <- K7EK, 2026-11-28 23:16:27Z, VE4KLM decoded K7EK's slot-1
round of a poll whose slots it had freed, answered with a round K7EK
missed, and keyed its "no answer" repeat 0.7 s before K7EK's slot 2.
`NoKnownContOverlap`: M never keys over a continuation of a keydown it has
heard S continue on (`mHc`, a history).  With `CSMISS` `"none"` or
`"after"`, `MWatch` never frees a keydown S keyed in, so the rule changes
nothing there.

- `CarouselTurns_reopen.cfg`: `CSMISS = "any"`, one-unit keydowns,
  `H = 18`.  No error, 1 609 205 distinct states, depth 50 (4 min,
  8 workers).
- `Mut_noreopen.cfg`: the same without `Reopened`.  Violates
  `NoKnownContOverlap` in 20 steps: M polls, S's answer goes unsensed,
  `MWatch` frees the slots, M hears the answer end, and M keys over S's
  slot-1 continuation.

Not modelled: the wait in `s_slot` for an application answer.  S's start
may move by up to `min(d/2, APP_GRACE_MS)` past the opening of its slot.
With a decode `d` late, that start can fall up to
`min(d/2, APP_GRACE_MS) - TG_MS` beyond M's window: 100 ms on MFSK (1 s
against 0.9 s), and nothing on OFDM.  That is inside M's 700 ms guard.

When M asks (the idle poll's delay, carousel.c `m_decide_idle`: the
session's first ask at once, no backing off before S has been heard) is
covered as it is: M may key at any time its slot rules allow.

M_END (poll type 3, `car_wish_end`) is S's ordinary poll with its type
changed: it goes in the same slots, with the same length, so the slot
rules here cover it as they cover any poll of S's.  Which end may end the
session on it, and when, is `specs/teardown` (`NoUnasked`, `NoLostWord`).

The short control frame (`PSKC`, 1.42 s, `carousel.c` `ctl_mode`) needs no
change to the slots (it does to the out-of-turn DISCONNECT, below): M's keydowns may have any length in `ML`, and an S keydown is
at most the length M allowed, which the peer's slots still size for the
control mode (DATAC16); a shorter control keydown is one of the lengths the
model already covers.

## ABORT and the TX worker (`TxCut.tla`)

An ABORT advances the cancellation count. The TX worker must not admit
a carousel keydown that was already queued, even if it is preempted
between dequeue and the check before PTT. Conversely, a worker waiting
on the empty queue must not discard the new DISCONNECT. It takes
priority over any old keydown still in the queue, but may be deferred.

`sh specs/tlc.sh quick TxCut` interleaves one cut and the priority
enqueue with the worker's wait, dequeue, sample and admission check.
`Mut_latesample` samples after removing the old keydown and admits it;
`Mut_earlysample` samples before waiting and drops a fresh DISCONNECT.
The model ends at admission, not physical PTT or playback. Slot timing
is a different question, covered below.

## The callee's out-of-turn DISCONNECT (`AbortKey.tla`)

An ABORTed callee whose slot does not come by the host's key-by time keys
its one DISCONNECT out of turn, on a clear channel (`abort_must_key`,
`channel_clear_at` in `datalink_arq/arq_fsm.c`).  The model starts at the
end of the callee's last keydown, which asked the caller for a round on an
OFDM or MFSK rung (a decoder syncs on it), on a PSK rung (none does: the
PSK decoder finds a frame once it has ended), or for nothing.  The caller
answers within the reply window, with that round or with control, or not
at all, and does not hear the callee's keydown.  The caller's keydown may
open with the short control frame (`ctl_mode`), which no decoder syncs on
either, followed by the round or by nothing; it does so only when the
callee's reading of it says it may (`hears`).  Or the session is idle
(`car_is_idle`: the callee asked for nothing and has nothing in flight):
the caller then keys nothing in the reply window, and keys next on its own
idle timer.  `NoOverlap`: the DISCONNECT never meets the caller's keydown.

    java -cp tla2tools.jar tlc2.TLC -workers 4 \
        -metadir /tmp/tlc-abortkey -config AbortKey.cfg AbortKey.tla

- `AbortKey.cfg`: the clear time waits out the PSK round asked for, and
  the short control frame and its gap where the caller may open with it
  (`car_unsensed_round_ms`), the latter only when the session is not idle.
  No error, 16250 distinct states.
- `Mut_pskblind.cfg`: without that term (#628 before review).  Violates
  `NoOverlap`: the caller keys a PSK round at the end of its window, and the
  callee keys over it once its reply window and the acquisition time are
  over.  The sim showed the same at -1 dB, 2.8 s into a PSK3 round
  (`test_car_callee_abort_keeps_off_a_psk_round`).
- `Mut_pskcblind.cfg`: without the short-frame term (#629 before review).
  Violates `NoOverlap`: the caller opens with the short frame at the end of
  its window, and the callee keys over it before the round behind it is
  sensed.  The sim showed the same at 3-12 dB once it sensed a keydown from
  its first frame that is not PSK, 4-12 of 60 ABORT moments
  (`test_car_callee_abort_keeps_off_a_short_control_frame`).
- `Mut_pskcpoll.cfg`: the short-frame term only after a poll for a round
  (`poll_n > 0`), as the PSK term is.  Violates `NoOverlap`: the caller's
  answer to a poll for nothing while the callee still has data in flight
  opens with the short frame too.  Hence the idle gate, not `poll_n`.
- Why the gate (#629 review): held for the short frame in an idle session,
  the callee's DISCONNECT went 4.06 s after its keydown, into the caller's
  idle poll 3.2 s after it, the short frame alone, which no decoder syncs on.
  `ctl_loss_abort_told` (callee at 5 dB, caller at -6.5 dB, 40 % DATAC16
  loss to the caller, 120 ABORT moments from each of seeds 300, 1000 and
  5000): 342 callers told without the term, 314 with it, 341 with the gate.
- The end of a keydown of the caller's whose decoded frame said more of it
  follows (`car_peer_keydown_until`, #815), which `channel_clear_at` also
  waits out, to the opening of the callee's slot after it: modelled with
  missed bursts, below.
- Residual risk: a keydown the caller starts on its own timer (an idle
  poll, or data its host wrote) that opens with the short frame can't be
  sensed at all, so no clear time keeps the DISCONNECT off it.  Outside
  the reply window this model is about, as before the short frame, when
  the same caller's keydown was sensed from its first frame.
- The caller's out-of-turn DISCONNECT waits out the same term: its poll
  fills `poll_level`/`poll_n` as the callee's does, and `car_unsensed_round_ms`
  no longer returns 0 for it.  The model's roles are symmetric here -- the
  end that keys the DISCONNECT asked the other for a round it cannot sense --
  so `AbortKey.cfg` and `Mut_pskblind.cfg` cover the caller as they stand;
  the sim found it at -2/-1 dB, 2 of 60 ABORT moments each, before the fix
  (`test_car_caller_abort_keeps_off_a_psk_round`, #628 review).

## Missed bursts (`AbortKey.tla`, #815)

A decoder can miss a keydown on a rung it syncs on, whole: MFSK can report
sync while a burst is arriving, but detection isn't guaranteed.  On air
(2026-12-17, PU2UIT-7 -> PU2UIT-4, the floor) neither of two MFSK frames
of the caller's raised sync at the callee, which decoded the first, and
the blind bound keyed its ABORT DISCONNECT 5.9 s into the second.  #815
holds the key to the end of a keydown the callee decoded a frame of, the
frame having said how much of it follows (its `left`, or the round a poll
carried), and one guard past it: the opening of the callee's slot after
it.

The model gains `Miss`: M's answer on a synced rung may then go unsensed
(`synced` = FALSE).  It also gains `dec`: the callee decodes the round's
first frame, one tick long, and knows the keydown's end from then on
(`Known`, a round of more than one tick).  The callee keys at the first
tick past the bound where the channel is clear: no decoder holds sync,
and it is past the end of any keydown it decoded a frame of, plus `Tg`.
A reply-window answer can run past the silence bound, since it starts as
late as `Tg + W`, so a missed answer is what the bound alone does not
cover.  `NoOverlapSeen`: never over M's answer when the callee sensed it
or decoded a frame of it.

    java -cp tla2tools.jar tlc2.TLC -workers 8 \
        -metadir /tmp/tlc-abortmiss -config AbortMiss.cfg AbortKey.tla

Counts are from TLC 2.19 with 8 workers.  `dec` is a free choice in every
configuration, which doubles the state counts given above for the others.

- `AbortKey.cfg`, `Miss = FALSE`: the hold only ever keys later, and the
  DISCONNECT still clears `m2` (it keys at `MEnd + Tg`, and `m2` starts
  `Exch` past `MEnd`).  No error, 218 816 distinct states.  The mutants
  above keep their verdicts (`Mut_pskblind` 65 832, `Mut_pskcblind`
  77 396, `Mut_stalesync` 330 155, `Mut_lateabort` 278 157 distinct
  states, each violating `NoOverlap`; `Mut_pskcpoll` none).
- `AbortMiss.cfg`: `Miss = TRUE`, invariant `NoOverlapSeen`.  No error,
  437 760 distinct states.
- `Mut_nodecode.cfg`: no hold (#815 before the fix).  Violates
  `NoOverlapSeen` at depth 10.  M answers on OFDM at the end of its window
  (3), with the short frame and a three-tick round, to 8.  No decoder
  holds sync on it, and the callee decodes its first frame at 6.  The
  blind bound keys the DISCONNECT at 7, inside it.
- `AbortMiss_unseen.cfg`: `Miss = TRUE`, invariant `NoOverlap`.  Violates
  it, at depth 10, in the same run with no frame decoded.  That is the
  residual, recorded rather than fixed: a keydown the callee neither
  senses nor decodes anything of, nothing of the callee's can see.  The
  fix for that class is in the modem's sensing (#802 scans a held MFSK
  burst for another preamble), not in a clear-time rule.  It is the same
  kind of residual as `Mut_lateabort`'s, inside the reply window.

The sim carries it too.  `sim_set_sense_miss(s, p, seed)` makes each
keydown that would be sensed go unsensed whole with probability `p`, its
frames still delivered and decoded as the channel says.  `abort_fate`
counts `both_decoded`, overlap with a keydown the callee decoded a frame
of before it keyed, and `both_untold`, overlap before the caller was told.
Past being told, a keydown of the caller's is its answer to the
DISCONNECT, over a second copy it no longer needs.
`test_car_callee_abort_missed_bursts_never_over_a_seen_keydown` runs data
at -8 dB with 20 % of frames lost, 40 ABORT moments at each of `p` = 0.5
and 1.0.  It asserts no overlap over a keydown sensed or decoded from;
without #815's hold, that fails (1 and 3 cases over a keydown decoded
from).  Overlap over a keydown nothing saw is a tripwire at twice what
it measures (3 and 5 of 40, against 0 when every keydown is sensed):
`MISSED_UNSEEN_MAX_HALF` 6 and `MISSED_UNSEEN_MAX_ALL` 10, so a change that
only moves the sim's timing does not trip it.  It flags a residual that
grows; the guarantee is the two asserts.  The callee sweeps (`abort_sweep`) assert
`both_decoded` 0 as well.

## A reservation nothing live renews (`AbortKey.tla`, #846)

A caught preamble or a NAV header reserves the airtime it announces, and
each false one renews that: the DISCONNECT was given up unsent (on air,
KG9NI, 2026-12-20).  `reservation_outlasted` keys past a reservation alone
once it has outlasted a keydown of the caller's and the guard, counted from
the blind bound's end.  With `Res` the reservation never ends.  A live
signal before the reservation is not in the model: `defer_count` counts it
too, so the wait after one is shorter.  That is accepted: a decoder in sync
still holds the DISCONNECT, so it can only meet a keydown whose preamble or
NAV header was heard and which nothing then follows.

- `AbortRes.cfg`: the DISCONNECT never meets the caller's answer to the
  callee's last keydown, sensed or not (`NoOverlapAnswer`).  No error,
  1 632 384 distinct states.
- `Mut_researly.cfg`: keyed at the blind bound itself.  Violates
  `NoOverlapAnswer`.
- `AbortRes_repoll.cfg`: the residual, `Mut_lateabort`'s: a later keydown of
  a caller that keeps polling unheard can meet it.  Violates `NoOverlap`.

## One whole keydown of silence (`AbortKey.tla`, #662)

The residual risk above is what keyed #662: at 0 dB the callee's decoder
locked the caller's round before the ABORT, the lock went stale
(`ARQ_CHANNEL_SYNC_HOLD_MS`, 250 ms), and the caller keyed again on its
own idle timer -- 24.5 s after the callee's last keydown ended, and its
next round again 6.9 s after that one ended -- and the callee keyed its
DISCONNECT 3.55 s into the second round.  Every clear-time term read
clear, because the only witness of the first round was a lock that had
expired.

The rule now: the out-of-turn key waits out one whole keydown of the
caller's (`car_peer_keydown_max_ms`, the longest the session's bandwidth
allows) past the callee's own keydown's end (`channel_provably_clear`).
Had the caller keyed within that silence, a decoder would have locked it.
The first draft of this PR also recorded the modem's 1->0 sync edge
(`last_rx_unsync_ms`) and released on it -- one guard past the unsync of
the round the callee heard, where the caller listens for our reply, and
the DISCONNECT keys there when it fits the window.  **That release never
fired and is gone**: the window is 1.9 s and the shortest frame 2.70 s
(the session's control frame 3.74 s), so across the review's sweep and
both scenarios the branch was evaluated 607 times and fired 0.  The blind
bound does all the work, and with the release gone nothing reads the
unsync -- so `last_rx_unsync_ms`, `rx_in_sync` and the edge recording came
out, and the PR adds no member to `arq_session_t` (#670 review, the
project's rule; #662 review, Rafael's).

Two bounds the first review of this PR starved, fixed here:

- the hold's give-up is a count of defers (`defer_count`, the `uint8_t`
  the other deferrals already use) that measures **two keydowns of the
  peer's** from our own keydown's end --
  `(2 * car_peer_keydown_max_ms + ARQ_CHANNEL_GUARD_MS + ARQ_ABORT_MARGIN_MS)
  / ARQ_CHANNEL_DEFER_MS + 1`, 132 steps at 2500 Hz, far inside the
  `uint8_t`.  One keydown keyed only 35 of 40: the bound can clear while a
  *sensed* keydown of the caller's straddles it, and the hold waits that
  one out too (`test_car_callee_abort_keys_after_its_own_keydown`,
  `test_car_callee_abort_keys_off_a_sensed_poller`);
- the unsync no longer waits a whole rung cap -- which ran longer than
  the caller's polling cycle, so each sensed keydown pushed the bound out
  again and 22 of 40 were never keyed against a caller that is heard but
  not decoded.  The blind bound is what that fix left, and it is what
  keys the DISCONNECT now (`test_car_callee_abort_keys_off_a_sensed_poller`).

The model gains the idle-timer keydown (`m2`): unsensed, as at the floor,
beginning one exchange of the caller's past its last activity -- the end
of its keydown, or the reply window it owed if it keyed nothing, plus
`Exch` (the round it may invite, S's decode of it, a control frame of S's
and the guards: `slot_period` without S's frame decode).  That spacing is
the turn rules' own, taken as given here; `CarouselTurns` is what derives
it.  The safety claim rests on it: the bound and the exchange both count
from the same activity, and the exchange is the longer -- by at least the
DISCONNECT's airtime: `NoOverlap` needs `Ld <= Acq + C + Tg` between the
bound and `m2`'s start (#662 review: `Ld = 4` and `Ld = 5` violate; the
code keeps more slack than that -- `r_cap` is the maximum over all rungs,
and the copies drop to 1 once the DISCONNECT is held past the key-by --
so no overlap is claimed in the sim).

**What the proof covers** (#700 review).  `NoOverlap` is proved for a caller
that keys one idle-timer keydown, and for an ABORT that comes before the bound
has expired: the callee keys at the bound, between the caller's answer and
that idle keydown.  The code keys at the later of the bound and the key-by
time (`abort_must_key`), and an ABORT can come at any moment of the session.
Once the bound has expired the callee keys wherever the caller's idle cycle
happens to be, and a caller that keeps re-polling on its own timer, unsensed,
is outside the model: none of its keydowns is spaced from anything the callee
can count.  No clear-time rule of the callee's proves the channel clear
against that; a poll the callee can sense is held (`peer_is_transmitting`),
one it cannot is not.  The sweep pins count the two apart (`abort_fate`'s
`both_sensed`, which must be 0, and `both_unsensed`).  The cases with any
`both_unsensed` are a measured tripwire, not a guarantee
(`ABORT_UNSENSED_CASES_MAX`, 0 today): #662's own rule puts one there at
0 dB (case 31), and a change of round sizes can
too (case 42 at 0 dB with the probe-scoring change).  The fix for that
class is caller re-polls the callee can sense, not a bound.
`ABORT_SWEEP=<moments>[,<spacing ms>] ./test_carousel_sim` prints the
callee sweep at 0/3/6/10 dB, a line per case, with no asserts.

- `AbortKey.cfg`: as above, with the caller's idle-timer keydown `m2`
  (unsensed, one exchange -- `Exch` -- past the caller's last activity;
  S keys at its first clear opportunity, as the FSM's defer loop does).
  No error, 109 536 distinct states (TLC 1.8.0, 24 workers).
- `Mut_stalesync.cfg`: the rule before #662, at any tick its wrong clear
  time had passed.  Violates `NoOverlap` (166 776 distinct states): the
  caller's idle-timer keydown begins inside the DISCONNECT.  The sim
  showed it for real: case 31 of 60 ABORT moments at 0 dB keyed 3.55 s
  over the caller, before the fix
  (`test_car_callee_abort_keeps_off_an_unsensed_round`).
- `Mut_lateabort.cfg` (H = 24): the ABORT past the bound.  S keys at any
  tick past it where it senses nothing; an OFDM `m2` is sensed from its
  first tick, and M does not key while the DISCONNECT is up, so only the
  unsensed caller is left.  Violates `NoOverlap` (17 steps, TLC 2.19):
  M answers on OFDM at 1, its idle keydown on PSK starts at 13, and S keys
  at 13, past the bound (7) -- case 42's shape.  It records the residual
  the way `Mut_pskcpoll` once recorded #695's.
- `Mut_pskblind.cfg` and `Mut_pskcblind.cfg` still violate (32 903 and
  43 897 distinct states): the reply-window hazards of #628 and #629 are
  unaffected.
- `Mut_pskcpoll.cfg` does not violate, and now cannot: in this model the
  hold's bound was already longer than the short-frame term, and the
  blind bound is longer still.  The term stays
  in the code as defense in depth, and the sim pin
  (`test_car_callee_abort_keeps_off_a_short_control_frame`) carries the
  regression.
- The cost is the hop race: at 0 dB the sweep's worst tell-time moved
  from a lost DISCONNECT (keyed over the caller, told at 29.6 s only via
  the caller's own watchdog) to 33.3 s, every caller told, none keyed
  over; at +1 dB 32.95 s, from 27.6 s.  The 12-moment bound at 6 dB
  (`test_car_callee_abort_disconnect_before_the_hop`, 15 s, BPQ32's scan)
  still holds, and the review's 16 cells are clean end to end
  (`test_car_callee_abort_sweep_clean_at_every_snr`, -2 to +15 dB, worst
  tell-time 35.5 s at +12 dB).

## A callee that left the session (`LINGER`, #679)

A callee whose DISCONNECT went unanswered lingers (`arq_fsm.c`,
`ARQ_TD_LINGER`): it keeps the session's seed for 60 s, and answers a poll
of the caller's, which never heard it go, with the DISCONNECT again.  That
is a keydown of a station that has left the session, so it must keep to
the rules here as any keydown of S's does.

With `LINGER = TRUE`, S may leave the session at any time it is off the air
(`SLeave`; what it was anchored on goes with it), and M keys on by its slot
rule.  An M keydown may then be two frames: a head that ends `h` into it (a
poll with a round behind it, or the first frame of a floor round) and the
rest.  S may decode either.  The lingering S answers the way the session's
callee answers (`car_linger_slot`): only a keydown whose end it decoded (a
frame with `left = 0`), in that keydown's response slot, with its
DISCONNECT, `LD` long, and only if `LD` fits the slot M keeps (`LD <= r`).
It answers no DISCONNECT of M's: the linger ends on one.  With
`LINGER = FALSE` the model is the one above.

The PR as first written answered any frame it decoded, one reply guard
later, with no listen-before-talk.  At the floor the caller's round is two
MFSK frames: decoding the first, the callee keyed a 13.5 s DISCONNECT over
the second.

- `CarouselTurns_linger.cfg`: the base timing, `LD = 2` (fits a slot of 3,
  not one of 1), `H = 30`.  No error, 9 467 267 distinct states with
  #670's variables (7 460 835 before; 10 min, 8 workers).
- `CarouselTurns_linger_close.cfg`: with the slot-closing rules, M's
  DISCONNECTs and one-frame polls, `H = 16` (as `CarouselTurns_watch.cfg`).
  No error, 25 078 004 distinct states, depth 47
  (71 min, 6 workers).
- `CarouselTurns_linger_mfsk.cfg`: MFSK-like timing, a 13.5 s DISCONNECT
  (`LD = 3`) against floor keydowns of 1, 3 and 6 units, `H = 32`.
  No error, 5 722 596 distinct states with #670's variables (4 978 973
  before).
- `Mut_lingerdecode.cfg`: the first rule, any frame answered a guard after
  its decode, whether it fits or not.  Violates `NoOverlap` in 8 states: M
  keys a two-frame keydown, S decodes its head and keys over the rest.
- `Mut_lingerfit.cfg`: only a keydown's end, in its slot, but whether or not
  the DISCONNECT fits.  Violates `NoOverlap` in 13 states: S's 2-unit
  DISCONNECT runs out of a 1-unit slot into M's next keydown.

With `LINGER = FALSE`, `CarouselTurns_watch.cfg` gave the same 2 151 441
distinct states as before (on the model before #670's `hr`, `mW` and `mHc`).

## A quiet peer's DISCONNECT (`QUIET`, #695)

The caller's DISCONNECT for a peer it has not heard from in
`ARQ_CAR_PEER_QUIET_MS` (120 s) is one frame, unretried
(`car_begin_disconnect`).  It does not wait for all of the peer's slots,
as `DISC` above does: that held one 17 s after the host's at the floor, for
a peer silent 128 s (N3JXB -> VE4KLM, 1.9.22).  It used to key at once.
But silent is only what the caller hears: on a one-way path the callee
still answers every keydown, and VE4KLM keyed its DISCONNECT 0.8 s before
K7EK's answer to its poll ended (2026-11-28 19:01Z).  K7EK never heard it
and held the session to its own watchdog, 3 min 45 s later.  Now it waits
out the response slot of each keydown of its own it has not heard the
peer finish, a guard after it (`car_answer_due_ms`, as the lost-peer
watchdog does), and no continuation slot (`car_disconnect_must_wait` in
`datalink_arq/arq_fsm.c`).

With `QUIET = TRUE`, M may also key such a DISCONNECT (`MStartQuiet`), at
any time: the model does not track what M hears, so "quiet" may be any
moment, which covers the code's.  S answers it as any DISCONNECT of M's.
`NoOverlapAnswer` is `NoOverlap` except for a quiet DISCONNECT on the air
with S in a continuation slot.  With `QUIET = FALSE` the model is the one
above.

- `CarouselTurns_quiet.cfg`: with the slot-closing rules and M's other
  DISCONNECTs, at `H = 16` (as `CarouselTurns_watch.cfg`).  `NoOverlapAnswer`
  and `MNotShutOut` hold: no error, 9 901 036 distinct states, depth 46,
  with #670's `hr`, `mW` and `mHc` (3 843 393 before them).
- `Mut_quietany.cfg`: the rule before #695, keyed at once, clear of no
  slot.  Violates `NoOverlapAnswer` in 8 states: M keys, then its quiet
  DISCONNECT as soon as that keydown ends, and S, which decoded the
  keydown, answers in its response slot into the DISCONNECT.
- `CarouselTurns_quietcont.cfg`: the same as `CarouselTurns_quiet.cfg`,
  checking `NoOverlap`.  Violates it in 16 states: S answers M's keydown
  with a round in the response slot and continues in slot 1, and the
  quiet DISCONNECT, keyed after the response slot, goes over that
  continuation.

That overlap is accepted, by design.  S keys a continuation only after a
round of its own in the response slot (`s_slot`: `sent_round`), so it is a
callee sending data the caller has not heard for 120 s.  On a one-way path
those rounds never arrive, and the session is lost either way.  If the
DISCONNECT goes over one, the callee ends on its own watchdog, as every
quiet DISCONNECT could before #695.  Waiting for the continuation slots
too would hold every quiet DISCONNECT up to `K` slot periods (17 s at the
floor), mostly for a peer that is gone.  The case #695 fixes, the callee
answering polls with a status or an empty round on a one-way path, is the
response slot, which `NoOverlapAnswer` covers.  In the sim (#695 review,
one-way path, carrier sense off) no DISCONNECT went over an answer with
the change, against 4-107 of 300 sessions a point without it.

## Receive diversity: an anchor off by the delay's error (#731)

With an extra receiver (`docs/RX-DIVERSITY.md`) S decodes some of M's
keydowns through it.  Those frames reach S late by the receiver's delay,
which S only estimates, and S anchors its slots on the frame's end as that
estimate puts it (`car_on_frame`: `now - age`).  `EE` and `EL` model the
estimate's error: `SDecodeX` anchors on `k.e + err`, `err` in `-EE .. EL`.
S learns of the keydown when the age it computes is within `D`, and keys
slot 0 at the later of the anchor's opening and that moment (`s_anchor`
arms its timer in the past, and it fires at once).  With `EE = EL = 0`,
`SDecodeX` is disabled and the model is the one above: every other
configuration sets both to 0, and its counts do not move (at `H = 14`,
`CarouselTurns.cfg` 46 646, `_mfsk` 80 634, `_one` 235 570, as in the
table above).

All at `H = 14`, on 4 workers:

| config | `EE` | `EL` | result |
|---|---:|---:|---|
| `CarouselTurns_div.cfg` (OFDM timing, `G = 1`) | 1 | 1 | no error, 329 503 states |
| `CarouselTurns_div_mfsk.cfg` (`D = 3`, `G = 1`) | 1 | 1 | no error, 778 755 states |
| `Mut_divearly.cfg` | 2 | 0 | `NoOverlap` violated |
| `Mut_divlate.cfg` | 0 | 2 | `NoOverlap` violated |

Not committed, the same runs with one constant changed: OFDM timing with
`G = 2` holds at `EE = 2, EL = 2` and at `EL = 3`; on the MFSK timing
`EL = 2` is violated although `D - Tg = 2`.  So the error a model unit
can absorb is M's guard, either way, not the decode allowance: the
largest safe error is `G` (`TURN_G_MS`, 700 ms), and `2G` is not safe.

The model's unit is coarse (hundreds of ms to 4.4 s), so the explorer
checks the same at ms resolution, on the real carousel.c: `CAR_DIV=delay:err`
(`tests/sim/carousel_sim.c`) makes the callee hear every frame through an
extra receiver `delay` ms late, with an age `err` ms short of the truth.
`test_car_explore all 2` (every set of up to 2 lost frames, both ways, four
channels) checks a stricter rule than `NoOverlap`: the callee keys only
inside a slot the caller's log still holds.  Any early error breaks that
(`300:-20` already), though no keydown collided; late errors up to 1300 ms
on OFDM (`2200:1300`; 1400 fails) and 1880 ms on MFSK (`3000:1880`) stay
inside it.

modem.c (`div_frame_age`) therefore never lets the error be early while the
delay stays within its recent range (the estimate is the lowest measurement
less 100 ms), times a frame only when the error's bound is within 300 ms
and its true age within the decode bound, and otherwise passes the frame up
as decoded too late (data only, not answered).  Such a copy does not
swallow the main radio's (`rx_diversity.c`, `rxdiv_admit_ex`): when the
main radio decodes the frame after it, that copy is delivered too and the
frame answered from it, on the main radio's own timing.  The model has
always allowed exactly that, a data-only decode being no action of S's and
`SDecode` staying enabled; before the fix the code dropped the main copy as
a duplicate, which the model did not show (harness, extra receiver 0 ms
late: A's data delivered, never acknowledged).

## A poll held, with nothing left to ask: `HeldPoll.tla`

What M keys after holding a poll for S's slots or for a carrier, when a
keydown of S's comes in the hold or M's application hangs up; when it keys
is `CarouselTurns.tla`'s.  S has up to three frames left (`F`), and an
answer of its may be lost.

- `HeldPoll.cfg` (the code, `m_heard_end`): no error, 138 distinct states.
  `NoStalePoll`: no poll goes that had nothing to ask when M last heard S.
  `AsPlanned`: with S mid-stream it is not decided again.  `AckGoes`: M does
  not rest with an ack owed.  `Told`: a hang-up is told.
- `Mut_hp_keep` (before): the poll goes as planned, `NoStalePoll` violated.
- `Mut_hp_always` (decided again on any frame): `AsPlanned` violated.
- `Mut_hp_rest` (the poll dropped, nothing decided): `AckGoes` violated.

Not modelled: time, M's DONE lost, and a hang-up after M's last ack, which
the DISCONNECT tells.
