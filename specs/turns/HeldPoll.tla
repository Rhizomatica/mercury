------------------------------ MODULE HeldPoll ------------------------------
(***************************************************************************)
(* A poll the caller (M) holds for the callee's slots, or for a carrier,   *)
(* and what M keys once the hold is over (carousel.c m_heard_end, m_try,   *)
(* m_decide_recv).  Not when it keys: that is CarouselTurns.tla's.         *)
(*                                                                         *)
(* During the hold a keydown of the callee's (S) may be heard, and M's     *)
(* application may hang up, in either order.                               *)
(*                                                                         *)
(*   NoStalePoll -- no poll is keyed that had nothing left to ask when M   *)
(*                  last heard S: S is done, or M has hung up.             *)
(*   AsPlanned   -- with S mid-stream and M's application still there, the *)
(*                  poll is not decided again.                             *)
(*   AckGoes     -- M does not rest with an ack owed.                      *)
(*   Told        -- a hang-up is told to S.                                *)
(***************************************************************************)
EXTENDS Naturals
CONSTANTS F,       \* S's frames still to come, at most
          Mutant   \* "none", or one rule broken:
                   \*   "keep":   the poll goes as it was planned (before)
                   \*   "always": decided again on any frame heard
                   \*   "rest":   the poll is dropped and nothing decided
VARIABLES
    m,      \* "decide", "held" (a plan waits), "wait" (for S's answer), "rest"
    plan,   \* "poll", "round", "done"
    left,   \* S's frames not heard yet
    known,  \* M knows that S is done
    hung,   \* M's application has hung up
    owed,   \* data of S's delivered and not acknowledged
    data,   \* M has data of its own
    told,   \* S knows of the hang-up
    stale,  \* ghost: the plan had nothing left to ask when M last heard S
    bad     \* ghost: what went wrong
vars == <<m, plan, left, known, hung, owed, data, told, stale, bad>>

Init == /\ m = "held" /\ plan = "poll" /\ left \in 0..F
        /\ known = FALSE /\ hung = FALSE /\ told = FALSE
        /\ owed \in BOOLEAN /\ data \in BOOLEAN
        /\ stale = FALSE /\ bad = {}

\* A keydown of S's: its next frame, or its status when it has none left.
\* The last frame says it is the last.
Heard == /\ left' = IF left > 0 THEN left - 1 ELSE 0
         /\ owed' = (owed \/ left > 0)
         /\ known' = (left <= 1)
HearHeld ==
    /\ m = "held" /\ Heard
    /\ LET nothing == known' \/ hung
           again == plan = "poll" /\ Mutant # "keep" /\ (nothing \/ Mutant = "always") IN
       /\ stale' = (plan = "poll" /\ nothing)
       /\ m' = IF ~again THEN "held" ELSE IF Mutant = "rest" THEN "rest" ELSE "decide"
       /\ bad' = IF again /\ ~nothing THEN bad \cup {"dropped"} ELSE bad
    /\ UNCHANGED <<plan, hung, data, told>>
HangUp == /\ ~hung /\ m # "rest" /\ hung' = TRUE
          /\ UNCHANGED <<m, plan, left, known, owed, data, told, stale, bad>>

\* m_decide_recv: my own data once S is done, else the ack, else a poll.
Decide == /\ m = "decide" /\ m' = "held" /\ stale' = FALSE
          /\ plan' = IF known \/ hung THEN (IF data THEN "round" ELSE "done") ELSE "poll"
          /\ UNCHANGED <<left, known, hung, owed, data, told, bad>>

\* The hold is over.  A poll and the last ack say what M has (seq_at_ask);
\* only the ack can say M has hung up; a round says neither.
Key == /\ m = "held"
       /\ m' = IF plan = "done" THEN "rest" ELSE "wait"
       /\ owed' = (owed /\ plan = "round")
       /\ told' = (told \/ (plan = "done" /\ hung))
       /\ data' = (data /\ plan # "round")
       /\ bad' = IF plan = "poll" /\ stale THEN bad \cup {"stale"} ELSE bad
       /\ stale' = FALSE
       /\ UNCHANGED <<plan, left, known, hung>>
\* S's answer, heard or not: M decides.
Answer == /\ m = "wait" /\ m' = "decide"
          /\ (Heard \/ UNCHANGED <<left, known, owed>>)
          /\ UNCHANGED <<plan, hung, data, told, stale, bad>>

Next == HearHeld \/ HangUp \/ Decide \/ Key \/ Answer
Spec == Init /\ [][Next]_vars /\ WF_vars(Decide) /\ WF_vars(Key) /\ WF_vars(Answer)

NoStalePoll == "stale" \notin bad
AsPlanned == "dropped" \notin bad
AckGoes == m = "rest" => ~owed
\* A hang-up after M's last ack is not this rule's: the DISCONNECT tells it.
Told == [](hung => <>told)
=============================================================================
