--------------------------- MODULE ReleaseOrder ----------------------------
\* One command (ABORT or LISTEN OFF) behind a peer DISCONNECT. Abstract
\* a full event queue and a detached batch to a single last entry each.
\* No new dials. A last callback may post a wake, but cannot wait for
\* its own loop to drain the queue. The deadline can win until dispatch.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES cmd, worker, queue, batch, phase, sid, applied, keyed
vars == <<cmd, worker, queue, batch, phase, sid, applied, keyed>>

Init ==
    /\ cmd \in {"off","abort"} /\ worker = "start"
    /\ queue = "end" /\ batch = "empty" /\ phase = "live"
    /\ sid = "session" /\ applied = FALSE /\ keyed = FALSE

\* handle_cmd: drop the end ID now if the session has already ended.
Bridge ==
    /\ worker = "start"
    /\ worker' = "posting"
    /\ sid' = IF cmd = "off" /\ phase # "live" THEN "none" ELSE sid
    /\ UNCHANGED <<cmd, queue, batch, phase, applied, keyed>>

Post ==
    /\ worker \in {"posting","waiting"}
    /\ IF queue = "empty"
       THEN /\ worker' = "sent" /\ queue' = "release"
       ELSE /\ worker = "posting" /\ UNCHANGED queue
            /\ worker' = IF Mutant = "drop" THEN "lost" ELSE "waiting"
    /\ UNCHANGED <<cmd, batch, phase, sid, applied, keyed>>

Detach ==
    /\ batch = "empty" /\ queue # "empty"
    /\ ~(worker = "waiting" /\ Mutant = "lock")
    /\ batch' = queue /\ queue' = "empty"
    /\ UNCHANGED <<cmd, worker, phase, sid, applied, keyed>>

PeerEnd ==
    /\ batch = "end"
    /\ (queue = "empty" \/ Mutant # "loop")
    /\ batch' = "empty" /\ phase' = "guard"
    /\ IF queue = "empty" THEN queue' \in {"empty","wake"} ELSE UNCHANGED queue
    /\ UNCHANGED <<cmd, worker, sid, applied, keyed>>

Wake ==
    /\ batch = "wake" /\ batch' = "empty"
    /\ UNCHANGED <<cmd, worker, queue, phase, sid, applied, keyed>>

\* Timer and TX completion, before or after a release. Do not cut
\* an ACK already queued. The model omits a lost TX completion.
Key ==
    /\ phase = "guard" /\ batch = "empty" /\ phase' = "air"
    /\ keyed' = TRUE
    /\ UNCHANGED <<cmd, worker, queue, batch, sid, applied>>

AirEnd ==
    /\ phase = "air" /\ phase' = "done"
    /\ sid' = IF sid = "session" THEN "owed" ELSE sid
    /\ keyed' = FALSE
    /\ UNCHANGED <<cmd, worker, queue, batch, applied>>

Release ==
    /\ batch = "release" /\ phase # "live"
    /\ batch' = "empty" /\ applied' = TRUE
    /\ phase' = IF (phase = "guard" /\ Mutant # "late") \/
                   (phase = "air" /\ Mutant = "cut") THEN "done" ELSE phase
    /\ sid' = IF cmd = "off" /\ Mutant # "snapshot" THEN "none"
              ELSE IF phase' = "done" /\ sid = "session" THEN "owed" ELSE sid
    /\ UNCHANGED <<cmd, worker, queue, keyed>>

\* The shutdown broadcast releases the sole command worker waiting
\* for a queue slot. No requirement to process the command on exit.
Shutdown ==
    /\ worker = "waiting"
    /\ worker' = IF Mutant = "sleep" THEN "stranded" ELSE "exit"
    /\ UNCHANGED <<cmd, queue, batch, phase, sid, applied, keyed>>

Stopped == worker \in {"exit","stranded"}
Done == (phase = "done" /\ applied) \/ Stopped
Step == Bridge \/ Post \/ Detach \/ PeerEnd \/ Wake \/ Key \/ AirEnd \/ Release
Next == (~Done /\ (Step \/ Shutdown)) \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

Kept == worker # "lost"
NoLate == applied => phase # "guard"
NoRearm == applied /\ cmd = "off" => sid = "none"
KeepAir == (phase = "air") = keyed
CanJoin == worker # "stranded"
Ready == Done \/ ENABLED Step
=============================================================================
