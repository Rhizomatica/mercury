-------------------------------- MODULE EndId --------------------------------
(***************************************************************************)
(* Whether the two ends' station IDs after a session come out clean (#754, *)
(* step 2 of datalink_arq/STATION-ID-PLAN.md).  Not in the code yet.       *)
(*                                                                         *)
(* IdIdle.tla has the rule that matters: an ID only from a station with no *)
(* session.  An overlap here costs an ID at worst, never a session.  This  *)
(* model says when one can happen.  A tick is 250 ms.                      *)
(*                                                                         *)
(*   A ends the session: it keys its DISCONNECT, and, unanswered, again up *)
(*   to R times, a gap GRlo..GRhi after the last one's end; that long      *)
(*   after the last of them it gives up.  B answers the first it decodes   *)
(*   with an ACK pattern and is out of the session.                        *)
(*   Out of the session, each keys its ID once it has sensed nothing for Q *)
(*   and its own wait has passed since its session ended: MA for A, MB for *)
(*   B.  The caller's wait is Q and the callee's is longer, so the callee  *)
(*   hears the caller's ID and goes after it.                              *)
(*                                                                         *)
(* LOSSY: B may miss a DISCONNECT, and A the pattern.  Each end senses the *)
(* other's keydowns, from Acq after they start, in either case.            *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Ld, Li, Lp,  \* keydowns: DISCONNECT, ID, ACK pattern
          Tg,          \* B's reply guard
          D, DP,       \* latest decode past its end: a DISCONNECT, a pattern
          Acq,         \* a keydown is sensed this long after it starts
          R,           \* DISCONNECT retries, at most
          GRlo, GRhi,  \* end of one DISCONNECT to the next
          Q,           \* quiet before an ID
          MA, MB,      \* each end's wait from the end of its session
          LOSSY

VARIABLES a, at, tries, \* A: "disc", "id" (at: ticks into it); "gap", "heard"
                        \*   (at: ticks left); "wait" (at: ticks in it); "done"
          b, bt,        \* B: "in"; "guard" (ticks left); "pat", "id" (into it);
                        \*   "wait" (in it); "done"
          qa, qb        \* ticks since each last sensed the other, or keyed
vars == <<a, at, tries, b, bt, qa, qb>>

AKeyed == a \in {"disc", "id"}
BKeyed == b \in {"pat", "id"}
ASenses == BKeyed /\ bt >= Acq /\ ~AKeyed
BSenses == AKeyed /\ at >= Acq /\ ~BKeyed
DiscEnds == a = "disc" /\ at = Ld - 1
PatEnds  == b = "pat" /\ bt = Lp - 1

Init == /\ a = "disc" /\ at = 0 /\ tries \in 0 .. R /\ b = "in" /\ bt = 0
        /\ qa = 0 /\ qb = 0

Up(x, m) == IF x < m THEN x + 1 ELSE m

AStep(hears, lag) ==
    CASE a = "disc" ->
           /\ UNCHANGED tries
           /\ IF DiscEnds THEN a' = "gap" /\ at' \in GRlo .. GRhi
                          ELSE a' = a /\ at' = at + 1
      [] a = "gap" ->
           IF PatEnds /\ hears THEN a' = "heard" /\ at' = lag + 1 /\ UNCHANGED tries
           ELSE IF at > 1 THEN a' = a /\ at' = at - 1 /\ UNCHANGED tries
           ELSE IF tries > 0 THEN a' = "disc" /\ at' = 0 /\ tries' = tries - 1
           ELSE a' = "wait" /\ at' = 0 /\ UNCHANGED tries
      [] a = "heard" ->
           /\ UNCHANGED tries
           /\ IF at > 1 THEN a' = a /\ at' = at - 1 ELSE a' = "wait" /\ at' = 0
      [] a = "wait" ->
           /\ UNCHANGED tries
           /\ IF at >= MA /\ qa >= Q /\ ~ASenses THEN a' = "id" /\ at' = 0
              ELSE a' = a /\ at' = Up(at, MA)
      [] a = "id" ->
           /\ UNCHANGED tries
           /\ IF at = Li - 1 THEN a' = "done" /\ at' = 0 ELSE a' = a /\ at' = at + 1
      [] OTHER -> UNCHANGED <<a, at, tries>>

BStep(dec, lag) ==
    CASE b = "in" ->
           IF DiscEnds /\ dec THEN b' = "guard" /\ bt' = lag + Tg
                              ELSE UNCHANGED <<b, bt>>
      [] b = "guard" ->
           IF bt > 1 THEN b' = b /\ bt' = bt - 1 ELSE b' = "pat" /\ bt' = 0
      [] b = "pat" ->
           IF PatEnds THEN b' = "wait" /\ bt' = 0 ELSE b' = b /\ bt' = bt + 1
      [] b = "wait" ->
           IF bt >= MB /\ qb >= Q /\ ~BSenses THEN b' = "id" /\ bt' = 0
           ELSE b' = b /\ bt' = Up(bt, MB)
      [] b = "id" ->
           IF bt = Li - 1 THEN b' = "done" /\ bt' = 0 ELSE b' = b /\ bt' = bt + 1
      [] OTHER -> UNCHANGED <<b, bt>>

Over == a = "done" /\ b \in {"in", "done"}
Tick == /\ ~Over
        /\ \E hears \in (IF LOSSY THEN BOOLEAN ELSE {TRUE}),
              dec \in (IF LOSSY THEN BOOLEAN ELSE {TRUE}),
              lag \in (IF DiscEnds \/ PatEnds THEN 0 .. (IF DiscEnds THEN D ELSE DP) ELSE {0}) :
              AStep(hears, lag) /\ BStep(dec, lag)
        /\ qa' = IF AKeyed \/ ASenses THEN 0 ELSE Up(qa, Q)
        /\ qb' = IF BKeyed \/ BSenses THEN 0 ELSE Up(qb, Q)
Next == Tick \/ (Over /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Tick)

NoOverlap == ~(AKeyed /\ BKeyed)
\* The two IDs only: a retry under an ID is left out.
IdsApart  == ~(a = "id" /\ b = "id")
AllSent   == <>(a = "done" /\ b \in {"in", "done"})
=============================================================================
