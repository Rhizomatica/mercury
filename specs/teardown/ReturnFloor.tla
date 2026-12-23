---------------------------- MODULE ReturnFloor -----------------------------
(***************************************************************************)
(* One-way loss after a successful connect. M's polls and requests keep   *)
(* arriving. They restart S's fallback timer but an erased answer does    *)
(* not restart M's. At M's fallback can S hear both a seeded ask and a    *)
(* plain DISCONNECT on the negotiated floor? Model decoder availability,  *)
(* not reception in noise, symbol timing, or the choice of a TX slot.     *)
(***************************************************************************)
EXTENDS Naturals
CONSTANT Mutant
VARIABLES local, floor, silenceM, silenceS, last, rung, anchor, aux, seeded

vars == <<local, floor, silenceM, silenceS, last, rung, anchor, aux, seeded>>
Modes == {"wide", "narrow"}
Asks == {"req", "poll", "done"}
Init ==
    /\ local \in Modes
    /\ floor \in IF local = "wide" THEN Modes ELSE {"narrow"}
    /\ silenceM = 0 /\ silenceS = 0
    /\ last = "start" /\ anchor = "poll"   \* ANC_POLL is zero
    /\ rung = "data" /\ aux = "off" /\ seeded = FALSE

\* The event just decoded supersedes the last anchor. M can still have
\* heard no answer, even as S sends another. In the actual session a
\* fallback to MFSK can also occur before the silence timer expires.
Receive ==
    /\ last' \in (Asks \cup {"round", "both", "pattern", "end"})
    /\ anchor' = last'
    /\ silenceS' = 0
    /\ silenceM' \in {0, silenceM}
    /\ rung' \in {floor, "data"}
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
    LET need == /\ anchor' \in Asks
                /\ last' # "start" \/ Mutant = "zero"
                /\ Mutant # "old"
        mode == IF Mutant = "own" THEN local' ELSE floor'
    IN  /\ aux' = IF need /\ (rung' # mode \/ Mutant = "double") THEN mode ELSE "off"
        /\ seeded' = (aux' # "off" /\ Mutant # "plain")

Next == (Receive \/ Tick) /\ Dispatch

\* At the caller's fallback the decoder that hears a plain DISCONNECT
\* must also be able to check the session CRC on an ask.
NeedFloor == last \in Asks /\ silenceM = 3
HearDisconnect == NeedFloor => (rung = floor \/ aux = floor)
HearAsk == NeedFloor => (rung = floor \/ (aux = floor /\ seeded))
OneDecoder == aux # "off" => aux # rung
OnlyAfterAsk == aux # "off" => last \in Asks
=============================================================================
