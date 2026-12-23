------------------------- MODULE AcceptListen -------------------------
\* After a keyed ACCEPT, before the callee starts its carousel. The
\* caller may already be connected. Its unanswered asks eventually go
\* to the negotiated floor; the callee has no carousel timers yet.
\* Model the order of the two ends' timeouts, not their durations.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, opening, floor, rx, callerLow, arrived
vars == <<phase, opening, floor, rx, callerLow, arrived>>

Init ==
    /\ phase = "accepting" /\ callerLow = FALSE /\ arrived = FALSE
    /\ floor \in {"MFSK", "MFSK500"}
    /\ opening \in {"payload", floor} /\ rx = opening

\* The retries can run out either side of the PENDING hold deadline.
Exhaust ==
    /\ phase = "accepting"
    /\ phase' \in {"holding", "released"}
    /\ rx' = IF phase' = "holding" \/ Mutant = "keep" THEN opening ELSE floor
    /\ UNCHANGED <<opening, floor, callerLow, arrived>>

Release ==
    /\ phase = "holding" /\ phase' = "released"
    /\ rx' = IF Mutant = "keep" THEN rx ELSE floor
    /\ UNCHANGED <<opening, floor, callerLow, arrived>>

Fallback ==
    /\ ~callerLow /\ callerLow' = TRUE
    /\ UNCHANGED <<phase, opening, floor, rx, arrived>>

\* An intact, in-time session request after BOTH fallbacks. A loss
\* need not connect: the session window may simply expire instead.
Probe ==
    /\ phase = "released" /\ callerLow /\ ~arrived
    /\ arrived' = TRUE
    /\ phase' = IF rx = floor THEN "connected" ELSE phase
    /\ UNCHANGED <<opening, floor, rx, callerLow>>

Expire ==
    /\ phase = "released" /\ phase' = "idle" /\ rx' = "broadcast"
    /\ UNCHANGED <<opening, floor, callerLow, arrived>>

Next == Exhaust \/ Release \/ Fallback \/ Probe \/ Expire
        \/ (phase \in {"connected","idle"} /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

HoldRung == phase \in {"accepting","holding"} => rx = opening
LateProbe == arrived => phase = "connected"
Restored == phase = "idle" => rx = "broadcast"
=======================================================================
