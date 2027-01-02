----------------------------- MODULE CopyScope -----------------------------
\* The initial, unretried DISCONNECT (unretried_disconnect_copies).
\* The same car_t storage survives idle. car_active ends before a caller
\* keys its notice; car_session lasts through that teardown.
CONSTANT Mutant
VARIABLES phase, marginal, inSession, active, reason, floor, copies
vars == <<phase, marginal, inSession, active, reason, floor, copies>>

Init ==
    /\ phase = "previous" /\ marginal \in BOOLEAN
    /\ inSession = TRUE /\ active = TRUE /\ reason = "none" /\ floor = FALSE /\ copies = 0

Stop ==
    /\ phase = "previous" /\ phase' = "calling"
    /\ inSession' = FALSE /\ active' = FALSE
    /\ UNCHANGED <<marginal, reason, floor, copies>>

Refuse ==
    /\ phase = "calling" /\ phase' = "ready"
    /\ reason' = "narrow"
    /\ UNCHANGED <<marginal, inSession, active, floor, copies>>

Connect ==
    /\ phase = "calling" /\ phase' = "connected"
    /\ inSession' = TRUE /\ active' = TRUE /\ marginal' \in BOOLEAN
    /\ UNCHANGED <<reason, floor, copies>>

End ==
    /\ phase = "connected" /\ phase' = "ready"
    /\ active' = FALSE /\ reason' \in {"abort", "tellTwice", "lost"}
    /\ floor' \in BOOLEAN
    /\ UNCHANGED <<marginal, inSession, copies>>

Key ==
    /\ phase = "ready" /\ phase' = "out"
    /\ LET useReport == CASE Mutant = "stale" -> TRUE
                           [] Mutant = "active" -> active
                           [] OTHER -> inSession
       IN copies' = IF reason = "lost" THEN 2
                    ELSE IF floor THEN 1
                    ELSE IF reason = "tellTwice" \/ (useReport /\ marginal) THEN 2
                    ELSE 1
    /\ UNCHANGED <<marginal, inSession, active, reason, floor>>

Next == Stop \/ Refuse \/ Connect \/ End \/ Key \/ (phase = "out" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

OneRefusal == phase = "out" /\ reason = "narrow" => copies = 1
KeepRepeat == phase = "out" /\ reason = "abort" /\ marginal /\ ~floor => copies = 2
OtherCases ==
    phase = "out" =>
      /\ (reason = "lost" => copies = 2)
      /\ (reason # "lost" /\ floor => copies = 1)
      /\ (reason = "tellTwice" /\ ~floor => copies = 2)
      /\ (reason = "abort" /\ ~marginal => copies = 1)
=============================================================================
