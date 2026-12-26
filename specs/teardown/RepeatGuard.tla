--------------------------- MODULE RepeatGuard ---------------------------
(* Refinement of RepeatEnd.MoveOn for an incoming CALL while a repeat    *)
(* answer is owed. Start just after the first answer left the modem.    *)
(* The accepting FSM uses a nonzero seed as proof it sent ACCEPT; the   *)
(* RX_CAROUSEL event itself has no session identifier.                  *)
EXTENDS TLC
CONSTANTS KeepOld, AllowLate
VARIABLES phase, seed, accepted, late
vars == <<phase, seed, accepted, late>>

Init == /\ phase = "listening" /\ seed = "none" /\ accepted = FALSE
        /\ late = FALSE
(* Events are handled before TIMER_RETRY: "due" is a real interval. *)
Due == /\ phase = "listening" /\ phase' = "due"
       /\ UNCHANGED <<seed, accepted, late>>
Expire == /\ phase = "due" /\ phase' = "off"
          /\ UNCHANGED <<seed, accepted, late>>
Repeat == /\ (phase = "listening" \/ (AllowLate /\ phase = "due"))
          /\ late' = (phase = "due")
          /\ phase' = "guard" /\ seed' = "old" /\ UNCHANGED accepted
GuardDue == /\ phase = "guard" /\ phase' = "answer"
            /\ UNCHANGED <<seed, accepted, late>>
Complete == /\ phase = "answer" /\ phase' = "listening"
            /\ seed' = "none" /\ UNCHANGED <<accepted, late>>
Call == /\ phase \in {"listening", "guard", "answer", "due", "off"}
        /\ phase' = "accepting" /\ seed' = IF KeepOld THEN seed ELSE "none"
        /\ UNCHANGED <<accepted, late>>
Accept == /\ phase = "accepting" /\ ~accepted
          /\ accepted' = TRUE /\ seed' = "new" /\ UNCHANGED <<phase, late>>
Carousel == /\ phase = "accepting" /\ seed # "none"
            /\ phase' = "connected" /\ UNCHANGED <<seed, accepted, late>>
Next == Due \/ Expire \/ Repeat \/ GuardDue \/ Complete \/ Call \/ Accept \/ Carousel
Spec == Init /\ [][Next]_vars
InTime == ~late
BeforeConnected == phase = "connected" => accepted /\ seed = "new"
FreshCall == phase = "accepting" /\ ~accepted => seed = "none"
NeverUp == phase # "connected"
=========================================================================
