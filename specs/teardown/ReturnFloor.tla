---------------------------- MODULE ReturnFloor -----------------------------
(***************************************************************************)
(* One-way loss after a successful connect. M's polls and requests keep   *)
(* arriving. They restart S's fallback timer but an erased answer does    *)
(* not restart M's. At M's fallback can S hear both a seeded ask and a    *)
(* plain DISCONNECT on the negotiated floor, and take a resumed round?    *)
(* Model decoder availability through a resumed round and its handover,   *)
(* not reception in noise, symbol timing, or the choice of a TX slot.     *)
(***************************************************************************)
EXTENDS Naturals
CONSTANT Mutant
VARIABLES local, floor, silenceM, silenceS, last, rung, anchor, aux, seeded, offer

vars == <<local, floor, silenceM, silenceS, last, rung, anchor, aux, seeded, offer>>
Modes == {"wide", "narrow"}
Asks == {"req", "poll", "done"}
InRound == {"deaf", "tail", "lost"}
Init ==
    /\ local \in Modes
    /\ floor \in IF local = "wide" THEN Modes ELSE {"narrow"}
    /\ silenceM = 0 /\ silenceS = 0
    /\ last = "start" /\ anchor = "poll"   \* ANC_POLL is zero
    /\ offer = "none"
    /\ rung = "data" /\ aux = "off" /\ seeded = FALSE

\* The event just decoded supersedes the last anchor. M can still have
\* heard no answer, even as S sends another. In the actual session a
\* fallback to MFSK can also occur before the silence timer expires.
Receive ==
    /\ last' \in (Asks \cup {"round", "both", "pattern", "end"})
    /\ anchor' = last'
    /\ silenceS' = 0
    /\ silenceM' \in {0, silenceM}
    \* A caller's last acknowledgment carries no slot. The extra listener
    \* stops, but its DISCONNECT can still be on the negotiated floor.
    /\ rung' \in IF last' = "end" /\ Mutant # "end" THEN {floor} ELSE {floor, "data"}
    /\ UNCHANGED <<local, floor>>

\* Coarse silence epochs; S's timeout moves its sole payload decoder
\* to the floor. Hearing further requests can postpone this forever.
Tick ==
    /\ silenceS' = IF silenceS < 2 THEN silenceS + 1 ELSE 2
    /\ silenceM' = IF silenceM < 3 THEN silenceM + 1 ELSE 3
    /\ rung' = IF silenceS' = 2 THEN floor ELSE rung
    /\ UNCHANGED <<local, floor, last, anchor>>

\* car_listen_for_floor -> arq_get_runtime_snapshot -> modem's feed.
Dispatch ==
    LET need == /\ anchor' \in Asks \/ (anchor' = "round" /\ offer' \in InRound)
                /\ last' # "start" \/ Mutant = "zero"
                /\ Mutant # "old"
        mode == IF Mutant = "own" THEN local' ELSE floor'
    IN  /\ aux' = IF need /\ (rung' # mode \/ Mutant = "double") THEN mode ELSE "off"
        /\ seeded' = (aux' # "off" /\ Mutant # "plain")

\* M resumes its own data rather than asking again. The frame passed the
\* session and format checks. Only a timely control-deaf M round starts
\* the handoff; a reply slot belongs to the opposite direction.
Resume ==
    /\ rung = "data" /\ aux = floor /\ seeded
    /\ offer' \in {"deaf", "late", "busy", "normal", "reply", "empty", "inline", "other"}
    /\ LET take == (offer' = "deaf" /\ Mutant # "drop") \/ offer' = Mutant
       IN  /\ rung' = IF take /\ Mutant = "early" THEN floor ELSE rung
           /\ last' = IF take THEN "round" ELSE last
           /\ anchor' = last'
           /\ silenceS' = IF take THEN 0 ELSE silenceS
    /\ UNCHANGED <<local, floor, silenceM>>

\* The listener has the next preamble already. A fresh decoder may not.
\* The round ends before a silence timeout. Whether the tail decoded or
\* not, the first frame's prediction suffices to open the reply slot.
Tail ==
    /\ offer' \in {"tail", "lost"}
    /\ UNCHANGED <<local, floor, silenceM, silenceS, last, rung, anchor>>
Slot ==
    /\ offer' = "slot"
    /\ rung' = IF Mutant = "hold" /\ offer = "lost" THEN rung ELSE floor
    /\ UNCHANGED <<local, floor, silenceM, silenceS, last, anchor>>

Next == /\ CASE offer = "deaf" -> Tail \/ Slot
             [] offer \in {"tail", "lost"} -> Slot
             [] OTHER -> Resume \/ ((Receive \/ Tick) /\ offer' = "none")
        /\ Dispatch

\* At the caller's fallback the decoder that hears a plain DISCONNECT
\* must also be able to check the session CRC on an ask.
NeedFloor == last \in Asks /\ silenceM = 3
HearDisconnect == NeedFloor => (rung = floor \/ aux = floor)
HearAsk == NeedFloor => (rung = floor \/ (aux = floor /\ seeded))
OneDecoder == aux # "off" => aux # rung
OnlyAfterAsk == aux # "off" => last \in Asks \/ (last = "round" /\ offer \in InRound)
TakeRound == offer = "deaf" => anchor = "round"
HoldRound == offer \in InRound => rung = "data" /\ aux = floor /\ seeded
AfterSlot == offer = "slot" => rung = floor /\ aux = "off"
KeepRung == offer \notin (InRound \cup {"none", "slot"}) => rung = "data" /\ anchor \in Asks
AfterEnd == last = "end" => rung = floor /\ aux = "off"
=============================================================================
