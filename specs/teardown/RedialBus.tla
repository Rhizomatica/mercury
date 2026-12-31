----------------------------- MODULE RedialBus -----------------------------
\* One old session ending on a peer DISCONNECT, up to two CONNECTs
\* before its reply finishes. Whole writes. Unlike ReplyQueue, vary
\* when the TCP reactor, both bridge workers and the event loop run.
\* The second dial, if present, replaces a pending first, not a live
\* session. A separate path refuses one dial to another station on
\* a live session. No ABORT, new incoming CALL or station ID here.
EXTENDS Naturals, Sequences
CONSTANT Mutant
VARIABLES calls, sent, posted, taken, phase, written, held, bus, ring, reopened
vars == <<calls, sent, posted, taken, phase, written, held, bus, ring, reopened>>

\* 0 is the old call. The ring holds one write (empty or full).
\* Bus entries are <<original owner, ticket>>. Old bytes can be in
\* the ring and in transit, with one further piece waiting on EAGAIN.
Init ==
    /\ calls \in {1, 2}
    /\ sent = 0 /\ posted = 0 /\ taken = 0 /\ written = 0
    /\ phase \in {"live", "reply"} /\ reopened = FALSE /\ held \in BOOLEAN
    /\ bus \in {<<>>, << <<0,0>> >>} /\ ring \in {{}, {0}}

Submit ==
    /\ sent < calls /\ written = sent
    /\ sent' = sent + 1
    /\ UNCHANGED <<calls, posted, taken, phase, written, held, bus, ring, reopened>>

Retry ==
    /\ held /\ held' = FALSE
    /\ bus' = Append(bus, <<0, IF Mutant = "retag" THEN sent ELSE 0>>)
    /\ UNCHANGED <<calls, sent, posted, taken, phase, written, ring, reopened>>

Write ==
    /\ ~held /\ written < sent
    /\ written' = sent /\ bus' = Append(bus, <<sent,sent>>)
    /\ UNCHANGED <<calls, sent, posted, taken, phase, held, ring, reopened>>

\* The peer end can be in a detached batch, ahead of the dial.
HearEnd ==
    /\ phase = "live" /\ phase' = "reply"
    /\ UNCHANGED <<calls, sent, posted, taken, written, held, bus, ring, reopened>>

\* Command bridge: no lock held waiting for a slot or the loop.
Post ==
    /\ posted = taken /\ posted < sent /\ posted' = posted + 1
    /\ Mutant # "block" \/ ring = {} \/ Len(bus) = 0
    /\ ring' = IF phase = "reply" /\ Mutant = "snapshot" THEN {} ELSE ring
    /\ UNCHANGED <<calls, sent, taken, phase, written, held, bus, reopened>>

\* A dial during a reply takes ownership now, not at Post. If the
\* callback ran first, it already cleared the old ring.
Take ==
    /\ taken < posted /\ taken' = taken + 1
    /\ phase # "live" \/ calls = 1
    /\ phase' = IF phase = "live" THEN "refused" ELSE phase
    /\ ring' = IF phase = "reply" /\ Mutant # "snapshot" THEN {} ELSE ring
    /\ UNCHANGED <<calls, sent, posted, written, held, bus, reopened>>

\* For two dials, restrict to both deferred before the reply ends.
End ==
    /\ phase = "reply" /\ (calls = 1 \/ taken = calls)
    /\ phase' = "ended"
    /\ ring' = IF taken = 0 \/ Mutant = "late" THEN {} ELSE ring
    /\ UNCHANGED <<calls, sent, posted, taken, written, held, bus, reopened>>

Reopen ==
    /\ ~reopened /\ phase = "reply" /\ reopened' = TRUE
    /\ ring' = IF Mutant = "idle" /\ taken > 0 THEN {} ELSE ring
    /\ UNCHANGED <<calls, sent, posted, taken, phase, written, held, bus>>

Floor == IF phase = "refused" THEN 0
         ELSE IF phase = "ended" /\ taken = 0 THEN 1 ELSE taken

Move ==
    /\ Len(bus) > 0
    /\ LET tag == Head(bus)[2]
           stale == (tag < Floor /\ Mutant # "stale") \/
                    (phase = "refused" /\ tag = 1 /\ Mutant # "refuse")
       IN /\ tag <= taken \/ (Mutant = "early" /\ phase = "reply" /\ tag <= posted)
          /\ ring = {} \/ stale
          /\ ring' = IF stale THEN ring ELSE {Head(bus)[1]}
    /\ bus' = Tail(bus)
    /\ UNCHANGED <<calls, sent, posted, taken, phase, written, held, reopened>>

\* The original peer can consume its own writes on the refusal path.
Drain ==
    /\ phase = "refused" /\ ring = {0} /\ ring' = {}
    /\ UNCHANGED <<calls, sent, posted, taken, phase, written, held, bus, reopened>>

Done == phase \in {"ended", "refused"} /\ taken = calls /\ written = calls
        /\ Len(bus) = 0
Step == Submit \/ Retry \/ Write \/ HearEnd \/ Post \/ Take \/ End \/ Reopen \/ Move \/ Drain
Next == Step \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoOld == \A i \in ring : i >= Floor
KeepNew == written = calls /\ Len(bus) = 0 /\ phase \notin {"live", "refused"}
           => ring = {calls}
LivePeer == phase = "refused" => ring \subseteq {0}
Ready == Done \/ ENABLED Step
=============================================================================
