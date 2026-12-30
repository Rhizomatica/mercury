----------------------------- MODULE ProbeScore ------------------------------
(*
  S asked for its first PSK3 frame up from MFSK2K. The fallback timer
  expired, with nothing heard. Model the score on the next answer only,
  before a keydown id is reused (as in FirstReq). With one frame asked
  for, M may have sent a second to finish the round. The rise, fall
  and next rung are RungAgreement's. No claim about channel goodput.
*)
EXTENDS Naturals
CONSTANT Fault
VARIABLES phase, held, charged, input, frames
vars == <<phase, held, charged, input, frames>>

Init ==
    /\ phase = "probe" /\ held = FALSE /\ charged = 0
    /\ input \in {"old", "new", "empty", "other", "data"}
    /\ frames \in (IF input = "new" THEN {1,2}
                   ELSE IF input \in {"empty","data"} THEN {0} ELSE {1})

Timeout ==
    /\ phase = "probe" /\ phase' = "fallback"
    /\ held' = (Fault # "early")
    /\ charged' = IF held' THEN 0 ELSE 1
    /\ UNCHANGED <<input,frames>>

Answer ==
    /\ phase = "fallback" /\ phase' = "settled"
    \* A nonempty REQ for the previous round (same id) clears the
    \* held score. A new REQ naming this probe is scored by s_answer
    \* alone. Otherwise s_settle_probe charges the missing frame.
    /\ LET old == input = "old" \/ (Fault = "empty" /\ input = "empty")
           names == input = "new"
           settle == held /\ ~old /\ (~names \/ Fault = "twice")
           score == names /\ Fault # "drop"
       IN charged' = charged + (IF settle THEN 1 ELSE 0) +
                               (IF score THEN frames ELSE 0)
    /\ held' = FALSE
    /\ UNCHANGED <<input,frames>>

Next == Timeout \/ Answer \/ (phase = "settled" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

Untried == phase = "settled" /\ input = "old" => charged = 0
Once == phase = "settled" /\ input = "new" => charged = frames
Missing == phase = "settled" /\ input \in {"empty","other","data"} => charged = 1
=============================================================================
