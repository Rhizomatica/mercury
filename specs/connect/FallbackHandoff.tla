------------------------ MODULE FallbackHandoff --------------------------
EXTENDS Naturals
CONSTANT Mutant

\* The callee is LISTENING after the ACCEPT timer ran out. If we sent
\* an ACCEPT, the bandwidth is still set and the first frame of the old
\* session can race with a CALL. Otherwise there is no first frame and
\* a fresh CALL has to set the bandwidth. Track the validated CRC seed
\* symbolically: distinct answers use distinct seeds; no CRC collisions.
Old == <<"A", 1, "P">>
VARIABLES who, fresh, allowed, sent, state, peer, seed, widthSet, called, frame,
           answered, current, touched
vars == <<who, fresh, allowed, sent, state, peer, seed, widthSet, called, frame,
           answered, current, touched>>

Init ==
    /\ who \in ({"A","B"} \X {1,2} \X {"P","S"})
    /\ fresh \in BOOLEAN /\ allowed \in BOOLEAN
    /\ sent \in BOOLEAN /\ (sent \/ fresh)
    /\ state = "listening" /\ peer = Old /\ seed = (IF sent THEN "old" ELSE "none") /\ widthSet = sent
    /\ called = FALSE /\ frame = FALSE
    /\ answered = FALSE /\ current = FALSE /\ touched = FALSE

Same == CASE Mutant = "sid" -> who[2] = peer[2]
          [] Mutant = "station" -> who[1] = peer[1]
          [] Mutant = "local" -> who[1] = peer[1] /\ who[2] = peer[2]
          [] OTHER -> who = peer
Repeat == Same /\ (sent \/ Mutant = "empty")
Call ==
    /\ ~called /\ state = "listening"
    /\ called' = TRUE
    /\ IF (fresh \/ Mutant = "late") /\ (allowed \/ Mutant = "refused")
       THEN /\ state' = "accepting" /\ peer' = who
            /\ seed' = IF Mutant = "carry" \/ (sent /\ Repeat /\ Mutant # "drop")
                       THEN "old" ELSE "none"
            /\ widthSet' = IF Repeat THEN widthSet ELSE TRUE
       ELSE UNCHANGED <<state, peer, seed, widthSet>>
    /\ UNCHANGED <<who, fresh, allowed, sent, frame, answered, current, touched>>

\* The answer may be a repeat, with the same seed. A replacement gets
\* a fresh one. An old frame can be dispatched on either side of Answer.
Answer ==
    /\ state = "accepting" /\ ~answered /\ answered' = TRUE
    /\ seed' = IF seed = "none" THEN "new" ELSE seed
    /\ UNCHANGED <<who, fresh, allowed, sent, state, peer, widthSet, called,
                   frame, current, touched>>

\* An RX_CAROUSEL checked under the original answer. On a mismatch
\* neither connect nor touch last_rx_ms.
First ==
    /\ sent /\ ~frame /\ state # "connected" /\ frame' = TRUE
    /\ LET match == seed = "old" \/ (Mutant = "any" /\ seed # "none")
       IN /\ state' = IF match THEN "connected" ELSE state
          /\ touched' = (match \/ Mutant = "clock")
    /\ UNCHANGED <<who, fresh, allowed, sent, peer, seed, widthSet, called,
                   answered, current>>

\* A valid frame of the answer now in effect, possibly after an old one.
Current ==
    /\ answered /\ ~current /\ state = "accepting" /\ current' = TRUE
    /\ state' = IF Mutant = "stuck" /\ frame THEN state ELSE "connected"
    /\ UNCHANGED <<who, fresh, allowed, sent, peer, seed, widthSet, called,
                   answered, frame, touched>>

Next == Call \/ Answer \/ First \/ Current \/ ((frame \/ called) /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoHandoff == state = "connected" /\ ~current => peer = Old
KeepOriginal == frame /\ peer = Old => state = "connected"
NoTakeover == called /\ ~(fresh /\ allowed) =>
              (peer = Old /\ (frame \/ state = "listening"))
Pending == called /\ fresh /\ allowed /\ ~frame /\ ~current =>
           state = "accepting" /\ peer = who /\ widthSet
OldClock == touched => seed = "old"
KeepCurrent == current => state = "connected"
=============================================================================
