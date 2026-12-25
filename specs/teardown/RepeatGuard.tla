--------------------------- MODULE RepeatGuard ---------------------------
(* Refinement of RepeatEnd.MoveOn for an incoming CALL while a repeat    *)
(* answer is owed. Start just after the first answer left the modem.    *)
(* The accepting FSM uses a nonzero seed as proof it sent ACCEPT; the   *)
(* RX_CAROUSEL event itself has no session identifier.                  *)
EXTENDS TLC
CONSTANT KeepOld
VARIABLES phase, seed, accepted
vars == <<phase, seed, accepted>>

Init == /\ phase = "listening" /\ seed = "none" /\ accepted = FALSE
Repeat == /\ phase = "listening"
          /\ phase' = "guard" /\ seed' = "old" /\ UNCHANGED accepted
GuardDue == /\ phase = "guard" /\ phase' = "answer"
            /\ UNCHANGED <<seed, accepted>>
Complete == /\ phase = "answer" /\ phase' = "listening"
            /\ seed' = "none" /\ UNCHANGED accepted
Call == /\ phase \in {"listening", "guard", "answer"}
        /\ phase' = "accepting" /\ seed' = IF KeepOld THEN seed ELSE "none"
        /\ UNCHANGED accepted
Accept == /\ phase = "accepting" /\ ~accepted
          /\ accepted' = TRUE /\ seed' = "new" /\ UNCHANGED phase
Carousel == /\ phase = "accepting" /\ seed # "none"
            /\ phase' = "connected" /\ UNCHANGED <<seed, accepted>>
Next == Repeat \/ GuardDue \/ Complete \/ Call \/ Accept \/ Carousel
Spec == Init /\ [][Next]_vars
BeforeConnected == phase = "connected" => accepted /\ seed = "new"
FreshCall == phase = "accepting" /\ ~accepted => seed = "none"
NeverUp == phase # "connected"
=========================================================================
