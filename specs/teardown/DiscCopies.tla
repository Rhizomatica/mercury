--------------------------- MODULE DiscCopies ---------------------------
\* One unretried DISCONNECT burst. Times in ms from decode of copy one,
\* whether or not its CRC passes. Tail covers early decode; span includes
\* the inter-burst gap. Independent losses, no carrier sense. Redial while
\* a marked copy is pending only; an unmarked redial is outside this rule.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, txNew, rxNew, budget, span, tail, first, last, redial, due
vars == <<phase, txNew, rxNew, budget, span, tail, first, last, redial, due>>

Guard == 700
Marked == txNew /\ rxNew /\ first
Finish == span + tail
Init ==
    /\ phase = "burst" /\ due = 0
    /\ txNew \in BOOLEAN /\ rxNew \in BOOLEAN
    /\ budget \in {3740, 6950, 13500, 27000}
    /\ span \in {budget, IF budget = 3740 THEN 3420 ELSE budget - 300}
    /\ tail \in {0,186,Guard}
    /\ first \in BOOLEAN /\ last \in BOOLEAN
    /\ redial \in BOOLEAN /\ (redial => Marked)

Decode ==
    /\ phase = "burst" /\ phase' = "waiting"
    /\ due' = IF first
              THEN Guard + (IF Marked /\ Mutant # "ignore" THEN budget ELSE 0)
              ELSE IF last THEN span + Guard ELSE 0
    /\ UNCHANGED <<txNew, rxNew, budget, span, tail, first, last, redial>>

\* The second decode cannot move an outstanding deadline. A redial is
\* queued behind it even when the second frame will not be decoded.
Reply ==
    /\ phase = "waiting" /\ phase' = "done"
    /\ due' = IF redial /\ Mutant = "rush" THEN Guard
              ELSE IF Marked /\ last /\ Mutant = "restart"
                   THEN due + span ELSE due
    /\ UNCHANGED <<txNew, rxNew, budget, span, tail, first, last, redial>>

Next == Decode \/ Reply \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

\* A legacy participant leaves an unmarked first copy: the ordinary
\* guard is insufficient. MixedAlwaysSafe deliberately demonstrates it.
NoOverlap == phase = "done" /\ (Marked \/ ~first) /\ due # 0 => due >= Finish
OneWait == phase = "done" /\ Marked => due <= Guard + budget
Ordinary == phase = "done" /\ ~Marked =>
             due = (IF first THEN Guard ELSE IF last THEN span + Guard ELSE 0)
Owed == phase = "done" => ((due # 0) = (first \/ last))
MixedAlwaysSafe == phase = "done" /\ (txNew # rxNew) /\ due # 0 => due >= Finish
=============================================================================
