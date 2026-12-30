---------------------------- MODULE ShortLadder ----------------------------
\* Complement to ConnectHandshake's CFsk/EFsk: the FSK ladder's offer and
\* answer over the short connect frames, with arq:short_connect and
\* arq:fsk_ladder each on or off at either end.  One call: C sends up to MaxN
\* CALLs, each on any carrier it has, and any CALL or ACCEPT may be lost.
EXTENDS Naturals
CONSTANTS MaxN, Mutant
VARIABLES cShort, eShort, cFsk, eFsk,   \* the settings
          n, call, acc,                 \* CALLs sent; the frames in the air
          eL, cL                        \* each end's ladder: "none" before it has one
vars == <<cShort, eShort, cFsk, eFsk, n, call, acc, eL, cL>>

None == [on |-> "none", bit |-> FALSE]
Ladder(b) == IF b THEN "fsk" ELSE "plain"

Init ==
    /\ cShort \in BOOLEAN /\ eShort \in BOOLEAN /\ cFsk \in BOOLEAN /\ eFsk \in BOOLEAN
    /\ n = 0 /\ call = None /\ acc = None /\ eL = "none" /\ cL = "none"

\* The next CALL, once the last exchange is over.
Call ==
    /\ cL = "none" /\ n < MaxN /\ call = None /\ acc = None /\ n' = n + 1
    /\ \E on \in {"fast", "floor"} \cup (IF cShort THEN {"short"} ELSE {}) :
         call' = [on |-> on, bit |-> cFsk /\ ~(Mutant = "noshortoffer" /\ on = "short")]
    /\ UNCHANGED <<cShort, eShort, cFsk, eFsk, acc, eL, cL>>

\* E takes the offer once, with the CALL that starts the session; a repeat is
\* answered alike, on its own carrier (or, on the control mode, on the floor).
\* It decodes a short frame only with its own setting on.
Accept ==
    /\ call # None /\ (call.on = "short" => eShort) /\ call' = None
    /\ LET take == IF Mutant = "unasked" THEN eFsk ELSE eFsk /\ call.bit
           l == IF eL = "none" THEN Ladder(take) ELSE eL
       IN /\ eL' = l
          /\ \E on \in IF call.on = "fast" /\ eL # "none" THEN {"fast", "floor"} ELSE {call.on} :
               acc' = [on |-> on, bit |-> l = "fsk" /\ ~(Mutant = "noshortanswer" /\ on = "short")]
    /\ UNCHANGED <<cShort, eShort, cFsk, eFsk, n, cL>>

\* C ignores an ACCEPT that takes an offer it does not make.
Connect ==
    /\ acc # None /\ (acc.on = "short" => cShort) /\ acc' = None
    /\ cL' = IF acc.bit /\ ~cFsk THEN cL ELSE Ladder(acc.bit)
    /\ UNCHANGED <<cShort, eShort, cFsk, eFsk, n, call, eL>>

Lose ==
    /\ \/ call # None /\ call' = None /\ acc' = acc
       \/ acc # None /\ acc' = None /\ call' = call
    /\ UNCHANGED <<cShort, eShort, cFsk, eFsk, n, eL, cL>>

Done == (cL # "none" \/ (n = MaxN /\ call = None /\ acc = None)) /\ UNCHANGED vars

Next == Call \/ Accept \/ Connect \/ Lose \/ Done
Spec == Init /\ [][Next]_vars

SameLadder == cL # "none" => cL = eL
NotUnasked == eL = "fsk" => cFsk /\ eFsk
BothTakeIt == cL # "none" /\ cFsk /\ eFsk => cL = "fsk"
=============================================================================
