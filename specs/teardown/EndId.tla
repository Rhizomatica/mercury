-------------------------------- MODULE EndId --------------------------------
(***************************************************************************)
(* When each station keys its end-of-session station ID (#754, step 2 of  *)
(* datalink_arq/STATION-ID-PLAN.md).  Not in the code yet: this is the     *)
(* rule the code is to follow.                                             *)
(*                                                                         *)
(* SessionTeardown.tla says which frames end a session; its time is       *)
(* abstract, so it cannot say whether an ID keyed after the end meets one *)
(* of them.  This model has the clock.  A tick is 250 ms.                  *)
(*                                                                         *)
(*   A ends the session: it keys its DISCONNECT (Ld), and, unanswered,    *)
(*   again up to R times, each a gap GR after the last one's end (the     *)
(*   retry timer, or the answer slot it keeps clear if that is later:     *)
(*   car_disconnect_must_wait).  Its answer heard, it keys its ID (if it  *)
(*   has one to send) within GI.  Never answered, it keys it where one    *)
(*   more retry would go, GR after its last DISCONNECT: at the floor its  *)
(*   retry timer gives up (GE) with B's answer still to come.              *)
(*   B decodes a DISCONNECT up to D after its end, or misses it.  It       *)
(*   answers the first it decodes with an ACK pattern, a guard later, and *)
(*   is then out of the session: it answers no later one (fsm_listening   *)
(*   drops it).  If its own DISCONNECT was already out ("crossed"), it    *)
(*   takes A's as the answer and ends with no pattern at all              *)
(*   (disconnect_answered), and A, if it missed B's, goes on retrying.    *)
(*                                                                         *)
(* B's rule.  It keys its ID once it has heard nothing for W, counted from *)
(* the end of the last keydown it sensed, decoded or not; or a guard after *)
(* it decodes A's ID, which is A's last word.  Never over a keydown it     *)
(* senses.  A keydown is sensed from Acq after it starts (SENSE).          *)
(*                                                                         *)
(* A is not assumed to hear B: it has perhaps just missed B's pattern.  So *)
(* only B's rule keeps the two apart, and A's own listening before it keys *)
(* is margin the model does not count.                                     *)
(*                                                                         *)
(* Safety:   NoOverlap -- A and B are never both keyed.                   *)
(* Liveness: Identified -- once out of the session, B sends its ID.        *)
(*                                                                         *)
(* Not modelled: the host retuning the radio before B's ID (README), a     *)
(* redial or another station's CALL, and a session B leaves with no        *)
(* DISCONNECT heard (its watchdog, its linger).                            *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Ld,          \* A's DISCONNECT keydown
          Li,          \* an ID keydown
          Lp,          \* B's ACK pattern keydown
          Tg,          \* B's reply guard
          D,           \* B's latest decode of A's DISCONNECT past its end
          Acq,         \* a keydown is sensed this long after it starts
          R,           \* DISCONNECT retries, at most
          GRlo, GRhi,  \* end of one DISCONNECT to the start of the next
          GE,          \* end of the last one to A's give-up, at the earliest
          GI,          \* A's answer heard to the start of its ID, at most
          W,           \* B's wait
          Cap,         \* mutant "cap": held this long over a keydown, B keys
          SENSE,       \* B senses A's keydowns (FALSE: it hears no more of A)
          Mutant       \* "none", or one rule broken:
                       \*   "now":        B keys its ID a guard after its pattern
                       \*   "crossednow": B, crossed, keys it a guard after A's
                       \*                 DISCONNECT, as if A had answered
                       \*   "giveup":     A, never answered, keys its ID as its
                       \*                 retry timer gives up, its answer slot
                       \*                 not waited out
                       \*   "once":       the wait runs once, from B's pattern
                       \*                 (or its end), and nothing restarts it
                       \*   "decodeonly": only a decoded DISCONNECT restarts it
                       \*   "cap":        B keys over a keydown it has waited
                       \*                 Cap for (the station-message path's
                       \*                 ARQ_CHANNEL_DEFER_MAX)

VARIABLES a, at,       \* A: "disc" and "id", at ticks into it; "gap" (to its
                       \*   retry or its ID, at ticks left) and "over" (ID in at ticks);
                       \*   "done"
          tries,       \* A's retries left
          ids,         \* A sends an ID of its own
          crossed,     \* B's DISCONNECT was out before A's was heard
          b, bt,       \* B: "in" the session; "guard", "go" (its ID due) with
                       \*   bt ticks left; "pat" and "id", bt ticks into it;
                       \*   "wait"; "done"
          quiet        \* B: ticks since the end of the last keydown it sensed
vars == <<a, at, tries, ids, crossed, b, bt, quiet>>

AKeyed == a \in {"disc", "id"}
BKeyed == b \in {"pat", "id"}
Sensed == SENSE /\ AKeyed /\ at >= Acq

Init == /\ a = "disc" /\ at = 0 /\ tries \in 0 .. R
        /\ ids \in BOOLEAN /\ crossed \in BOOLEAN
        /\ b = "in" /\ bt = 0 /\ quiet = 0

\* What ends in this tick, seen by both.
DiscEnds == a = "disc" /\ at = Ld - 1
IdEnds   == a = "id" /\ at = Li - 1
PatEnds  == b = "pat" /\ bt = Lp - 1

\* heard: A hears the pattern ending now.
AStep(heard) ==
    /\ UNCHANGED ids
    /\ CASE heard /\ a = "gap" ->
              a' = "over" /\ at' \in 1 .. GI /\ UNCHANGED tries
         [] DiscEnds /\ tries > 0 ->
              a' = "gap" /\ at' \in GRlo .. GRhi /\ UNCHANGED tries
         [] DiscEnds /\ tries = 0 ->
              a' = "gap" /\ UNCHANGED tries
              /\ at' \in (IF Mutant = "giveup" THEN GE ELSE GRlo) .. GRhi
         [] a = "gap" /\ at = 1 /\ tries > 0 /\ ~heard ->
              a' = "disc" /\ at' = 0 /\ tries' = tries - 1
         [] a = "gap" /\ at = 1 /\ tries = 0 /\ ~heard ->
              a' = (IF ids THEN "id" ELSE "done") /\ at' = 0 /\ UNCHANGED tries
         [] a = "over" /\ at = 1 ->
              a' = (IF ids THEN "id" ELSE "done") /\ at' = 0 /\ UNCHANGED tries
         [] IdEnds ->
              a' = "done" /\ at' = 0 /\ UNCHANGED tries
         [] a = "gap" /\ at > 1 /\ ~heard ->
              a' = a /\ at' = at - 1 /\ UNCHANGED tries
         [] a = "over" /\ at > 1 ->
              a' = a /\ at' = at - 1 /\ UNCHANGED tries
         [] a = "disc" /\ ~DiscEnds ->
              a' = a /\ at' = at + 1 /\ UNCHANGED tries
         [] a = "id" /\ ~IdEnds ->
              a' = a /\ at' = at + 1 /\ UNCHANGED tries
         [] a = "done" -> UNCHANGED <<a, at, tries>>

\* B's wait is over: W of quiet, and nothing sensed now.
Due == \/ quiet >= W /\ ~Sensed
       \/ Mutant = "cap" /\ Sensed /\ at >= Acq + Cap

\* dec: B decodes the keydown of A's ending now, lag ticks after its end.
BStep(dec, lag) ==
    /\ UNCHANGED crossed
    /\ CASE b = "in" /\ DiscEnds /\ dec ->
              IF crossed
              THEN IF Mutant = "crossednow" THEN b' = "go" /\ bt' = lag + Tg
                                            ELSE b' = "wait" /\ bt' = 0
              ELSE b' = "guard" /\ bt' = lag + Tg
         [] b = "guard" ->
              IF bt = 1 THEN b' = "pat" /\ bt' = 0 ELSE b' = b /\ bt' = bt - 1
         [] b = "pat" ->
              IF PatEnds
              THEN IF Mutant = "now" THEN b' = "go" /\ bt' = Tg
                                     ELSE b' = "wait" /\ bt' = 0
              ELSE b' = b /\ bt' = bt + 1
         [] b = "wait" ->
              IF Due THEN b' = "id" /\ bt' = 0
              ELSE IF IdEnds /\ dec /\ SENSE THEN b' = "go" /\ bt' = lag + Tg
              ELSE UNCHANGED <<b, bt>>
         [] b = "go" ->
              IF bt > 1 THEN b' = b /\ bt' = bt - 1
              ELSE IF Sensed THEN UNCHANGED <<b, bt>>
              ELSE b' = "id" /\ bt' = 0
         [] b = "id" ->
              IF bt = Li - 1 THEN b' = "done" /\ bt' = 0 ELSE b' = b /\ bt' = bt + 1
         [] OTHER -> UNCHANGED <<b, bt>>

\* The quiet count: 0 while A's keydown is sensed, and the one B decoded
\* ends it wherever it was sensed from.
Quiet(dec) ==
    quiet' = IF CASE Mutant = "once"       -> b = "in" \/ b = "guard" \/ b = "pat"
                  [] Mutant = "decodeonly" -> b = "in" \/ (AKeyed /\ dec /\ (DiscEnds \/ IdEnds))
                  [] OTHER                 -> b = "in" \/ Sensed
             THEN 0 ELSE IF quiet < W THEN quiet + 1 ELSE W

Over == a = "done" /\ b \in {"in", "done"}
Tick == /\ ~Over
        /\ \E heard \in (IF PatEnds THEN BOOLEAN ELSE {FALSE}),
              dec \in (IF DiscEnds \/ IdEnds THEN BOOLEAN ELSE {FALSE}),
              lag \in (IF DiscEnds \/ IdEnds THEN 0 .. D ELSE {0}) :
              AStep(heard) /\ BStep(dec, lag) /\ Quiet(dec)
Next == Tick \/ (Over /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Tick)

Max(x, y) == IF x > y THEN x ELSE y
TypeOK == /\ a \in {"disc", "gap", "over", "id", "done"}
          /\ at \in 0 .. Max(Max(Ld, Li), Max(GRhi, GI))
          /\ tries \in 0 .. R /\ ids \in BOOLEAN /\ crossed \in BOOLEAN
          /\ b \in {"in", "guard", "pat", "wait", "go", "id", "done"}
          /\ bt \in 0 .. Max(Max(Lp, Li), D + Tg) /\ quiet \in 0 .. W
NoOverlap == ~(AKeyed /\ BKeyed)
Identified == (b # "in") ~> (b = "done")
=============================================================================
