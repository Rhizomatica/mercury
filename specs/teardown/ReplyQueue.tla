----------------------------- MODULE ReplyQueue -----------------------------
\* The interval between RX_DISCONNECT and the host's notice. The state
\* already reads DISCONNECTED. Model one redial and whole writes that
\* reached the application queue, not bytes still on either TCP bus.
CONSTANT Mutant
VARIABLES phase, next, queue, wrote, stop, endId
vars == <<phase, next, queue, wrote, stop, endId>>

Init ==
    /\ phase = "guard" /\ next = "none" /\ queue \in {{}, {"old"}}
    /\ wrote = FALSE /\ stop = "none" /\ endId \in BOOLEAN

\* A CONNECT taken by the command bridge, deferred in the FSM or held
\* for the station ID. An immediate call simply skips the wait.
Connect ==
    /\ phase \in {"guard", "air"} /\ next = "none" /\ stop = "none"
    /\ next' \in {"fsm", "id", "calling"}
    /\ phase' = IF next' = "calling" THEN "done" ELSE phase
    /\ queue' = IF Mutant = phase THEN queue ELSE {}
    /\ UNCHANGED <<wrote, stop, endId>>

Write ==
    /\ next # "none" /\ ~wrote /\ wrote' = TRUE
    /\ queue' = queue \cup {"new"}
    /\ UNCHANGED <<phase, next, stop, endId>>

Reopen ==
    /\ phase # "done"
    /\ queue' = IF next = "none" \/ Mutant = next THEN {} ELSE queue
    /\ UNCHANGED <<phase, next, wrote, stop, endId>>

\* ABORT and LISTEN OFF release a reply still waiting. Neither cuts a
\* reply already queued. Only LISTEN OFF gives up the channel for the ID.
Stop ==
    /\ phase # "done" /\ stop = "none"
    /\ stop' \in {"abort", "off", "disconnect"}
    /\ LET cancel == phase = "guard" /\ stop' # "disconnect" /\ Mutant # "late"
       IN phase' = IF cancel THEN "done" ELSE phase
    /\ next' = "none" /\ wrote' = FALSE
    /\ queue' = IF phase' = "done" THEN {} ELSE queue
    /\ endId' = endId /\ (stop' # "off" \/ Mutant = "rearm")

Key ==
    /\ phase = "guard" /\ phase' = "air"
    /\ UNCHANGED <<next, queue, wrote, stop, endId>>

Finish ==
    /\ phase = "air" /\ phase' = "done"
    /\ next' = IF next = "none" THEN "none" ELSE "calling"
    /\ queue' = IF next = "none" THEN {} ELSE queue
    /\ UNCHANGED <<wrote, stop, endId>>

Next == Connect \/ Write \/ Reopen \/ Stop \/ Key \/ Finish
        \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoOld == next # "none" => "old" \notin queue
KeepNew == wrote => "new" \in queue
NoLate == stop \in {"abort", "off"} => phase # "guard"
NoRearm == stop = "off" => ~endId
=============================================================================
