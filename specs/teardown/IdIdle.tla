------------------------------- MODULE IdIdle -------------------------------
(***************************************************************************)
(* When a station may key its station ID (#754, step 2 of                  *)
(* datalink_arq/STATION-ID-PLAN.md): alone, and only with no session.  Not *)
(* in the code yet: this is the rule the code is to follow.                *)
(*                                                                         *)
(* One station, and a channel on which anything may be keyed at any time:  *)
(* the old peer's futile retry, a CALL for us, a stranger.  So what holds   *)
(* here holds whatever the peer does.  A tick is 500 ms.                   *)
(*                                                                         *)
(*   The station's ARQ (s) is "idle"; in a session ("ses", from the first  *)
(*   CALL or ACCEPT); ending it ("td": a drain, the DISCONNECT and its      *)
(*   retries); or over for the host but not finished ("tail": the reply to *)
(*   the peer's DISCONNECT, a callee's linger, an ACCEPT fallback).  The   *)
(*   ID changes none of these.                                             *)
(*                                                                         *)
(*   One ID is owed at the end of a session, and one at the host's CONNECT *)
(*   if none is owed yet.  A CONNECT in "idle", "td" or "tail" is held,    *)
(*   the ARQ not told, until the station is idle and the ID out or         *)
(*   dropped: the teardown or the linger runs to its end as if no CONNECT  *)
(*   had come.  So one ID ends the last session and starts the new call,   *)
(*   and none is carried into a call of ours (Rafael, #791).               *)
(*                                                                         *)
(*   The ID is keyed once the station is idle and has sensed nothing for   *)
(*   W.  W covers the decode of a CALL that has just ended (up to D, on    *)
(*   MFSK): keyed sooner, the ID is on the air as the session begins.      *)
(*   Still owed after Drop, it is dropped.  Never over a sensed signal.    *)
(*                                                                         *)
(*   From a session's end the host is held (PENDING) until the ID is out   *)
(*   or dropped.  A held host does not retune.                             *)
(*                                                                         *)
(* Not modelled: a decoder that reads a CALL it never sensed; a host that  *)
(* sends LISTEN OFF although held (the plan: the ID owed is dropped).      *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Li,      \* the ID's keydown
          Acq,     \* a keydown is sensed this long after it starts
          D,       \* latest decode of a CALL past its end
          W,       \* quiet before the ID
          Drop,    \* the ID is dropped this long after the station is idle
          Mutant   \* "none", or one rule broken:
                   \*   "tail":    the ID may go before the ARQ has finished
                   \*   "callnow": the CONNECT does not wait for the ID
                   \*   "cap":     after Drop the ID goes over the signal, as a
                   \*              station message does (ARQ_CHANNEL_DEFER_MAX)
                   \*   "nodrop":  it is never dropped
                   \*   "nohold":  the host is not held for it
                   \*   "carry":   a CONNECT in "td" or "tail" goes to the ARQ at
                   \*              once, the ID owed carried past the call

VARIABLES s,       \* the ARQ: "idle", "ses", "tail"
          owed,    \* an ID is owed: "no", "call" (before a CALL), "end"
          conn,    \* a CONNECT of the host's is held behind the ID
          id,      \* 0: not keyed; else ticks of the ID left
          wait,    \* ticks idle with the ID owed
          quiet,   \* ticks since the last sensed keydown ended, up to W
          env,     \* 0: the channel is free of others; else ticks into a
                   \*   keydown of theirs, up to Acq
          deaf,    \* we were keyed during it: it does not decode
          call,    \* a CALL for us decodes in this many ticks; 0: none
          held,    \* the host is held for the ID
          tuned,   \* the radio is still on the session's frequency
          ours     \* the session was our call (a CONNECT), not a CALL answered
vars == <<s, owed, conn, id, wait, quiet, env, deaf, call, held, tuned, ours>>

Sensed == env >= Acq
Init == /\ s = "idle" /\ owed = "no" /\ conn = FALSE /\ id = 0 /\ wait = 0
        /\ quiet = W /\ env = 0 /\ deaf = FALSE /\ call = 0
        /\ held = FALSE /\ tuned = TRUE /\ ours = FALSE

Holds == Mutant # "nohold"
MayKey == \/ s = "idle" /\ quiet >= W /\ ~Sensed
          \/ Mutant = "tail" /\ s = "tail" /\ ~Sensed
          \/ Mutant = "cap" /\ s = "idle" /\ wait >= Drop

\* --- The host and the ARQ: in no time, between two ticks. ---
\* CONNECT, the station idle or ending a session: held, and an ID first.
\* With one owed already, that one.
Connect ==
    /\ s # "ses" /\ ~conn
    /\ CASE Mutant = "callnow" /\ s = "idle" ->
              /\ s' = "ses" /\ ours' = TRUE /\ held' = FALSE
              /\ owed' = (IF owed = "no" THEN "call" ELSE owed)
              /\ UNCHANGED <<conn, wait>>
         [] Mutant = "carry" /\ s # "idle" ->
              /\ s' = "ses" /\ ours' = TRUE /\ held' = FALSE
              /\ UNCHANGED <<owed, conn, wait>>
         [] OTHER ->
              /\ conn' = TRUE /\ UNCHANGED <<s, held, ours>>
              /\ IF owed = "no" /\ id = 0 THEN owed' = "call" /\ wait' = 0
                                         ELSE UNCHANGED <<owed, wait>>
    /\ UNCHANGED <<id, quiet, env, deaf, call, tuned>>
\* The host hangs up before the CALL has gone.
Cancel ==
    /\ conn /\ conn' = FALSE
    /\ owed' = (IF owed = "call" THEN "no" ELSE owed)
    /\ UNCHANGED <<s, id, wait, quiet, env, deaf, call, held, tuned, ours>>
\* The ID is out or dropped: the CONNECT goes to the ARQ, which calls.
Place ==
    /\ conn /\ s = "idle" /\ owed = "no" /\ id = 0
    /\ conn' = FALSE /\ s' = "ses" /\ ours' = TRUE
    /\ UNCHANGED <<owed, id, wait, quiet, env, deaf, call, held, tuned>>
\* The session ends: the host is told, and held for the ID.  Its teardown
\* then finishes, at once or into a tail.
End ==
    /\ s = "ses" /\ s' = "td" /\ owed' = "end" /\ wait' = 0
    /\ held' = Holds /\ tuned' = TRUE
    /\ UNCHANGED <<conn, id, quiet, env, deaf, call, ours>>
TdEnds ==
    /\ s = "td" /\ s' \in {"idle", "tail"} /\ quiet' = 0 /\ wait' = 0
    /\ UNCHANGED <<owed, conn, id, env, deaf, call, held, tuned, ours>>
TailEnds ==
    /\ s = "tail" /\ s' = "idle" /\ quiet' = 0 /\ wait' = 0
    /\ UNCHANGED <<owed, conn, id, env, deaf, call, held, tuned, ours>>
\* The host retunes, if it is not held.
Hop ==
    /\ s # "ses" /\ ~held /\ tuned /\ tuned' = FALSE
    /\ UNCHANGED <<s, owed, conn, id, wait, quiet, env, deaf, call, held, ours>>

\* --- A tick. ---
\* A CALL decodes: the ARQ answers it, whatever the ID is doing (in "td" it
\* ends the teardown and takes the CALL, as fsm_disconnecting does).  A
\* CONNECT held goes to the ARQ with it, as one that came now would.
Answers == call = 1 /\ s # "ses"
Keys    == id = 0 /\ owed # "no" /\ MayKey /\ ~Answers
Drops   == /\ id = 0 /\ owed # "no" /\ s = "idle" /\ wait >= Drop /\ ~Keys
           /\ ~Answers /\ Mutant # "nodrop"
Us ==
    /\ s'    = IF Answers THEN "ses" ELSE s
    /\ ours' = (ours /\ ~Answers)
    /\ conn' = (conn /\ ~Answers)
    /\ owed' = IF Keys \/ Drops \/ (Answers /\ owed = "call") THEN "no" ELSE owed
    /\ id'   = IF Keys THEN Li ELSE IF id > 0 THEN id - 1 ELSE 0
    /\ held' = (held /\ ~Answers /\ ~Drops /\ id # 1)
    /\ wait' = IF owed' # "no" /\ s' = "idle" /\ wait < Drop THEN wait + 1
               ELSE IF owed' = "no" THEN 0 ELSE wait
Channel ==
    /\ env' \in (IF env = 0 THEN {0, 1}
                 ELSE {0, IF env < Acq THEN env + 1 ELSE env})
    /\ deaf' = (env' > 0 /\ ((env > 0 /\ deaf) \/ id' > 0))
    /\ IF call > 0 THEN call' = call - 1
       ELSE IF Sensed /\ env' = 0 /\ ~deaf /\ id' = 0
            THEN call' \in 0 .. D ELSE call' = 0
    /\ quiet' = IF Sensed THEN 0 ELSE IF quiet < W THEN quiet + 1 ELSE W
Tick == Us /\ Channel /\ UNCHANGED tuned

Next == Tick \/ Connect \/ Cancel \/ Place \/ End \/ TdEnds \/ TailEnds \/ Hop
Spec == /\ Init /\ [][Next]_vars /\ WF_vars(Tick) /\ WF_vars(Place)
        /\ WF_vars(End) /\ WF_vars(TdEnds) /\ WF_vars(TailEnds)

TypeOK == /\ s \in {"idle", "ses", "td", "tail"} /\ owed \in {"no", "call", "end"}
          /\ conn \in BOOLEAN /\ id \in 0 .. Li /\ wait \in 0 .. Drop
          /\ quiet \in 0 .. W /\ env \in 0 .. Acq /\ deaf \in BOOLEAN
          /\ call \in 0 .. D /\ held \in BOOLEAN /\ tuned \in BOOLEAN
          /\ ours \in BOOLEAN
\* The rule: an ID is on the air only from a station with no session.
OnlyIdle == id > 0 => s = "idle"
\* From a session's end the radio stays where it is until that ID has gone.
HostWaits == s = "idle" /\ (owed = "end" \/ held) => tuned
\* An ID owed from a session is never carried into a call of ours.
NoCarry == ~(s = "ses" /\ ours /\ owed = "end")
\* Never keyed over a signal sensed.
NeverOver == [][id = 0 /\ id' > 0 => ~Sensed]_vars
\* Owed for Drop, the ID goes or is dropped in the next tick, or a CALL is
\* answered: no channel, however busy, holds it longer.
InTime == [][Tick /\ s = "idle" /\ owed # "no" /\ wait >= Drop
             => owed' = "no" \/ s' # "idle"]_vars
\* So the host, and its CONNECT, are let go.
Released == held ~> ~held
Placed   == conn ~> ~conn
\* Weaker, and violated: nobody else is keyed during the ID (README).
NoOverlap == ~(id > 0 /\ env > 0)
=============================================================================
