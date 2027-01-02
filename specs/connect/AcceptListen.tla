------------------------- MODULE AcceptListen -------------------------
\* From a keyed ACCEPT to S's first session frame. M's control frames
\* can all be lost. An intact frame on the original mode or the floor
\* may span release of the host. Expiry can still win the race.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, opening, floor, rx, extra, low, frame, tuned,
          intact, joined, delivered, piece, heard
vars == <<phase,opening,floor,rx,extra,low,frame,tuned,
          intact,joined,delivered,piece,heard>>
Waiting == phase \in {"holding","released"}
None == "off"
OnAir == frame # None
Ours == frame \in {"request","data"}
Other == IF floor = "MFSK" THEN "MFSK500" ELSE "MFSK"
Payload(p) == IF p = "released" /\ Mutant = "move" THEN floor ELSE opening
Listener(p) == IF Mutant = "keep" \/ Payload(p) = floor THEN None ELSE floor

Init ==
    /\ phase = "accepting" /\ low = FALSE
    /\ floor \in {"MFSK", "MFSK500"}
    /\ opening \in {"payload", floor} /\ rx = opening /\ extra = None
    /\ frame = None /\ tuned = None /\ intact = TRUE
    /\ joined = FALSE /\ delivered = FALSE /\ heard = FALSE /\ piece = opening

\* The retries can run out either side of the PENDING hold deadline.
Exhaust ==
    /\ phase = "accepting"
    /\ phase' \in {"holding", "released"}
    /\ rx' = Payload(phase') /\ extra' = Listener(phase')
    /\ intact' = ~(OnAir /\ low /\ Ours /\ opening # floor /\ Mutant = "reset")
    /\ UNCHANGED <<opening,floor,low,frame,tuned,joined,delivered,piece,heard>>

Release ==
    /\ phase = "holding" /\ phase' = "released"
    /\ rx' = Payload(phase') /\ extra' = Listener(phase')
    /\ intact' = (intact /\ ~(OnAir /\ ((Mutant = "flush" /\ Ours) \/
                                        (Mutant = "call" /\ frame = "call"))))
    /\ UNCHANGED <<opening,floor,low,frame,tuned,joined,delivered,piece,heard>>

Fallback ==
    /\ ~low /\ ~OnAir /\ (Waiting \/ phase = "accepting")
    /\ low' = TRUE
    /\ UNCHANGED <<phase,opening,floor,rx,extra,frame,tuned,intact,joined,delivered,piece,heard>>

\* The CALL listener is already fed while accepting. Changing which
\* CRCs it accepts must not discard the symbols it has collected. Only
\* model frames that finish after retries end and the policy is applied.
Begin ==
    /\ (Waiting \/ phase = "accepting") /\ ~OnAir
    /\ frame' \in {"request","data","call","other","stale"}
    /\ tuned' = CASE frame' = "call" -> floor
                  [] frame' = "other" -> Other
                  [] frame' = "stale" -> floor
                  [] OTHER -> IF low THEN floor ELSE opening
    /\ UNCHANGED <<phase,opening,floor,rx,extra,low,intact,joined,delivered,piece,heard>>

\* CALL is an unseeded frame. Other is a seeded frame on the wrong
\* floor. Stale is a frame a listener queued for a prior seed. Model
\* the dispatch decision, not a second call or the queue's timing.
Finish ==
    /\ Waiting /\ OnAir /\ phase' = "done"
    /\ heard' = (intact /\ (frame = "call" \/ tuned \in {rx,extra} \/
                              (Mutant = "both" /\ tuned = Other)))
    /\ joined' = (heard' /\ frame # "call" /\
                    (frame # "stale" \/ Mutant = "queue"))
    /\ rx' = IF joined' /\ Mutant # "rebind" THEN tuned ELSE opening
    /\ delivered' = (joined' /\ frame = "data" /\ rx' = tuned)
    /\ piece' = IF joined' /\ Mutant = "resize" THEN tuned ELSE piece
    /\ extra' = None
    /\ UNCHANGED <<opening,floor,low,frame,tuned,intact>>

Expire ==
    /\ phase = "released" /\ phase' = "idle"
    /\ rx' = "broadcast" /\ extra' = IF Mutant = "linger" THEN extra ELSE None
    /\ UNCHANGED <<opening,floor,low,frame,tuned,intact,joined,delivered,piece,heard>>

Next == Exhaust \/ Release \/ Fallback \/ Begin \/ Finish \/ Expire
        \/ (phase \in {"done","idle"} /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

HoldRung == phase \in {"accepting","holding"} => rx = opening
InFlight == Waiting /\ OnAir /\ Ours => intact
EarlyCaller == phase = "done" /\ Ours /\ ~low => joined
LateProbe == phase = "done" /\ Ours /\ low => joined
CallKept == phase = "done" /\ frame = "call" => heard /\ ~joined
OnlyOwn == joined => Ours
FirstData == joined /\ frame = "data" => delivered
SamePiece == piece = opening
Restored == phase = "idle" => rx = "broadcast" /\ extra = None
=======================================================================
