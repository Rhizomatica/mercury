------------------------------ MODULE RepeatEnd ------------------------------
(***************************************************************************)
(* A caller's DISCONNECT heard again by a station back in LISTENING, as    *)
(* datalink_arq/arq_fsm.c answers it (await_repeat).                       *)
(*                                                                         *)
(* Two sessions with the same id on the air (6 random bits), each with its *)
(* caller and its callee, all four stations within range of each other.    *)
(* A DISCONNECT has a plain CRC and only that id; the answer, an ACK       *)
(* pattern, is keyed by its session's seed.  Any reception may fail, at    *)
(* any station on its own.                                                 *)
(*                                                                         *)
(*   Bounded  -- a DISCONNECT of a caller's gets at most one answer from   *)
(*              each callee, and no answer gets one: nothing goes on for   *)
(*              ever.                                                      *)
(*   OwnEnd   -- a caller ends "answered" only on its own callee's answer, *)
(*              given once that callee had heard a DISCONNECT.             *)
(*   NoFalseAck -- a caller still in its session never takes an answer     *)
(*              for the ACK of its round.  Not where the other session's  *)
(*              DISCONNECT ended its callee: that is the plain CRC's,     *)
(*              with or without the repeat (SessionTeardown, Foreign.cfg). *)
(*   Ends     -- every caller that hangs up ends.                          *)
(***************************************************************************)
EXTENDS Integers, FiniteSets
CONSTANTS R,       \* DISCONNECT retries
          Mutant   \* "none", or one rule broken:
                   \*   "silent":  a repeat is not answered (before)
                   \*   "frame":   a repeat is answered with a DISCONNECT
                   \*   "unkeyed": the answer is not the session's
                   \*   "anyend":  a repeat is answered whatever ended the
                   \*              session, the caller perhaps still in it
S == {1, 2}
VARIABLES
    c,      \* [S -> {"conn", "ending", "answered", "timeout"}]: the callers
    n,      \* [S -> 0..R+1]: DISCONNECTs each caller has sent
    e,      \* [S -> {"conn", "idle"}]: the callees
    wait,   \* [S -> BOOLEAN]: the callee waits for a repeat
    owed,   \* [S -> BOOLEAN]: the callee's answer still to key
    heard,  \* [S -> BOOLEAN]: ghost, the callee has heard a DISCONNECT
    ans,    \* [S -> Nat]: ghost, answers keyed to a repeat (bounded for TLC)
    killed, \* [S -> BOOLEAN]: ghost, the other session's DISCONNECT ended the callee's
    fack    \* ghost: a caller in its session took an answer as an ACK
vars == <<c, n, e, wait, owed, heard, ans, killed, fack>>
Sent == n[1] + n[2]

Init == /\ c = [s \in S |-> "conn"] /\ n = [s \in S |-> 0] /\ e = [s \in S |-> "conn"]
        /\ wait = [s \in S |-> FALSE] /\ owed = [s \in S |-> FALSE]
        /\ heard = [s \in S |-> FALSE] /\ ans = [s \in S |-> 0] /\ fack = FALSE /\ killed = [s \in S |-> FALSE]

HangUp(s) == /\ c[s] = "conn" /\ c' = [c EXCEPT ![s] = "ending"]
             /\ UNCHANGED <<n, e, wait, owed, heard, ans, killed, fack>>
\* The callee gone without its caller's DISCONNECT (its host's ABORT, the
\* watchdog): no wait for a repeat.
Leave(s) == /\ e[s] = "conn" /\ ~owed[s] /\ e' = [e EXCEPT ![s] = "idle"]
            /\ wait' = [wait EXCEPT ![s] = Mutant = "anyend"]
            /\ UNCHANGED <<c, n, owed, heard, ans, killed, fack>>
\* A DISCONNECT on the air, heard by the callees in H.
Takes(s) == ~owed[s] /\ (e[s] = "conn" \/ (wait[s] /\ Mutant # "silent"))
OnAir(H, by) == /\ owed' = [s \in S |-> owed[s] \/ (s \in H /\ Takes(s))]
            /\ heard' = [s \in S |-> heard[s] \/ (s \in H /\ Takes(s))]
            /\ killed' = [s \in S |-> killed[s] \/ (s \in H /\ s # by /\ e[s] = "conn" /\ Takes(s))]
Quiet == \A s \in S : ~owed[s]
Disc(s) == /\ c[s] = "ending" /\ n[s] <= R /\ Quiet
           /\ n' = [n EXCEPT ![s] = @ + 1]
           /\ \E H \in SUBSET S : OnAir(H, s)
           /\ UNCHANGED <<c, e, wait, ans, fack>>
TimeOut(s) == /\ c[s] = "ending" /\ n[s] = R + 1 /\ Quiet
              /\ c' = [c EXCEPT ![s] = "timeout"]
              /\ UNCHANGED <<n, e, wait, owed, heard, ans, killed, fack>>
\* The answer: the first one ends the callee's session.
Answer(s) ==
    /\ owed[s] /\ e' = [e EXCEPT ![s] = "idle"] /\ wait' = [wait EXCEPT ![s] = TRUE]
    /\ ans[s] <= 2 * (R + 1) /\ ans' = [ans EXCEPT ![s] = @ + 1]
    /\ IF e[s] = "idle" /\ Mutant = "frame"
       THEN /\ \E H \in SUBSET (S \ {s}) :
                 /\ owed' = [x \in S |-> x # s /\ (owed[x] \/ (x \in H /\ Takes(x)))]
                 /\ heard' = [x \in S |-> heard[x] \/ (x \in H /\ Takes(x))]
            /\ UNCHANGED <<c, fack>>
       ELSE /\ owed' = [owed EXCEPT ![s] = FALSE] /\ UNCHANGED heard
            /\ \E H \in SUBSET S :
                 LET for == {x \in H : x = s \/ Mutant = "unkeyed"} IN
                 /\ c' = [x \in S |-> IF x \in for /\ c[x] = "ending" /\ n[x] > 0 THEN "answered" ELSE c[x]]
                 /\ fack' = (fack \/ \E x \in for : c[x] = "conn" /\ ~killed[x])
    /\ UNCHANGED <<n, killed>>
\* A CALL, a CONNECT, a LISTEN OFF, or its time: the wait is over.
MoveOn(s) == /\ wait[s] /\ ~owed[s] /\ wait' = [wait EXCEPT ![s] = FALSE]
             /\ UNCHANGED <<c, n, e, owed, heard, ans, killed, fack>>
Next == \E s \in S : HangUp(s) \/ Leave(s) \/ Disc(s) \/ TimeOut(s) \/ Answer(s) \/ MoveOn(s)
Spec == Init /\ [][Next]_vars /\ \A s \in S : WF_vars(Disc(s)) /\ WF_vars(TimeOut(s)) /\ WF_vars(Answer(s))

TypeOK == /\ c \in [S -> {"conn", "ending", "answered", "timeout"}] /\ n \in [S -> 0 .. R + 1]
          /\ e \in [S -> {"conn", "idle"}] /\ wait \in [S -> BOOLEAN] /\ owed \in [S -> BOOLEAN]
Bounded == \A s \in S : ans[s] + (IF owed[s] THEN 1 ELSE 0) <= Sent
OwnEnd == \A s \in S : c[s] = "answered" => heard[s]
NoFalseAck == ~fack
Ends == \A s \in S : (c[s] = "ending") ~> (c[s] \in {"answered", "timeout"})
\* A witness, expected to fail (RepeatEnd_reached.cfg): a caller whose first
\* answer was lost ends answered.  With "silent" it holds: never reached.
NeverRepeated == \A s \in S : ~(c[s] = "answered" /\ ans[s] >= 2)
=============================================================================
