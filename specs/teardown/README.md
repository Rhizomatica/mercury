# specs/teardown

**ShortDisc** checks an unanswered first PSKC DISCONNECT. The caller still
reserves the long control reply slot and falls back on retry. ABORT and
LISTEN OFF can each cancel the retries, so PSKC is only a response to
the peer's M_END with no data open, never the first notice that this
session is ending. The reports are the carousel's own estimates, not
a guarantee of delivery. Either direction can fail the strength test.
The six mutants forget the reply slot, repeat PSKC, ignore a weak
estimate, omit the peer end condition or retain a retry after ABORT or
LISTEN OFF. The model stops after the first retry and does not model
SNR estimation or the modem action queue.

How a carousel session ends, as `datalink_arq/arq_fsm.c` runs it:
`car_begin_disconnect`, `fsm_disconnecting`, the `RX_DISCONNECT` and
`RX_CALL` cases, and the carousel watchdogs (`ARQ_CAR_END_WAIT_MS`,
`ARQ_CAR_PEER_LOST_MS`).

    java -cp /opt/TLA+Toolbox/tla2tools.jar tlc2.TLC -workers 2 -noGenerateSpecTE \
        -metadir /tmp/tlc-teardown -config SessionTeardown.cfg SessionTeardown.tla

What it models:

- The caller keys its DISCONNECT when its application asks, and again up to
  `R` times while nothing answers; then it gives up.  While connected it
  keeps polling, and each poll gives the callee a slot.
- With its last word not yet confirmed, the caller holds its DISCONNECT
  while the drain delivers it, up to the drain deadline or the peer's
  silence.  The host hears DISCONNECTED when the session ends; a second
  DISCONNECT or a CONNECT meanwhile ends the drain at once.
- The callee keys nothing of its own: its DISCONNECT goes in its next slot,
  and in every slot after that while it is ending.  With the caller silent
  `ARQ_CAR_PEER_QUIET_MS` it gives up (`SGiveUp`, the quiet exit, #745);
  if no slot has carried its DISCONNECT by then, it keys it once, out of
  turn on a clear channel, and ends once it is out (`SQuietKey`), as the
  watchdog's teardown does.  No slot comes from a caller that silent.  The
  end wait (`ARQ_CAR_END_WAIT_MS`, 180 s from the teardown's start) comes
  first only if the caller was heard in the teardown's last minute; with
  abstract time both are a timer that fires once nothing more is coming,
  so the model keeps one, with its DISCONNECT out or not.  ABORT's and the
  watchdog's teardowns give up as before.
- Either end, hearing the peer's DISCONNECT, ends.  A connected end replies
  one guard later.  An ending end replies only if its own had not gone out
  (the crossed case).
- An ending end that hears its peer CALL again ends and takes the CALL, and
  so does a callee still in the session (connected, or answering) that
  hears its caller CALL for another session: the caller gave up on it and
  redials (`fsm_connected`, `fsm_accepting`, `RX_CALL`).  A
  callee whose DISCONNECT is out, waiting only for the answer, takes a CALL
  for it from any callsign: a station calls with another MYCALL per
  application (`CALLS`).
- Silence ends a connected session (the lost-peer watchdog), but the path
  may be one way, so the end tells its peer once, as at ABORT: the caller
  one DISCONNECT with no retries, the callee in its slot or out of turn on
  a clear channel; its host hears DISCONNECTED at the end (#648).  A
  callee whose application hangs up with the caller already quiet
  (`ARQ_CAR_PEER_QUIET_MS`) tells it the same way, once, out of turn.  A
  caller that has heard the callee's
  M_END and then hears nothing more, as long as the callee's own drain
  would last, ends it sooner, with one DISCONNECT.
  A callee that has heard the caller's M_END ack and then nothing for
  `ARQ_CAR_PEER_QUIET_MS` does likewise, with one DISCONNECT; abstract
  time makes it `SQuietDisc`'s transition.
- The caller may call again once it has ended (a deferred CONNECT), up to
  `NS` sessions.  Session ids come from `SIDS`, so consecutive sessions may
  share one, as `(time & 0x7F) | 1` allows.
- A DISCONNECT is taken on its session id alone, because its CRC is plain.
  Every other frame in a session is seeded with that session's nonce.
- The reply to a DISCONNECT is an ACK pattern (`send_disconnect_reply`):
  no session id, but keyed by the session's seed (`mfsk_pattern_set_session`),
  which the replying end keeps until the reply is out (`car_stop`).  Only an
  end whose own DISCONNECT is out takes one, as the answer, and only one of
  its own session.
- Time is abstract.  A timer fires only once nothing more is coming, since
  the timers are far longer than an exchange.  On a lossy channel a timer
  may fire whenever nothing is queued to it.  The channel keeps frames in
  order and may lose any of them.

Not modelled:

- How the drain delivers (specs/carousel `DirDone`): here it only holds
  the caller's DISCONNECT until its last word is confirmed, or until it
  ends.
- When the DISCONNECT may key (specs/turns `DISC`).
- The handshake (specs/connect).

Properties:

- `NoKill`: no end leaves a session on another session's frame.
- `NoStale`, `NoForeign`: no end leaves on the pattern that answered an
  earlier session's DISCONNECT, nor on another station's.
- `NoSilentEnd`: no end leaves a session on its lost-peer watchdog alone,
  nor a callee on its application's hang-up with the caller quiet: it keys
  its DISCONNECT first, for a peer that may still hear it.
- `Clean`: on a lossless channel no end ever times out, so every teardown
  is answered.
- `Mutual` (liveness): once one end has finished a session, eventually
  neither end is in it.
- `Answered`: a callee that is idle, or ending with its DISCONNECT out,
  never drops a CALL for it.
- `NoUnasked`: the caller ends a session on an M_END only of that session.
- `NoLostWord`: the caller never ends on an M_END while the callee holds a
  last word the caller has not got.  A caller ending on the callee's
  silence after an M_END is exempt: that word is lost to the channel, as it
  was at the lost-peer watchdog, and the ghost `wordgone` records it.
- `NoCut`: the caller ends a session on silence only once the callee's
  application has hung up in it.
- `NoInherited`: the callee holds a DISCONNECT back only for the session
  whose application hung up.  No teardown step outlives its session.
- `SConfirmed`: on a lossless channel a callee the caller hung up on never
  leaves the session with its last word unacknowledged, unless a host had
  it dropped.  Not when the callee's own application hung up in it.
- `Confirmed`: on a lossless channel the caller never leaves a session
  with its last word unacknowledged, unless the host had it dropped (a
  second DISCONNECT or a redial while the caller drains).
- `Released`: once the host has asked again while the caller drains, the
  caller no longer holds its DISCONNECT.
- `ToldOnce`: each end's host hears DISCONNECTED at most once per session.
- `ToldAtEnd`: it hears it only once that end has left the session (idle,
  its reply to the peer's DISCONNECT out), never while the drain or the
  DISCONNECT exchange goes on.  An ABORTed session is the exception: ABORT
  is answered at once.

M_END (2026-10-18): a callee whose application hangs up while its
DISCONNECT waits for its data to drain says so in its answers (poll type 3,
`car_wish_end`).  The caller, connected and with everything delivered both
ways, then ends the session as if its own application had asked
(`fsm_connected_carousel`).  Not yet drained, it ignores the M_END, and the
callee's own DISCONNECT ends the session later, as before.  In the model:
`SWish`, `SEndPoll` and `SDrained`, and M taking an `end` frame of its
session (`TakesEnd`).

"Everything delivered" is judged by the caller from the M_END poll itself
(`peer_ended`): the poll names the callee's latest block and whether bytes
wait unopened, and the caller knows which blocks it holds.  At first it
was `car_drained`, whose view of the callee's data is `status_seen`, which a
round with nothing heard also sets.  On air (2026-10-18) the callee wrote
its reply and hung up at once, and the caller ended on the M_END without
the reply.  In the model the callee may hang up holding a last word
(`word`), which reaches the caller while both are in the session
(`SDeliver`); `Mut_endheld.cfg` has the old rule.

Teardown steps (2026-10-19): the code kept the steps in seven flags, and
three outlived the state they belong to: a DISCONNECT held to drain, from a
session the peer left by calling again, ended the next session at once; a
notice owed when the host dialed inside the reply guard made a later
LISTEN ON a no-op; and another transmission's TX_COMPLETE ended a teardown
whose reply had not gone out.  They are one field now
(`arq_session_t.teardown`), reset on every state change.  The model always
had it so: a CALL taken resets `wish`, and `reply` ends only with `Reply`.
`Mut_staleteardown.cfg` and `Mut_skipreply.cfg` have the old code's rules.

The ack the callee owes (2026-11-05): the caller's last word (B2F's FQ)
reaches the callee, whose application hangs up on it at once with nothing
of its own to send.  Its DISCONNECT went in the slot where the answer
acknowledging the FQ would have gone, so the caller never heard the FQ
arrive, and logged it as undelivered at the end of every clean B2F forward
(KG9NI-K7EK, 2026-11-04).  Now a callee owing that answer
(`car_owes_ack`) takes the M_END path: it answers with an M_END, and the
caller, with the ack and the hang-up, ends the session.  In the model:
`mw` (the caller's last word: owed, acked, confirmed), `MWord`, `SAck`, the
guard on `SAppDisc`, and `SDrained` waiting for the ack to be keyed.  An
M_END that the caller does not act on (the callee still holds a word of
its own) still acknowledges the caller's word, as the poll does in the
code.  `Mut_ackless.cfg` has the old rule.

The ack the caller owes (2026-11-17, #585): the mirror case.  The callee's
last bytes reach the caller, whose application hangs up on them at once
with nothing of its own left (a P2P host, a TNC probe).  The caller's ack
of them, the DONE it holds `APP_GRACE_MS` for an answer to carry, was
replaced by its DISCONNECT, and the callee logged "N bytes of ours
unconfirmed" with every byte delivered.  Now a caller owing that ack
(`car_owes_ack` on either end) holds its DISCONNECT as its drain does: the
DONE goes at once, as an M_END that opens no slot (the callee keeps none,
and the caller closes the slot it logged), and the DISCONNECT once the
DONE is off the air.  In the model: `sw` (the callee's last word, read by
the caller's application: owed, acked, confirmed), `SWord`, `MAck` (which
opens no slot), the guards on `MAppDisc`, `MHold` and `MDrained`, and
property `SConfirmed`.  `SAppDisc` and the host's race no longer take a
callee whose own last word is unconfirmed straight to its DISCONNECT: in
the code `has_data` counts those blocks, and that is `SWish`'s drain.
`SConfirmed` leaves out a callee whose own application hung up in the
session: its drain is its own, and when the caller ends on its M_END the
caller may not have acked its last bytes (not changed here).
`Mut_mackless.cfg` has the old rule.

The peer's data after a hang-up (2026-12-14): the model's drains wait for
an end's own last word and for the acks owed either way, never for the
rest of the peer's data, and `SEndPoll` and `TakesEnd` do not look at what
the caller still has for the callee.  The code waited for that data too:
the callee said M_END only once it held all of the caller's, the caller
ended on it only with nothing of its own left, and either end held its
DISCONNECT for the peer's whole backlog, unread, up to the drain budget (on
air, 8-13 Dec 2026, 149 s each).  Now it does as the model does
(`peer_direction_unread`), so the model is unchanged.

The caller's drain (2026-11-05): the host hangs up, and the caller then holds its
DISCONNECT to deliver what it has not yet confirmed (`ARQ_TD_DRAINING`), at
the MFSK floor for up to 148 s.  On air (N3JXB -> VE4KLM, 1.9.22,
2026-11-04) the callee went silent after the ACCEPT: the operator's
DISCONNECT was held, the redial to K7EK queued behind it, a second
DISCONNECT cancelled the redial and re-armed the drain, and the old session
kept keying MFSK until the TNC was restarted.  Now a second DISCONNECT ends
the session at once, and a CONNECT ends the drain (the call is placed once
the teardown completes); both drop what is undelivered, as ABORT does.  The
drain also ends once the peer has been silent `ARQ_CAR_PEER_QUIET_MS`
(120 s): in the model, `MDrainEnd`, the drain's timer.  In the model:
`mdrain`, `MHold`, `MDrained`, `MDrainEnd`, `MAgain`, `MRedial`, the ghosts
`asked` and `forced`, and property `Released`.  `Mut_rearm.cfg` and
`Mut_redialwait.cfg` have the old rules.

When the host hears DISCONNECTED (2026-11-07): when the session has
closed, as VARA's command reference has it ("DISCONNECT: Disconnect the link,
once the TX buffer is empty"; "DISCONNECTED: Session closed by either end"),
not when it hangs up.  Until then arq.c said it at once, and BPQ32, which
restarts its scan 15 s after DISCONNECTED, moved the radio mid-teardown: its
LISTEN OFF ended the session before the peer had the DISCONNECT, and the peer
waited out its 240 s watchdog (on air, K7EK and KG9NI, 1.9.22).  BPQ32 keeps
the radio while it waits, and ABORTs after 30 s.  The host may still ask
again during the drain (`HostAgain`), told or not.

The notice is modelled (#493 review): `told` counts the DISCONNECTED each
end's host has had per session, and `FSMNotice` adds one when an end leaves
its session (idle, after its reply if it owed one, or taking a new CALL
mid-teardown: `notify_session_ended`).  What else the hosts may do:

- ABORT (`ABORT = TRUE`, below): either host's ABORT (`MAbort`, `SAbort`)
  is answered at once and the session's end then says nothing more
  (`htold`, the session told at its ABORT; arq.c `g_host_told`).  Before,
  the end said it again: on air, VE4KLM and K7EK, 5 Nov, 1.9.22, a JNOS
  ABORT was answered, and a second DISCONNECTED came 58 s later, after
  the unanswered DISCONNECT frames.
- `"race"` in the constant `HOST`: a host DISCONNECT with no notice owed is answered at once and
  still queued for the FSM (`HostDisc`, `hq`), and a CALL may be taken
  before the FSM has it (`HostDiscTaken`, the ghost `raced`).  That notice
  comes before the PENDING of the session the CALL opens, so it is no
  session's and is not counted; the session then ends on that DISCONNECT
  with its own.  `Race.cfg` shows the race is reached.
- Mercury itself, for an encrypted session that must not go on (`[crypto]`,
  arq.c `crypto_abort`: the peer's key did not match, a record failed its
  tag, required mode was not met).  It queues the ABORT's event,
  so on the air it is `MAbort` or `SAbort` (the caller's one DISCONNECT in
  two copies off the floor), but the host is told only as the session ends,
  not at once: that pairing is not modelled.  What differs is outside the FSM and this model:
  the host of a session still in its encryption handshake has not been
  told CONNECTED, and the called station's, told PENDING, hears
  CANCELPENDING before that DISCONNECTED (arq.c `cb_notify_disconnected`;
  Go test `TestMercuryARQWrongKeyEndsTheSession`).

"No notice owed" is `arq_fsm_notice_owed`: no session, and no reply to the
peer's DISCONNECT still to go.  `arq_session_active()` alone, the first
cut of #493, also answered at once in that reply window, and the end then
said it a second time (`Mut_activeonly.cfg`).

Silence after an M_END (2026-11-05): the callee's M_END says its
application has hung up, but the caller acts on it only holding everything
of the callee's.  On air (N3JXB -> KG9NI-1, 1.9.22) the M_END came with one
small frame of the callee's still to send, and then nothing more was
decoded: the caller polled for it until the 240 s lost-peer watchdog, which
dropped the session without a DISCONNECT.  Now the caller remembers the
M_END (`car_peer_ending`: `end_req` on the caller) and, once the callee has
been silent as long as the callee's own drain would last (the drain timeout
or the rung's budget, whichever is longer, at most 120 s), ends the session
with one DISCONNECT.  In the model: `mend` (set by any M_END of its session
the caller hears), `MEndSilent` (a timer), the ghosts `cut` and `wordgone`,
and property `NoCut`.  `Mut_endsilence.cfg` ends on silence without an
M_END.

ABORT (2026-11-11, #514, `ABORT`): VARA's "disconnect the link
immediately".  The peer is still told (#218), but once.  On air (N3JXB ->
KG9NI-1, 1.9.23) an ABORT 80 s into the peer's silence went through all
three DISCONNECTs, 53 s, with the operator's next CONNECT queued behind
them; one during a teardown already running did nothing at all.  Now the
caller sends one DISCONNECT, no retries, and ends at its answer or when
the retry interval is over; with its DISCONNECT already out it sends no
more and waits out the interval running.  The callee's DISCONNECT goes in
its next slot only, and the callee ends once it is out (or at once, if it
was out already).  In the model, with
`ABORT = TRUE`: `MAbort`, `SAbort`, and `sab` (S's host sent ABORT:
`tx_retries_left` at 0 on the callee).  An end that ends on its own ABORT
is clean (`Clean` takes `"abort"`); its peer must still be told.  A
callee's ABORT drops the ack it owes the caller (`car_owes_ack`), as ABORT
says, so `SAbort` sets `forced`.  With `ABORT = FALSE` the behaviour is
exactly the model's before.

BPQ32 takes the radio back as it sends ABORT, and its scan hops 15 s later
(`CheckForDetach`: `ForcedClose`, then `CloseComplete` and `SCANSTART 15`),
whatever DISCONNECTED says.  The callee's slot wait ran up to 30 s, so if
no slot comes in time its DISCONNECT keys out of turn (abort_key_by): that
is `SAbortKey`, which may come before any slot or after, and only with
nothing of M's on its way (`q["S"]` empty): the code keys it on a clear
channel only, never over a keydown it hears, as a DISCONNECT keyed over the
peer is lost and this one is not retried.  The caller's keeps to the
callee's slots as ever (`MDisc`).

`SAbortKey` breaks no property, but that says little about collisions: a
DISCONNECT keyed over the peer is a lost frame, which the lossless config
can't lose and the lossy one doesn't exhaust.  Nor is out-of-turn keying
inside what `specs/turns` allows: its no-overlap result assumes the callee
keys only in its slots.  Listening first keeps the ABORT's one frame off a
caller it can hear; against one it can't (a hidden station, or one keying
the same instant) it gives no-overlap up for that frame.  The 15 s bound
and the no-overlap are timing, which the model does not have: the sim tests
`test_car_abort_disconnect_before_the_hop` and
`test_car_callee_abort_disconnect_before_the_hop` check both, as the peer
sees it (told, and no time with both keyed).

"The ABORT's one frame" is one message in the model, not always one frame
on the air (#586).  A DISCONNECT that is never retried, ABORT's (`SAbortKey`,
`MDisc` with no retries) and the one a quiet peer gets, goes as two copies
back to back in one keydown when it goes on the control mode to a peer
that last reported hearing that mode below -3 dB
(`unretried_disconnect_copies`, `car_peer_hears_ctl_marginal`); to any
other peer, and on the floor, it is one frame.  Only the current
session's report counts.  **CopyScope** checks this choice separately:
a refused narrow answer does not inherit the previous peer's second
copy, while a caller ending a live session keeps the report through
teardown.  Its mutants use the retained report unconditionally or only
while the carousel is still active.

The main model's single lossy message stands for both copies: the
peer gets the DISCONNECT unless both are lost, a lower loss rate for
the same message, which the lossy config already allows to go either
way.  So the model is unchanged.  The timing
counts both copies: `abort_key_by` and `abort_fallback` use the air time
of all of them (`unretried_disconnect_air_ms`), so the out-of-turn keydown
is still off the air a margin before the host's hop, and an out-of-turn
DISCONNECT held for a clear channel past its key-by time goes as one copy.
The sim tests above, and `test_car_ctl_loss_callee_abort_tells_the_caller`
and `test_car_ctl_loss_caller_abort_tells_the_callee`, check that.

The host during a peer's hang-up (**ReplyQueue**).  From the peer's
DISCONNECT until our reply is out the connection state already reads
DISCONNECTED.  The event loop must still clear the old queue on a
redial, before the next call owns it.  Reopening the data socket must
then keep the new bytes even while the call is deferred or held for a
station ID.  LISTEN OFF or ABORT cancels an unqueued reply; only LISTEN
OFF also gives up the channel for the station ID.  A reply already
queued may finish.  The six mutants miss a flush in either phase, lose
either kind of held call's bytes, key late, or rearm the ID.  This
single-redial model starts at command handling and application queue
writes.  It does not order the separate TCP command and payload buses.

The two host buses (**RedialBus**).  The reactor stamps a CONNECT and
each following write with the same ticket.  A held write keeps its
original ticket on EAGAIN.  The command worker can post the dial while
a peer DISCONNECT is already in the loop's detached batch.  The loop
therefore decides the cutover at dispatch.  Each later write waits
for that decision; stale writes can leave a full bus without entering
the ring.  A dial queued before CONNECTED can be refused at dispatch:
its writes must not reach the winning peer.  Closing the data socket
cannot clear a pending dial's bytes.

The ring holds one whole write.  Explore one dial at a peer end, two
dials both deferred before that end completes, or one dial refused
at dispatch.  No incoming CALL, station ID or cancellation in
this model.  NoOld, KeepNew and LivePeer check ownership; Ready checks
that some step remains possible before completion, not fairness of a
particular thread.  The eight mutants clear late or on socket reopen,
admit stale data, relabel a retry, write before dispatch, wait for
space while holding a lock, flush on a stale snapshot, or write for
a refused dial.  The C reactor tests also exercise event-queue pressure,
shutdown and the message store.

**ReleaseOrder**: one host ABORT or LISTEN OFF behind a peer
DISCONNECT. The last occupied entry represents a full queue, with a
separate detached event. A command may wait for room outside the
session lock. A callback from the loop itself may not. A reply
timer can win before dispatch. Cancel the reply still in its guard
(NoLate), not one already queued (KeepAir). LISTEN OFF must not leave
a station ID to send, even if the worker saw CONNECTED (NoRearm).

Kept checks for a lost command, CanJoin for a worker left asleep on
shutdown. Ready requires some progress possible without shutting down;
no scheduling fairness or bound on latency. Mutants drop a command,
wait with a lock, wait in a callback, leave the guard armed, trust the
worker snapshot, cancel an active reply, or skip the shutdown wakeup.
No simultaneous new call, loss of TX completion or payload queue in
this model; see RedialBus for payload ownership.

**DialSelect**: four CONNECT attempts alternate between another station
and the current peer. The host sees CONNECTED after zero to four of
them. After that notice even a same-peer CONNECT gets WRONG and no
new ticket (LiveReply). Earlier dials got OK, but a different peer
can win before dispatch. Those dials' writes must not go to the
winner. Alternatively, the first refusal was local. An incoming CALL
then opens a fresh queue for the second station or leaves its queued
CONNECT to decide it. Closing and redial are covered by RedialBus.

Seven whole writes share a one-slot bus, a held piece, a writer and a
one-slot ring. KeepLive protects pending and subsequent writes to the
live peer. OnlyLive excludes rejected or undecided bytes and a write
after session end. Explicitly abandoned writes do not owe delivery.
Accounted checks the number of outstanding verdicts per dial, not the
order of the C table. Ready checks that some step is enabled before
completion, not scheduler fairness. No handshake or lock implementation.

Mutants answer OK on a live link, retire earlier live writes, forget
old refusals, release only one accepted write, leak an abandoned piece,
wait on a pending writer, write before dispatch, skip the session check
once ring space opens, or carry a refusal into an incoming session.

**HeldWrites**: cancel a CONNECT held for a station ID. A session
underneath may still drain. A later CONNECT and its bytes can already
be on the buses. Retire the cancelled bytes both in the ring and in
transit (NoStale), before the older session can read them (NoDrain).
Preserve idle writes (KeepIdle) and bytes for the next dial (KeepNew),
but wait for that dial to be taken (WaitDial). Ready checks enabled
steps, not fairness. Mutants keep ring or bus bytes, start an idle
generation during a drain or not at all, skip the next dial, or
clear its bytes on the previous end. No refusal, incoming call or
channel timing is modelled here. The no-drain Stop and Prequeue
case also covers an idle ABORT: "first" is the prequeued generation,
not a call that must already have reached the FSM.

The ABORT hold (#560).  The DISCONNECTED at the ABORT is what BPQ32's port
takes as the session's end: its scan restarts 15 s later, and at BW500 the
peer's frame on the air can outlast that (2026-11-13, K7EK's ABORT at
15:17:40.8, BPQ32's hop at 15:17:57 while KG9NI sent a 26 s frame; the
DISCONNECT was never keyed, and KG9NI waited out its 240 s watchdog).
BPQ32 refuses a hop while its port reports a connect pending (`PENDING`
sets that, `DISCONNECTED` and `CANCELPENDING` clear it).  So after the
ABORT's DISCONNECTED, arq.c (`abort_hold`) says `PENDING`, again every 20 s,
and `CANCELPENDING` once the hold is no longer owed.  Owed is derived, no
state of its own: the host was told at its ABORT (`g_host_told`), the
session is DISCONNECTING, and its DISCONNECT is not out (not `ARQ_TD_SENT`
with the keydown over).  The FSM's ABORT bounds end it: a callee's
out-of-turn DISCONNECT that never finds a clear channel is dropped once a
whole keydown of the caller's (30 s) and its guard have passed since its
key-by time (`abort_key_by`, then `ARQ_ABORT_HOLD_MAX`; holds while its own
keydown is on the air do not count): about 43 s after the ABORT, so a round
the caller began as the holds started has ended.  The `CANCELPENDING` then
comes with no DISCONNECT sent.  60 s
(`ARQ_ABORT_SCAN_HOLD_MS`) is a backstop, logged as a warning if it fires.

Where the `CANCELPENDING` goes matters.  The hold is checked after each
pass of the event loop, but `fsm_disconnecting`'s `RX_CALL` ends the
session and answers a CALL in one dispatch (the peer calling again, its
side of the session gone: `notify_session_ended`, then the CALL in
LISTENING, whose `PENDING` goes at once).  A `CANCELPENDING` after the pass
would follow that `PENDING`, and release a scanner in the middle of the
answer.  The `RX_CALL` path is not the only one: `enter_idle_after_call` enters
LISTENING at once (the `APP_LISTEN` that `cb_notify_disconnected` queues
comes on top), so a CALL later in the same batch of events is taken in
the pass that ended the teardown too.  So the `CANCELPENDING` goes in
`cb_notify_disconnected`, as the ABORTed session ends, and, whatever the
path, in `cb_notify_pending` before a new call's `PENDING` if a hold is
still on.  After the pass only for a hold that ends with the session still
on (its DISCONNECT out, the caller waiting for the answer).  Whatever opens
a session next, the `CANCELPENDING` is first.

In the model: `held` (the session whose hold is on), set at the ABORT
(`HoldAtAbort`) if `HoldOwed`, and cleared in the very step in which it
stops being owed (`HoldAir`).  `HoldInTeardown`: a hold is on only after
its session's ABORT notice and while it is owed, so none outlives its
teardown.  `HoldOwnSession`: no hold is still on once its end is in a
later session.  `Mut_holdlate.cfg` clears it a step later instead, before
any other event (#560 as opened, the `CANCELPENDING` after the pass); with
loss it violates `HoldOwnSession` in 7 steps: the caller's first CALL
reaches the callee, its ACCEPT is lost, the caller calls again; the callee's
host ABORTs the first session, and the callee takes the new CALL from its
caller mid-teardown, its `PENDING` out with the first hold's
`CANCELPENDING` still to come.  Lossless it is not reached (no error,
2 169 294 states): the caller leaves a session behind the callee's back
only on a loss.

As first written, a caller whose DISCONNECT was out ended at once on the
ABORT.  The model has it as `Mut_abortnow.cfg`: the caller calls again, and
its CALL reaches the callee while that one still owes its reply
(`fsm_disconnected` takes no CALL), so the call fails on a lossless
channel.  In the sim the CALL also keyed over the reply: both keyed for
640 ms, and connected after 24.0 s against 13.8 s.

## A lost final acknowledgment (`FinalReceipt.tla`)

`SessionTeardown` still requires the ordinary acknowledgment.  This
separate check starts with it lost.  Either direction is represented by
one sender with a final block; `Finish` is verification and in-order
delivery, or verification only if the host has left.  The snapshot in
`HangUp` cannot advance during drain.  `End` either loses the DISCONNECT
or presents the sender with a receipt, stale padding or a mismatch.
The model samples ordinals 1 and 257 (same low id), 4095 and 4096.

`NoFalseAck` requires a matching, eligible block delivered before host
release.  `Recovers` checks that an eligible current receipt works.
`Mut_receiptplain` trusts a legacy DISCONNECT, `Mut_receiptwrap` compares
only the low id, and `Mut_receiptlate` includes late data; each violates
`NoFalseAck`.  A repeated host hang-up (including control socket close)
keeps the first snapshot; ABORT instead clears it before transmission.
`Mut_receipterase` loses a valid receipt on repeat (`Recovers`),
`Mut_receiptrefresh` can acknowledge a late block (`NoFalseAck`), and
`Mut_receiptabort` retains the unsent receipt (`NoAfterAbort`).
After the original DISCONNECT also goes unheard, `Linger` keeps the
snapshot for the callee's reply to a poll (`Mut_receiptforget` breaks
`Recovers`). A reply to a stale ACCEPT with the same session id still
carries no receipt (`Mut_receiptstale` breaks `NoFalseAck`).

This abstracts the block check as a match or mismatch;
it does not model collisions of check values, authentication, timers or
the probability of receiving a frame.  Run `sh specs/tlc.sh quick FinalReceipt`.

## The callee's linger (`LINGER`, #679)

A callee whose DISCONNECT went unanswered does not go idle at once
(`arq_fsm.c`, `end_unanswered`, `ARQ_TD_LINGER`).  The caller may simply have
missed the DISCONNECT, and then polls on in a session the callee has left,
its polls seeded so that nothing without the seed can read them.  On air
(K7EK, callee, 2026-11-26 and 27) such callers polled for 70 s and 4 min.
So the callee keeps the seed 60 s and answers each poll of the session it
hears, at most twice, with its DISCONNECT again, in that poll's response
slot (`specs/turns`, `LINGER`).  Only the callee: a caller that ended has
nobody to poll it.  Not after the watchdog's or a quiet caller's teardown
(`arq_td_lost`): 120-240 s of silence before it.

In the model: S's state `"linger"`, entered instead of `"idle"` where S's
one DISCONNECT ends it (`SSlotDisc` and `SAbortKey` after an ABORT, the
ABORT of a teardown whose DISCONNECT is out, `SGiveUp`), unless the
watchdog or a quiet caller ended it (`sab = "lost"`).  Its host has had its
`DISCONNECTED` (`Ends`), `gen` and `sid` stay the session's.  A poll of that
session is answered with a DISCONNECT; the caller's ACK pattern of the
session or its DISCONNECT ends the linger, and so does its timer
(`LingerEnd`, fair).  A CALL is taken as when idle.  `Coming`: a lingering
callee answers the polls of a caller still connected.  The ABORT hold
carries on through the linger (`HoldOwed`), as arq.c hands it over
(`abort_hold_to_linger`), with no `CANCELPENDING` between.  New property
`NoRevive`: no end is ever back in a session it has left.

The worry in review was resurrection: a linger reopening the session on the
caller's frame.  `Mut_lingerconnect.cfg` has a linger that does (takes the
session back up on a poll, as the ACCEPT fallback connects on its first
frame).  It violates `NoRevive` in 8 states: the callee keys its ABORT's
DISCONNECT and lingers, the caller polls before that DISCONNECT reaches it,
and the lingering callee, hearing the poll, is back in the session its host
was told had ended.

With `LINGER = FALSE` the model is the one above: `sab` then takes the
same two values as before (`LostSab`).

Results:

- `SessionTeardown.cfg`: the code's rules, lossless, 2 sessions, 2 caller
  callsigns, with the host's race.  No error, 669 778 distinct states
  (178 290 before the caller's owed ack, 56 041 before the host's notice, 41 421 before the
  silence after an M_END, 21 317 before the caller's drain, 10 645 before the callee's owed ack, 4 957 before the
  last word, 2 069 before M_END).
- `SessionTeardown_oneid.cfg`: `SessionTeardown.cfg` with every session on the
  very same id (`SIDS = {1}`) -- a repeated id at its worst.  No
  error, 333 090 distinct states: a DISCONNECT
  of one session cannot end the next, and none is revived.  (`SIDS = {1, 2}`
  there already repeated an id; this is the whole pool.)
- `SessionTeardown_lossy.cfg`: the same with any frame lost.  No error,
  15 654 605 distinct states (14 024 981 before the callee's quiet exit,
  #745; 11 077 245 before the watchdog told the peer,
  #648; 2 568 389 before the caller's owed ack,
  1 373 461 before the silence after an M_END,
  599 881 before the caller's drain, 264 149
  before the owed ack, 124 141 before the last word, 52 041 before M_END).  `Clean` does not apply
  here.
- `SessionTeardown_abort.cfg`: the code's rules with the host's ABORT,
  lossless, with the host's race and its notice.  No error, 7 628 010
  distinct states (1 966 726 before the caller's owed ack, 1 865 558 before `SAbortKey`, 259 749 before the host's
  notice).
  With the ABORT hold (`held`), `HoldInTeardown` and `HoldOwnSession`
  added: no error, the same 7 628 010 states (`held` is a function of the
  others).
- `SessionTeardown_abort_lossy.cfg`: the same with any frame lost.  Not
  exhausted: no error through 36.7 M distinct states at depth 48
  (7 workers, 1 h 50 min), with 1.3 M still queued when the run was stopped.
  With the caller's owed ack: no error through 12.1 M distinct states at
  depth 25 (6 workers, 40 min), 2.7 M still queued.
  With `SAbortKey` on a clear channel: no error through 7.21 M distinct
  states at depth 28 (4 workers, 25 min), 1.0 M still queued.
- `Mut_holdlate.cfg`: with loss, the ABORT hold's `CANCELPENDING` a step
  after its session ends (#560 as opened).  It violates `HoldOwnSession`
  (7 steps, above).  The code's rule on the same lossy config, checking
  only the hold's invariants: no error through 18.1 M distinct
  states at depth 28, 3.3 M still queued (7 workers, stopped after
  15 min); the mutant fails at depth 7.
- `SessionTeardown_linger.cfg`: `SessionTeardown_abort.cfg` with the
  callee's linger, and `NoRevive`.  No error,
  11 842 186 distinct states, depth 48 (7 workers, 59 min).
  With the callee's quiet exit (#745), `SessionTeardown.cfg`,
  `SessionTeardown_abort.cfg` and this one give the same 669 778,
  7 628 010 and 11 842 186 states, no error: lossless, the exit's timer
  fires only once nothing more is coming, where the end wait's did.
- `SessionTeardown_linger_lossy.cfg`: the same with any frame lost.
  Not exhausted: no error through 6.30 M distinct states at depth 21
  (7 workers, stopped after 30 min), 1.9 M still queued.
- With `LINGER = FALSE`: `SessionTeardown.cfg` gives the same
  669 778 distinct states as before, no error.
- `Mut_lingerconnect.cfg`: lossless, the lingering callee takes its session
  back up on a poll.  Violates `NoRevive` (8 states, above).
- `Mut_abortnow.cfg`: lossless, the caller's ABORT with its DISCONNECT out
  ends it at once.  It violates `Clean`: its next CALL is dropped by a
  callee still replying.
- `Mut_abortsilent.cfg`: lossless, the callee's ABORT ends it without
  keying its DISCONNECT.  It violates `Clean`: the caller is left to its
  watchdog (#218). The runner uses `-lncheck final` for this mutant:
  a periodic liveness check can find `Mutual` first on a slower run.
  Checking liveness at the end lets the safety counterexample appear
  consistently without weakening any property of the normal model.
- An ABORT while our DISCONNECT is on the air (#665): the model's keydowns are
  atomic, so its ABORT has always let that keydown finish ("M sends one
  DISCONNECT ... also when one is already out"), and the code, which cut it
  since #592, drifted from it; #665 brings the code back.  A second ABORT
  within 30 s cuts it at once (the operator's stop button): to the model that
  is one lost keydown, which the lossy configurations cover -- the peer then
  ends on its own silence, not on the frame.
- `Mut_ignorepattern.cfg`: the end waiting for the answer to its
  DISCONNECT does not take the pattern.  It violates `Clean`: it retries
  and times out.
- `ForeignPattern.cfg`: the code's rules, lossy, with another station's
  patterns heard (`FPAT`).  No error, 93 031 965 distinct states (65 320 897 before the callee's
  quiet exit, #745; 15 602 153 before the caller's owed
  ack, 8 403 333
  before the silence after an M_END, 3 621 957 before the caller's drain, 1 655 453 before the owed ack): keyed by the
  session, none is taken.  Safety only: unbounded foreign traffic keeps the
  queue full for ever, and `Mutual` fails on that, not on a rule.
- `Mut_unkeyed.cfg`: the same, with a pattern taken whatever session keyed
  it.  It violates `NoForeign`.  The code did this at first: the replying
  end cleared its seed before the reply went out, and in the harness the
  peer, still in the session, never detected it (3 runs of 3).
- `ForeignEnd.cfg`: the code's rules, lossy, with another station's M_END
  frames heard (`FEND`).  No error, 78 833 667 distinct states (54 701 195 before the callee's
  quiet exit, #745; 12 686 499 before the caller's owed
  ack, 6 850 643
  before the silence after an M_END, 2 956 247 before the caller's drain, 1 370 595 before the owed ack): seeded by its
  session, none is taken.  Safety only, as `ForeignPattern.cfg`.
- `Mut_unkeyedend.cfg`: the same, with an M_END taken whatever session sent
  it.  It violates `NoUnasked`.
- `Mut_endheld.cfg`: lossless, an M_END taken while the callee holds a last
  word the caller has not got (the rule as first merged).  It violates
  `NoLostWord`.
- `Mut_ackless.cfg`: lossless, the callee's application hangs up owing
  the ack of the caller's last word, and its DISCONNECT goes in that ack's
  slot (the rule before `car_owes_ack`).  It violates `Confirmed`: the
  caller replies to the DISCONNECT with its word unacknowledged.
- `Mut_mackless.cfg`: lossless, the caller's application hangs up owing
  the ack of the callee's last word, and its DISCONNECT goes at once (the
  rule before `car_owes_ack` covered the caller, #585).  It violates
  `SConfirmed` in 8 states: the callee replies to the DISCONNECT with its
  last word unacknowledged.
- `Mut_rearm.cfg`: lossless, a second DISCONNECT while the caller drains
  re-arms the drain (the rule before 2026-11-05).  It violates
  `Released`.
- `Mut_redialwait.cfg`: lossless, a CONNECT while the caller drains waits
  behind the drain, the old session keying on (the rule before
  2026-11-05).  It violates `Released`.
- `Mut_lostsilent.cfg`: lossy, the lost-peer watchdog ends the session at
  once and sends nothing, as before #648.  It violates `NoSilentEnd`: a peer
  that still hears us is not told, and sits in the session until its own
  watchdog (on air, 1.9.25 on a one-way path: 214 s more).
- `Mut_quietsilent.cfg`: lossy, the callee whose application hangs up
  with the caller quiet ends at once and sends nothing, as before.  It
  violates `NoSilentEnd`: a caller that still hears it is not told (on
  air, K7EK -> VE4KLM 2026-11-24: K7EK sent on 128 s, until its watchdog).
- `Mut_quietheard.cfg`: lossless, the callee's quiet exit taken while its
  caller is still heard, not only once it is silent.  It violates `Clean`:
  a teardown the caller was still answering ends on the callee's timer.
- `Mut_quietunkeyed.cfg`: lossy, the callee's quiet exit with its
  DISCONNECT not yet out ends it without keying it (what the end wait's
  give-up did, at 180 s, before #745).  It violates `NoSilentEnd`: a caller
  that still hears it is not told.
- `Mut_endsilence.cfg`: lossy, the caller ends on silence without having
  heard an M_END.  It violates `NoCut`: a fade in a live session, the
  callee's application still in it, ends the session.
- `Mut_staleteardown.cfg`: lossless, a CALL taken keeps the DISCONNECT the
  last session held back to drain.  It violates `NoInherited`.
- `Mut_skipreply.cfg`: lossless, an end owing the reply to its peer's
  DISCONNECT goes idle without keying it.  It violates `Clean`: the peer
  retries and times out.
- `Mut_anypattern.cfg`: a pattern ends an end in any state, not only one
  whose DISCONNECT is out.  No error, the same states as
  `SessionTeardown_lossy.cfg` (15 654 605; 11 077 245 before #648): as with the
  session-id check below, frames in order and timers longer than an
  exchange mean no pattern reaches an end that is not waiting for one.
  In the code the rule keeps the carousel's own patterns (not modelled
  here) from ending a session.
- `Mut_crossedsilent.cfg`: an ending end that hears the peer's DISCONNECT
  before its own went out ends without a reply.  The code did this before
  the crossed-DISCONNECT fix (car24).  It violates `Clean`, because the peer
  retries until it times out.
- `Mut_samecall.cfg`: an ending callee takes a CALL only from the callsign
  of the session being torn down, as the code did until 2026-10-16.  It
  violates `Answered`.  On air, a UUCP session's teardown lost the
  callee's answer, and the gateway's NNCP, calling as PU2UIT-3 where UUCP
  had called as PU2UIT, was ignored for the callee's 180 s end wait.
- `Mut_toldearly.cfg`: lossless, the caller's host is told DISCONNECTED
  when it hangs up, its session still up (1.9.22, before #493).  It
  violates `ToldAtEnd`.
- `Mut_aborttwice.cfg`: lossless, the end of an ABORTed session tells the
  host again (1.9.22).  It violates `ToldOnce`.
- `Mut_activeonly.cfg`: lossless, a host DISCONNECT answered at once
  whenever no session is active, its reply to the peer's DISCONNECT still
  to go.  It violates `ToldOnce`.
- `Race.cfg`: a witness, expected to fail `NoRace`: the race above is
  reached.  `SessionTeardown.cfg` checks `ToldOnce` through it.
- `Foreign.cfg`: another station's DISCONNECT with a matching 6-bit session
  id.  It violates `NoKill`.  This is a residual risk: 1 in 64 foreign
  DISCONNECTs heard ends the session.  A DISCONNECT seeded like the
  session's other frames would close it.

Two things the model showed:

- Between one pair of stations the session-id check is never what keeps
  sessions apart.  Frames arrive in order and the timers outlast an
  exchange, so no stale DISCONNECT reaches a later session, even one with
  the same id.  A mutant that dropped the check passed every property.  The
  check only filters other stations.
- After a teardown whose DISCONNECTs were all lost, the callee is still
  connected and dropped the caller's redial: `fsm_connected` had no
  `RX_CALL` case, and took the CALL only once its silence watchdog had
  ended the session, up to `ARQ_CAR_PEER_LOST_MS` (240 s) after the
  caller's last frame.  A delay, not a safety violation (`Mutual` holds).
  Since 2026-10-18 a connected station takes its peer's CALL
  (specs/connect, `NoDeafRedial`).  This spec kept the old rule until
  trace validation (below) caught the code taking the CALL, 2026-11-23.

## A late ACCEPT while listening (`LingerAccept.tla`)

A caller that gave up its CALL still owes a DISCONNECT to the station
answering it, one reply guard later. The same session id can also arrive
at a callee. It has no such reply slot, even if its timer is free because
the linger expired under a keyed answer. A CALL we take retires the old
outgoing attempt (`call_sends_done`), even after its fallback ends.

Each turn covers two matching late ACCEPTs and one bearing the wrong
called CRC. While the caller's answer is queued, a duplicate must not
schedule another one. The caller keeps TIMER_RETRY at the air deadline
(`timer = "air"`) across LISTEN OFF and ON. The model's `queued` observes
the TX worker, not a second FSM clock. A callee uses the same event for
a different purpose: listening for a repeated DISCONNECT. The caller
must not take it as such. TX_STARTED hands the hold to `tx_active`. A later
ACCEPT after completion can mean the callee missed our answer: the
caller owes another one. `CallerDone` also covers a missed TX_STARTED,
or the backstop if the send never keys. As for linger, this assumes a
queued keydown starts within its airtime plus a guard or not at all.

A callee has at most two linger slots. A poll has already passed
`car_linger_slot` (see turns); a linger answer sends and keys in one
step here. `TakeCall` skips an incoming call up to its return to plain
LISTENING. The model omits CRC collisions, station ID, new outgoing
attempts, unrelated TX and the timing of the backstop.

- `Mut_latekey` answers immediately with an occupied timer;
  `Mut_laterole` retains the outgoing attempt (`OnlyInSlot`).
- `Mut_laterearm` reuses a timer that expired under an answer
  (`NoRearm`); `Mut_latecancel` drops a poll's reserved slot (`KeepSlot`).
- `Mut_latedrop` also ignores the caller's late ACCEPT (`CallerReply`);
  `Mut_latetwice` keys on a duplicate during the guard (`OneReply`);
  `Mut_latepeer` ignores which station was called (`RightPeer`);
  `Mut_latequeue` rearms before TX_STARTED (`NoRearm`);
  `Mut_lateforget` treats toggling LISTEN as a queue flush (`KeepQueued`);
  `Mut_latefree` leaves it queued but frees the timer (`KeepTimer`).

## Trace validation: is the code one of the spec's behaviours?

    make -C tests teardown_trace
    TMPDIR=... specs/teardown/trace_check.sh 1 160              # each seed its own
    TMPDIR=... specs/teardown/trace_check.sh 201 210 0.5 M 2    # 50 % loss, M hangs up, 2 sessions

As specs/connect's (its README has the method): `tests/sim/teardown_trace`
runs the two real FSMs of the sim through a connect, a few bytes each way
and a hang-up -- the caller's or the callee's host DISCONNECT, both, or
either's ABORT -- with every frame lost with a probability, and the caller
calling again once with 2 sessions.  It writes what this spec sees of each
end: its state (the callee's ACCEPTING and its ACCEPT fallback are `conn`:
the connect, one step here, is specs/connect's; DISCONNECTED with the reply
to the peer's DISCONNECT still to key, `ARQ_TD_REPLYING`, is `reply`), its
session id, and whether a DISCONNECT is queued or sent (`arq_td_sent`,
read while ending). This includes a watchdog DISCONNECT. Queuing a
retry does not undo the first transmission (`MRetry`); this observation
does not measure key-up or completion on air. The trace also records
the caller's drain
(`ARQ_TD_DRAINING`, read while connected).  `TraceTeardown.tla` checks it.

Every CALL attempt has a comment after the trace with the number of rows
before the CALL, which ends actually entered CONNECTED, and the number of
rows before S's fallback expired (zero if it did not). These are not inputs
to the model. A redial can reuse the same id: count the CALLs, not unique
ids. S stays with its previous attempt until it accepts the next CALL.

TLC checks the **whole** trace. Exit 0 means strict matches with at least
one joined session per trace. A failed CALL where neither end joined can
match too, but is counted separately. Exit 1 means a rejection; 2 means
a tool or input error. Exit 3 means partial or absent teardown coverage.
A rejection takes precedence over a partial result. The script keeps
the full trace for either, including the metadata.

Seeds 1-160 matched. Of the 50 higher-loss traces below, 49 matched.
Across 342 attempts, both ends joined 315, neither joined 26, and only
M joined one. In `trace_check.sh 201 201 0.5 mabort 2` S never joined
the second call. Its ACCEPT fallback expired before M's watchdog fired.
The handshake model covers that order. Here the fallback projects to
`conn`, but a connected S cannot simply go idle on silence. TLC **rejects**
the strict trace after row 12 of 16. The script reports PARTIAL (exit 3):
only the 9 rows before the second CALL are credited. This requires the
mismatch exactly at the observed fallback expiry of a final caller-only
attempt. There is no general exception for going idle.

`sh specs/teardown/test_trace.sh` (Linux/glibc seeds) checks the attempt
counts and two controls: the first call alone matches, and a forged silent
end after both joined is rejected after row 4 of 5.

Historical results:

- The first runs rejected seeds 20 (31 % loss, the caller's ABORT, 2
  sessions) and 36 (36 % loss, the caller hangs up, 2 sessions): the caller
  left a session the callee was still in -- its CALLs or its DISCONNECTs
  all lost -- and called again, and the callee, still in the old session,
  took the new CALL.  The code does (`RX_CALL` in `fsm_connected` and
  `fsm_accepting`, since 2026-10-18); this spec had such a callee drop the
  CALL.  Added to `Takes`: the callee ends the session (`recall`, its host
  told as for any end) and answers.  `SessionTeardown.cfg` passes with the
  same 669 778 states (losslessly the caller never leaves a session the
  callee is in), and so does every other configuration, with the counts
  below unchanged: the lossy one (11 077 245) and the ABORT one (7 628 010)
  among them -- the states were reachable already, the transition was not.
  Every mutant fails as below; `Race.cfg` and `Foreign.cfg` are violated as
  they should be.
- With it, seeds 1-160 (each its own loss 0-39 %, hang-up and 1-2
  sessions): all 160 accepted; seeds 201-210 at 50 % loss with 2 sessions,
  for each of M, S, both, M's ABORT and S's ABORT: all 50 accepted.

Not read yet: the frames on their way, the last words and the host's
notices (`told`, `ToldOnce`), which the sim's callbacks could report.

## The station ID, outside the session (`IdIdle.tla`, `EndId.tla`, #754)

Step 2 of [STATION-ID-PLAN.md](../../datalink_arq/STATION-ID-PLAN.md).  **Not
in the code yet**; this is the rule the code is to follow.  The ID is a keydown
of its own, sent only by a station with no session, so `SessionTeardown.tla`
and `specs/turns` are unchanged.

### `IdIdle.tla`: an ID only with no session

One station, and a channel on which anything may be keyed at any time, so what
holds does not depend on the peer.  A tick is 500 ms.  The rules:

- An ID is owed when a session ends, and at the host's CONNECT if none is owed
  yet.  A CONNECT that comes when the station is idle, or during a teardown or a
  linger, is held until the station has no session and the ID is out or
  dropped.  The teardown or the linger runs to its end meanwhile, so one ID ends
  the last session and starts the new call.  A CONNECT while the station
  answers another's CALL ends the answer at once (the host's hang-up path),
  then the ID, then the call.
- A CALL answered with no CONNECT held drops an ID still owed; the ID owed at
  that session's end covers it.
- It is keyed only once the ARQ has finished: no retry left, no reply owed, no
  linger, no ACCEPT fallback.
- It is keyed after `W` = **5 s** with nothing sensed, never over a signal.
  Still owed after `Drop`, it is dropped.
- From a session's end the host is held until the ID is out or dropped.

**Why 5 s of quiet.**  A CALL on MFSK decodes up to 4.5 s after its end.  An ID
keyed before that is on the air as the session begins, which the rule forbids
and which delays the ACCEPT.  It is the wait a held CALL already makes
(`ARQ_CALL_DECODE_WAIT_MS`).

Properties: `OnlyIdle`, an ID is on the air only from a station with no
session; `NoCarry`, an ID owed from a session is never carried into the next
one, ours or answered; `NoWaitAnswer`, a CONNECT never waits for another
station's CALL to be answered; `HostWaits`, the radio is not retuned from a session's end until the
ID is out or dropped; `NeverOver`, never keyed over a sensed signal; `InTime`,
out or dropped once `Drop` is reached; `Released` and `Placed` (liveness), the
host and its CONNECT are let go.

- `IdIdle.cfg`: no error (20 112 distinct states, `Drop` = 10 s; 108 312 with 60 s).
- `Mut_idearly.cfg`: 3.5 s of quiet.  Violates `OnlyIdle`: the CALL decodes
  during the ID.  4 s passes, by the tick's rounding.
- `Mut_idtail.cfg`: keyed before the ARQ has finished.  Violates `OnlyIdle`.
- `Mut_idcallnow.cfg`: the CONNECT does not wait for the ID.  Violates
  `NoCarry`: the call starts with the last session's ID still owed.  Without
  `NoCarry` it violates `OnlyIdle` too, the ID on the air as the call starts.
- `Mut_idcarry.cfg`: a CONNECT during a teardown or a linger goes to the ARQ at
  once, as today, and the ID owed is sent after that call.  Violates
  `NoCarry`.
- `Mut_idkeep.cfg`: a CALL answered keeps the ID owed from the last session.
  Violates `NoCarry`.
- `Mut_idwaitans.cfg`: a CONNECT while answering a CALL is held until the
  answer ends.  Violates `NoWaitAnswer`.
- `Mut_idcap.cfg`: after `Drop` it is keyed over the signal, as a station
  message is (`ARQ_CHANNEL_DEFER_MAX`).  Violates `NeverOver`.
- `Mut_idnodrop.cfg`: never dropped.  Violates `InTime`.
- `Mut_idnohold.cfg`: the host is not held.  Violates `HostWaits`.
- `IdIdle_overlap.cfg`: expected to fail, harmless.  Another station may start
  during the ID, or too soon before it to be sensed (1 s, an assumption).

Not modelled: a CALL decoded without ever being sensed; a host that sends
`LISTEN OFF` although held (the plan: the ID is dropped); and a CONNECT in a
session that is not ending.

### `EndId.tla`: whether the two end-of-session IDs come out clean

Two stations, a tick of 250 ms.  Nothing here can break a session: both ends
are out of it, or the one still in it is retrying a DISCONNECT that no longer
matters.  The model only sets the second wait: the **caller** keys its ID 5 s
after its session ended, the **callee** 8 s after, so it hears the caller's and
goes 5 s after that.

- `EndId.cfg` (the caller ends the session), `EndId_callee.cfg` (the callee
  does), `EndId_mfsk.cfg` and `EndId_mfsk500.cfg` (the DISCONNECT on the MFSK
  floor), each end hearing the other: `NoOverlap` holds.
- `Mut_idsamewait.cfg`: both wait 5 s.  Violates `NoOverlap`: the IDs cover each
  other every time.  Swept in `EndId.cfg`, the callee's wait needs 7.5 s.
- `EndId_retry.cfg`: expected to fail, harmless.  The caller misses the ACK
  pattern, and the callee's ID meets its DISCONNECT retry.  The callee
  would not have answered that retry anyway.
- `EndId_lossy.cfg`: expected to fail, harmless.  After lost frames the two IDs
  can also meet (`IdsApart`), and either may be garbled.

Give each TLC run its own `-metadir`.

## What is acknowledged after a hang-up: `HangupAck.tla`

An end whose application has hung up stays in the session until its own
data has drained.  Up to 1.9.29 it went on taking in the peer's blocks,
dropped the bytes, and acknowledged them: the peer's host saw `BUFFER 0`
for data nobody had read.  Now it takes in none (`take_pieces`), and its
polls report a block held out of order, never to be read, as missing
(`fill_poll`).  What the application did get is still acknowledged.  A
caller that hears the callee's M_END stops sending (`has_data`): the
M_END named all that was read, and the caller's repeats took the turns of
the callee's own last data.

One direction, `N` blocks arriving whole and in any order, reports that may
be lost or cross the hang-up.  `BufferZero`: `BUFFER 0` in a live session
means every block was read.  `NoLateAck`: a report keyed after the hang-up
retires no unread block.  `OldAcked`: it still names every block that was
read.  `StopSafe`: a sender that stopped knows of all of those.  `Ends`:
the session's end does not wait for the peer's data (#795).

`Mut_huptake` (the old rule) breaks `BufferZero`, and `Mut_huptakelate`,
the same rule, `NoLateAck`.  `Mut_hupheld` (blocks held out of order still
reported) breaks `NoLateAck`, `Mut_hupmute` and `Mut_hupmutestop` (nothing
reported at all) `OldAcked` and `StopSafe`, `Mut_hupwait` (the DISCONNECT
waits for the peer's data) `Ends`.

A block above a missing one may be acknowledged before the hang-up and
never read.  `BUFFER` stays above 0 then: the missing one is never
acknowledged.  Not modelled: turns, timers, partly received blocks (their
bytes already read stay unconfirmed), and which end hung up.  A caller that
hangs up says so only in its last ack, so its callee is not told to stop.

## The caller's DISCONNECT heard again: `RepeatEnd.tla`

The callee answers the caller's DISCONNECT with one ACK pattern and goes
back to LISTENING.  That pattern lost, the caller sends its DISCONNECT
again; the callee answers again, for 60 s (`await_repeat`).

Two sessions with the same id on the air, four stations that all hear each
other, any reception lost.  `Bounded`: a caller's DISCONNECT gets at most
one answer from each callee, and an answer gets none.  `OwnEnd`: a caller
ends "answered" only once its own callee has heard it.  `NoFalseAck`: a
caller still in its session never takes such an answer for the ACK of its
round.  `Ends`: every caller that hangs up ends.

- `RepeatEnd.cfg`: the code's rule, no error.
- `RepeatEnd_reached.cfg`: expected to fail (`NeverRepeated`): a caller whose
  first answer was lost ends answered.  `Mut_repsilent` (the rule before)
  never reaches it.
- `Mut_repframe`: the answer is a DISCONNECT frame, and the two callees
  answer each other for ever (`Bounded`).
- `Mut_repunkeyed`: the answer is not keyed by its session (`OwnEnd`).
- `Mut_repanyend`: a repeat is answered whatever ended the session
  (`NoFalseAck`): the caller may still be in it.

`SessionTeardown.tla` has the answer too, over redials.  Not modelled: time
(the 60 s and the reply guard).  `NoFalseAck` leaves out a callee that the
other session's DISCONNECT ended while its own caller went on, which the
plain CRC allows with or without this rule (`Foreign.cfg`).

### A new CALL, or the end of the wait: `RepeatGuard.tla`

The callee has the old session's seed back from the repeat until its answer
is out.  A CALL taken meanwhile drops it: ACCEPTING reads a seed as "my
ACCEPT is out", and a frame then connects (`BeforeConnected`, `FreshCall`;
`Mut_keepold`).  A repeat queued behind the wait's end is not answered,
though the event loop handles frames before a timer that is due (`InTime`;
`Mut_lateanswer`).  `RepeatGuard_reached.cfg` is a witness, expected to fail:
the new call does connect.
