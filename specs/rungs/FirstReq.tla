----------------------------- MODULE FirstReq ------------------------------
(*
  S's first REQ about a round, before any keydown id is reused, and the
  same REQ again when S's answer was lost. The round can be M's very
  first keydown or come after unrelated polls.
  A two-way poll can identify it even when S hears no data. Count the
  extra losses attributed by s_answer, not the measurement in the
  original slot. Use the full four-bit fields, a superset of the
  per-rung limits in decode_ctl.
*)
EXTENDS Integers
CONSTANT Fault
VARIABLES id, frames, heard, rx, charged, asks
vars == <<id, frames, heard, rx, charged, asks>>
None == 255

Init ==
    /\ id \in 0..15
    /\ frames \in 0..15
    /\ heard = "waiting"
    /\ rx = IF Fault = "zero" THEN 0 ELSE None
    /\ charged = 0
    /\ asks = 0

Receive ==
    /\ heard = "waiting"
    /\ heard' \in (IF frames = 0 THEN {"none"} ELSE {"none","data","header"})
    /\ rx' = IF heard' = "none" \/ (heard' = "header" /\ Fault = "header")
             THEN rx ELSE id
    /\ UNCHANGED <<id,frames,charged,asks>>

Request ==
    /\ heard # "waiting" /\ asks < 2
    /\ asks' = asks + 1
    /\ LET unheard == (id # rx \/ (id = 0 /\ Fault = "always")) /\ frames > 0
       IN /\ charged' = charged + IF unheard THEN (IF Fault = "one" THEN 1 ELSE frames) ELSE 0
          /\ rx' = IF unheard /\ rx = None /\ Fault # "repeat" THEN id ELSE rx
    /\ UNCHANGED <<id,frames,heard>>

Next == Receive \/ Request \/ (asks = 2 /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

CountMissing == asks > 0 /\ heard = "none" => charged = frames
NoDoubleCharge == asks > 0 /\ heard \in {"data","header"} => charged = 0
=============================================================================
