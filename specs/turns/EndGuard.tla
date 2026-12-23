---------------------------- MODULE EndGuard ----------------------------
\* Caller M finishes its last acknowledgment at t=0. Time in ms.
\* A hang-up before keying puts M_END on the wire. One during the
\* keydown cannot withdraw S's slot. Model the unsensed reply: a sync
\* or a prior slot can only extend the wait (no forced abort here).
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, when, heard, queued, start, duration, onWire, recorded, key
vars == <<phase, when, heard, queued, start, duration, onWire, recorded, key>>

Turn == 900
Margin == 1000
MaxReply == 30000

Init ==
    /\ phase = "ready"
    /\ when \in {"before", "during"}
    /\ heard \in BOOLEAN
    /\ queued \in BOOLEAN
    /\ start \in {Turn, Turn + 500, Turn + Margin}
    /\ duration \in {640, 2100, MaxReply}
    /\ onWire = FALSE /\ recorded = FALSE /\ key = 0

Send ==
    /\ phase = "ready" /\ phase' = "air"
    /\ onWire' = (when = "before")
    /\ recorded' = (when = "before")
    /\ UNCHANGED <<when, heard, queued, start, duration, key>>

\* car_on_tx_done closes the log entry for KD_END, not KD_DONE.
Complete ==
    /\ phase = "air" /\ phase' = "clear"
    /\ recorded' = (recorded \/ Mutant = "late")
    /\ UNCHANGED <<when, heard, queued, start, duration, onWire, key>>

\* The first caller DISCONNECT only. Ordinary DONE allows a reply;
\* car_unsensed_round_ms reserves its length in addition to acquisition.
Clear ==
    /\ phase = "clear" /\ phase' = "sent"
    /\ key' = Turn + (IF recorded THEN 0 ELSE Margin + MaxReply)
    /\ UNCHANGED <<when, heard, queued, start, duration, onWire, recorded>>

Next == Send \/ Complete \/ Clear \/ (phase = "sent" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

Answers == heard /\ queued /\ (~onWire \/ Mutant = "answer")
NoOverlap == phase = "sent" /\ Answers => key >= start + duration
TurnKept == phase = "sent" => key >= Turn
NoPhantomSlot == phase = "sent" /\ onWire => key = Turn
=============================================================================
