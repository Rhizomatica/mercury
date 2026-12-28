----------------------------- MODULE TxCut ---------------------------------
(*
 * A queued carousel keydown, a host ABORT and its DISCONNECT.
 * The queue lock serializes publication, priority selection and removal.
 * The worker can be preempted between removal, tx_note_taken and the
 * last tx_cut_asked check before PTT. Old sampling at tx_note_taken
 * forgets a cut in that gap. The worker must also not drop the new
 * control action if it spent the cut waiting for work.
 *
 * The admission check is the boundary here, not physical PTT or
 * playback. One cut; no counter wrap, new session or queue overflow.
 * Only work already published when the cut happens is cancelled.
 *)
EXTENDS Naturals, Sequences
CONSTANT Mutant

VARIABLES gen, pending, queue, worker, phase, stamp, stale, lost
vars == <<gen, pending, queue, worker, phase, stamp, stale, lost>>

Init ==
    /\ gen = 0
    /\ pending = FALSE
    /\ queue = <<[kind |-> "data", tag |-> gen]>>
    /\ worker = [kind |-> "idle", tag |-> 0]
    /\ phase = "idle"
    /\ stamp = 0
    /\ stale = FALSE /\ lost = FALSE

\* The cut does not have to publish DISCONNECT immediately. The worker
\* can take an old action in between, or already be waiting for work.
Abort ==
    /\ gen = 0
    /\ gen' = gen + 1
    /\ pending' = TRUE
    /\ UNCHANGED <<queue, worker, phase, stamp, stale, lost>>

Publish ==
    /\ pending
    /\ pending' = FALSE
    /\ queue' = <<[kind |-> "disc", tag |-> gen]>> \o queue
    /\ UNCHANGED <<gen, worker, phase, stamp, stale, lost>>

Wait ==
    /\ phase = "idle" /\ queue = <<>>
    /\ stamp' = gen
    /\ phase' = "waiting"
    /\ UNCHANGED <<gen, pending, queue, worker, stale, lost>>

Take ==
    /\ phase \in {"idle", "waiting"} /\ queue # <<>>
    /\ worker' = Head(queue)
    /\ queue' = Tail(queue)
    /\ phase' = "taken"
    /\ stamp' = IF phase = "waiting" THEN stamp ELSE gen
    /\ UNCHANGED <<gen, pending, stale, lost>>

Note ==
    /\ phase = "taken"
    /\ stamp' = IF worker.kind = "disc"
                THEN IF Mutant = "early" THEN stamp ELSE gen
                ELSE IF Mutant = "late" THEN gen ELSE worker.tag
    /\ phase' = "ready"
    /\ UNCHANGED <<gen, pending, queue, worker, stale, lost>>

Check ==
    /\ phase = "ready"
    /\ stale' = (stale \/ (worker.tag # gen /\ stamp = gen))
    /\ lost' = (lost \/ (worker.tag = gen /\ stamp # gen))
    /\ phase' = "idle"
    /\ UNCHANGED <<gen, pending, queue, worker, stamp>>

Spec == Init /\ [][Abort \/ Publish \/ Wait \/ Take \/ Note \/ Check]_vars
NoStale == ~stale
NoFreshDrop == ~lost
=============================================================================
