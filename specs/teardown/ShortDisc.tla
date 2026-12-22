--------------------------- MODULE ShortDisc ---------------------------
\* fsm_disconnecting: a caller can spend the first try on PSKC.
\* Time in ms since queueing. Model an unanswered try (loss of the
\* DISCONNECT or the reply). Acknowledged tries need no retry.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, eligible, budget, first, txEnd, stagger, peer, delay,
          length, sensed, due, retry, retryMode
vars == <<phase, eligible, budget, first, txEnd, stagger, peer, delay,
          length, sensed, due, retry, retryMode>>

\* car_log_disconnect books s_ctl_for(false), even after a short TX.
Guard == 700
Decode == 1000
MaxCtl == 410 + 3740 + 200
Later(a,b) == IF a > b THEN a ELSE b
SlotEnd == txEnd + Guard + Decode + MaxCtl
PeerStart == txEnd + Guard + delay
PeerEnd == PeerStart + length

Init ==
    /\ phase = "ready"
    /\ eligible \in BOOLEAN   \* fresh bilateral reports, wide, not deaf
    /\ budget \in 0..2
    /\ stagger \in {0, 2000}
    /\ peer \in {"silent", "missedAck", "crossed"}
    /\ delay \in {0, 500, Decode}
    /\ length \in {640, 2100, MaxCtl}
    /\ sensed \in BOOLEAN
    /\ first = "none" /\ txEnd = 0 /\ due = 0
    /\ retry = 0 /\ retryMode = "none"

Send ==
    /\ phase = "ready"
    /\ first' = IF eligible /\ budget > 0 THEN "PSKC" ELSE "DATAC16"
    /\ txEnd' \in (IF first' = "PSKC" THEN {1900,2200} ELSE {4050,4350})
    /\ due' = 8000 + stagger
    /\ phase' = IF budget > 0 THEN "waiting" ELSE "done"
    /\ UNCHANGED <<eligible, budget, stagger, peer, delay, length, sensed,
                   retry, retryMode>>

\* A crossed control can be sent by S even if it missed M. Without
\* sync the log, not carrier sense, protects that transmission.
Retry ==
    /\ phase = "waiting"
    /\ LET busy == IF sensed /\ peer # "silent" THEN PeerEnd + Guard ELSE 0
           clear == Later(due, busy)
           logged == IF Mutant = "blind" /\ first = "PSKC" THEN 0
                     ELSE SlotEnd + Guard
       IN retry' = Later(clear, logged)
    /\ retryMode' = IF Mutant = "repeat" THEN first ELSE "DATAC16"
    /\ phase' = "done"
    /\ UNCHANGED <<eligible, budget, first, txEnd, stagger, peer, delay,
                   length, sensed, due>>

Next == Send \/ Retry \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars
Spare == first = "PSKC" => eligible /\ budget > 0
Fallback == retry # 0 => retryMode = "DATAC16" /\ retry >= 8000
NoOverlap == retry # 0 /\ peer # "silent" => retry >= PeerEnd + Guard
=============================================================================
