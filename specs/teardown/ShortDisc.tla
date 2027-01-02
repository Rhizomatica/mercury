--------------------------- MODULE ShortDisc ---------------------------
\* fsm_disconnecting: a caller can spend the first try on PSKC.
\* Time in ms since queueing. Model an unanswered try (loss of the
\* DISCONNECT or the reply). Acknowledged tries need no retry.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, eligible, reports, peerDone, budget, left, host, first, txEnd,
          stagger, peer, delay,
          length, sensed, due, retry, retryMode
vars == <<phase, eligible, reports, peerDone, budget, left, host, first, txEnd,
          stagger, peer, delay,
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
    /\ reports \in {"strong", "weakLocal", "weakPeer"}  \* car_short_disconnect
    /\ peerDone \in BOOLEAN   \* S sent M_END, no peer data open
    /\ budget \in 0..2 /\ left = budget /\ host = "none"
    /\ stagger \in {0, 2000}
    /\ peer \in {"silent", "missedAck", "crossed"}
    /\ delay \in {0, 500, Decode}
    /\ length \in {640, 2100, MaxCtl}
    /\ sensed \in BOOLEAN
    /\ first = "none" /\ txEnd = 0 /\ due = 0
    /\ retry = 0 /\ retryMode = "none"

Send ==
    /\ phase = "ready"
    /\ first' = IF eligible /\ budget > 0 /\ (reports = "strong" \/ Mutant = "weak")
                    /\ (peerDone \/ Mutant = "peer")
                THEN "PSKC" ELSE "DATAC16"
    /\ txEnd' \in (IF first' = "PSKC" THEN {1900,2200} ELSE {4050,4350})
    /\ due' = 8000 + stagger
    /\ phase' = IF budget > 0 THEN "waiting" ELSE "done"
    /\ UNCHANGED <<eligible, reports, peerDone, budget, left, host, stagger, peer, delay, length, sensed,
                   retry, retryMode>>

\* Stop retrying when the host commands it, even after a short try.
\* "done" means no further tries, not that the reply wait ends early.
Abort ==
    /\ phase = "waiting" /\ host' = "abort"
    /\ left' = IF first = "PSKC" /\ Mutant = "abort" THEN 1 ELSE 0
    /\ phase' = IF left' = 0 THEN "done" ELSE "waiting"
    /\ UNCHANGED <<eligible, reports, peerDone, budget, first, txEnd, stagger, peer,
                   delay, length, sensed, due, retry, retryMode>>

Release ==
    /\ phase = "waiting" /\ host' = "off"
    /\ left' = IF Mutant = "release" THEN left ELSE 0
    /\ phase' = IF left' = 0 THEN "done" ELSE "waiting"
    /\ UNCHANGED <<eligible, reports, peerDone, budget, first, txEnd, stagger, peer,
                   delay, length, sensed, due, retry, retryMode>>

\* A crossed control can be sent by S even if it missed M. Without
\* sync the log, not carrier sense, protects that transmission.
Retry ==
    /\ phase = "waiting" /\ left > 0
    /\ left' = left - 1
    /\ LET busy == IF sensed /\ peer # "silent" THEN PeerEnd + Guard ELSE 0
           clear == Later(due, busy)
           logged == IF Mutant = "blind" /\ first = "PSKC" THEN 0
                     ELSE SlotEnd + Guard
       IN retry' = Later(clear, logged)
    /\ retryMode' = IF Mutant = "repeat" THEN first ELSE "DATAC16"
    /\ phase' = "done"
    /\ UNCHANGED <<eligible, reports, peerDone, budget, host, first, txEnd, stagger, peer, delay,
                   length, sensed, due>>

Next == Send \/ Abort \/ Release \/ Retry \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars
Spare == first = "PSKC" => eligible /\ budget > 0 /\ reports = "strong"
NotFirstNotice == first = "PSKC" => peerDone
Aborted == host = "abort" => phase = "done" /\ left = 0 /\ retry = 0
Released == host = "off" => phase = "done" /\ left = 0 /\ retry = 0
Fallback == retry # 0 => retryMode = "DATAC16" /\ retry >= 8000
NoOverlap == retry # 0 /\ peer # "silent" => retry >= PeerEnd + Guard
=============================================================================
