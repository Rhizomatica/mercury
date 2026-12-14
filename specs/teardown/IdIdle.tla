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
(*   The station's ARQ (s) is "idle"; in a session, from the first CALL or *)
(*   ACCEPT to the end of its DISCONNECT retries ("ses"); or over for the  *)
(*   host but not finished ("tail": the reply to the peer's DISCONNECT, a  *)
(*   callee's linger, an ACCEPT fallback).  The ID changes none of these.  *)
(*                                                                         *)
(*   An ID is owed at the host's CONNECT, if the station is idle then: the *)
(*   CONNECT is held, the ARQ not yet told, until the ID is out or         *)
(*   dropped.  One is owed at the end of a session.  A CONNECT that comes  *)
(*   in "ses" or "tail" is the ARQ's, as today, with no ID before it; the  *)
(*   ID owed stays owed until that call is over.                           *)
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
          tuned    \* the radio is still on the session's frequency
vars == <<s, owed, conn, id, wait, quiet, env, deaf, call, held, tuned>>

Sensed == env >= Acq
Init == /\ s = "idle" /\ owed = "no" /\ conn = FALSE /\ id = 0 /\ wait = 0
        /\ quiet = W /\ env = 0 /\ deaf = FALSE /\ call = 0
        /\ held = FALSE /\ tuned = TRUE

Holds == Mutant # "nohold"
MayKey == \/ s = "idle" /\ quiet >= W /\ ~Sensed
          \/ Mutant = "tail" /\ s = "tail" /\ ~Sensed
          \/ Mutant = "cap" /\ s = "idle" /\ wait >= Drop

\* --- The host and the ARQ: in no time, between two ticks. ---
\* CONNECT, the station idle: an ID first.  With one owed already, that one.
Connect ==
    /\ s = "idle" /\ ~conn
    /\ IF Mutant = "callnow"
       THEN /\ s' = "ses" /\ owed' = (IF owed = "no" THEN "call" ELSE owed)
            /\ held' = FALSE /\ UNCHANGED <<conn, wait>>
       ELSE /\ conn' = TRUE /\ UNCHANGED <<s, held>>
            /\ IF owed = "no" /\ id = 0 THEN owed' = "call" /\ wait' = 0
                                       ELSE UNCHANGED <<owed, wait>>
    /\ UNCHANGED <<id, quiet, env, deaf, call, tuned>>
\* The host hangs up before the CALL has gone.
Cancel ==
    /\ conn /\ conn' = FALSE
    /\ owed' = (IF owed = "call" THEN "no" ELSE owed)
    /\ UNCHANGED <<s, id, wait, quiet, env, deaf, call, held, tuned>>
\* The ID is out or dropped: the CONNECT goes to the ARQ, which calls.
Place ==
    /\ conn /\ s = "idle" /\ owed = "no" /\ id = 0
    /\ conn' = FALSE /\ s' = "ses"
    /\ UNCHANGED <<owed, id, wait, quiet, env, deaf, call, held, tuned>>
\* The session ends, at once or into a tail; a redial in either is the ARQ's.
End ==
    /\ s = "ses" /\ s' \in {"idle", "tail"} /\ owed' = "end" /\ wait' = 0
    /\ held' = Holds /\ tuned' = TRUE /\ quiet' = 0
    /\ UNCHANGED <<conn, id, env, deaf, call>>
TailEnds ==
    /\ s = "tail" /\ s' = "idle" /\ quiet' = 0 /\ wait' = 0
    /\ UNCHANGED <<owed, conn, id, env, deaf, call, held, tuned>>
Redial ==
    /\ s = "tail" /\ s' = "ses" /\ held' = FALSE
    /\ UNCHANGED <<owed, conn, id, wait, quiet, env, deaf, call, tuned>>
\* The host retunes, if it is not held.
Hop ==
    /\ s # "ses" /\ ~held /\ tuned /\ tuned' = FALSE
    /\ UNCHANGED <<s, owed, conn, id, wait, quiet, env, deaf, call, held>>

\* --- A tick. ---
\* A CALL decodes: the ARQ answers it, whatever the ID is doing.  A CONNECT
\* held goes to the ARQ with it, as one that came now would.
Answers == call = 1 /\ s # "ses"
Keys    == id = 0 /\ owed # "no" /\ MayKey /\ ~Answers
Drops   == /\ id = 0 /\ owed # "no" /\ s = "idle" /\ wait >= Drop /\ ~Keys
           /\ ~Answers /\ Mutant # "nodrop"
Us ==
    /\ s'    = IF Answers THEN "ses" ELSE s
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

Next == Tick \/ Connect \/ Cancel \/ Place \/ End \/ TailEnds \/ Redial \/ Hop
Spec == /\ Init /\ [][Next]_vars /\ WF_vars(Tick) /\ WF_vars(Place)
        /\ WF_vars(End) /\ WF_vars(TailEnds)

TypeOK == /\ s \in {"idle", "ses", "tail"} /\ owed \in {"no", "call", "end"}
          /\ conn \in BOOLEAN /\ id \in 0 .. Li /\ wait \in 0 .. Drop
          /\ quiet \in 0 .. W /\ env \in 0 .. Acq /\ deaf \in BOOLEAN
          /\ call \in 0 .. D /\ held \in BOOLEAN /\ tuned \in BOOLEAN
\* The rule: an ID is on the air only from a station with no session.
OnlyIdle == id > 0 => s = "idle"
\* From a session's end the radio stays where it is until that ID has gone.
HostWaits == s = "idle" /\ (owed = "end" \/ held) => tuned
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
