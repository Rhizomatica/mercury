----------------------------- MODULE FirstReq ------------------------------
(*
  S's first REQ about a round, before any keydown id is reused. The
  round can be M's very first keydown or come after unrelated polls.
  A two-way poll can identify it even when S hears no data. Count the
  extra losses attributed by s_answer, not the measurement in the
  original slot. Use the full four-bit fields, a superset of the
  per-rung limits in decode_ctl.
*)
EXTENDS Integers
CONSTANT Fault
VARIABLES id, frames, heard, rx, charged
vars == <<id, frames, heard, rx, charged>>
None == 255

Init ==
    /\ id \in 0..15
    /\ frames \in 0..15
    /\ heard = "waiting"
    /\ rx = IF Fault = "zero" THEN 0 ELSE None
    /\ charged = -1

Receive ==
    /\ heard = "waiting"
    /\ heard' \in (IF frames = 0 THEN {"none"} ELSE {"none","data","header"})
    /\ rx' = IF heard' = "none" \/ (heard' = "header" /\ Fault = "header")
             THEN rx ELSE id
    /\ UNCHANGED <<id,frames,charged>>

Request ==
    /\ heard # "waiting" /\ charged = -1
    /\ charged' = IF (id # rx \/ (id = 0 /\ Fault = "always")) /\ frames > 0
                  THEN (IF Fault = "one" THEN 1 ELSE frames) ELSE 0
    /\ UNCHANGED <<id,frames,heard,rx>>

Next == Receive \/ Request \/ (charged # -1 /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

CountMissing == charged # -1 /\ heard = "none" => charged = frames
NoDoubleCharge == charged # -1 /\ heard \in {"data","header"} => charged = 0
=============================================================================
