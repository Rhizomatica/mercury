------------------------ MODULE FallbackHandoff --------------------------
EXTENDS Naturals
CONSTANT Mutant

\* The callee is LISTENING after the ACCEPT timer ran out. If we sent
\* an ACCEPT, the bandwidth is still set and the first frame of the old
\* session can race with a CALL. Otherwise there is no first frame and
\* a fresh CALL has to set the bandwidth. Stop before the next ACCEPT.
Old == <<"A", 1, "P">>
VARIABLES who, fresh, allowed, sent, state, peer, seeded, widthSet, called, frame
vars == <<who, fresh, allowed, sent, state, peer, seeded, widthSet, called, frame>>

Init ==
    /\ who \in ({"A","B"} \X {1,2} \X {"P","S"})
    /\ fresh \in BOOLEAN /\ allowed \in BOOLEAN
    /\ sent \in BOOLEAN /\ (sent \/ fresh)
    /\ state = "listening" /\ peer = Old /\ seeded = sent /\ widthSet = sent
    /\ called = FALSE /\ frame = FALSE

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
            /\ seeded' = (Mutant = "carry" \/ (seeded /\ Repeat /\ Mutant # "drop"))
            /\ widthSet' = IF Repeat THEN widthSet ELSE TRUE
       ELSE UNCHANGED <<state, peer, seeded, widthSet>>
    /\ UNCHANGED <<who, fresh, allowed, sent, frame>>

\* RX_CAROUSEL has passed the old CRC. Its event contains no station
\* name or session number. Each state gates the event on a live seed.
First ==
    /\ sent /\ ~frame /\ frame' = TRUE
    /\ state' = IF seeded THEN "connected" ELSE state
    /\ UNCHANGED <<who, fresh, allowed, sent, peer, seeded, widthSet, called>>

Next == Call \/ First \/ ((frame \/ called) /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoHandoff == state = "connected" => peer = Old
KeepOriginal == frame /\ peer = Old => state = "connected"
NoTakeover == called /\ ~(fresh /\ allowed) =>
              (peer = Old /\ (frame \/ state = "listening"))
Pending == called /\ fresh /\ allowed /\ ~frame =>
           state = "accepting" /\ peer = who /\ widthSet
=============================================================================
