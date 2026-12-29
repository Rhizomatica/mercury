----------------------------- MODULE HeldWrites -----------------------------
\* A CONNECT (id 1) held behind a station ID. Its cancellation has been
\* posted. There may still be a session draining underneath. The TCP
\* reader may submit the next CONNECT and bytes before the command
\* worker processes the cancellation. No other session or incoming CALL.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES old, hold, sent, taken, floor, next, bus, ring, idle
vars == <<old, hold, sent, taken, floor, next, bus, ring, idle>>

\* One piece in the ring, the other pending on the payload bus. The
\* model cares about ownership, not byte order within either write.
Init ==
    /\ old \in BOOLEAN /\ hold = "first"
    /\ sent = 1 /\ taken = 1 /\ floor = 1 /\ next = 0
    /\ bus = {"late"} /\ ring = {"first"} /\ idle = FALSE

\* One more CONNECT, with an immediate payload. A later payload must
\* wait for the command loop, even if the earlier one is dropped.
Submit ==
    /\ next = 0 /\ sent' = sent + 1 /\ next' = sent'
    /\ bus' = bus \cup {"new"}
    /\ UNCHANGED <<old, hold, taken, floor, ring, idle>>

\* Cancel the held call. Retire the bytes before lifting the hold.
\* Advance into a fresh idle generation only if no subsequent CONNECT
\* is pending and no older session can read from it.
Stop ==
    /\ hold = "first" /\ hold' = "off"
    /\ floor' = IF Mutant = "bus" /\ ~old THEN floor ELSE taken + 1
    /\ ring' = IF Mutant = "ring" THEN ring ELSE {}
    /\ LET fresh == (sent = taken \/ Mutant = "skip")
                    /\ (~old \/ Mutant = "drain") /\ Mutant # "idle"
       IN /\ taken' = IF fresh THEN taken + 1 ELSE taken
          /\ sent' = IF fresh THEN sent + 1 ELSE sent
    /\ UNCHANGED <<old, next, bus, idle>>

Take ==
    /\ hold = "off" /\ next # 0 /\ hold' = "second"
    /\ taken' = next
    /\ UNCHANGED <<old, sent, floor, next, bus, ring, idle>>

Move ==
    /\ bus # {}
    /\ LET piece == IF "late" \in bus THEN "late" ELSE "new"
           ticket == IF piece = "late" THEN 1 ELSE next
       IN /\ ticket <= taken
          /\ bus' = bus \ {piece}
          /\ ring' = IF ticket < floor THEN ring ELSE ring \cup {piece}
    /\ UNCHANGED <<old, hold, sent, taken, floor, next, idle>>

\* Normal session end suppressed while either CONNECT is held.
Finish ==
    /\ old /\ old' = FALSE
    /\ LET clear == hold = "off" \/ Mutant = "clear"
           fresh == clear /\ taken = sent
       IN /\ ring' = IF clear THEN {} ELSE ring
          /\ floor' = IF clear THEN taken + 1 ELSE floor
          /\ taken' = IF fresh THEN taken + 1 ELSE taken
          /\ sent' = IF fresh THEN sent + 1 ELSE sent
    /\ UNCHANGED <<hold, next, bus, idle>>

\* A host may prequeue while idle even after a call was cancelled.
Prequeue ==
    /\ ~old /\ hold = "off" /\ next = 0 /\ ~idle
    /\ sent >= floor /\ idle' = TRUE /\ ring' = ring \cup {"idle"}
    /\ UNCHANGED <<old, hold, sent, taken, floor, next, bus>>

Done == ~old /\ hold = "second" /\ bus = {}
Step == Submit \/ Stop \/ Take \/ Move \/ Finish \/ Prequeue
Next == Step \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoStale == hold # "first" => ring \cap {"first","late"} = {}
NoDrain == old /\ hold = "off" => floor > taken
KeepIdle == (~old /\ hold = "off" /\ next = 0 => sent >= floor)
            /\ (idle => "idle" \in ring)
KeepNew == next # 0 => "new" \in bus \cup ring
WaitDial == "new" \in ring => hold = "second"
Ready == Done \/ ENABLED Step
=============================================================================
