----------------------------- MODULE PSKProbe -----------------------------
(*
 * The extra choice in choose_level when measured goodput is positive.
 * Model a stable best rung after zero or one delivered frame and up to
 * four wholly missed rounds of one or two frames each. LV_DECAY is 4/5
 * per round; units of 1/625 are exact for these four updates.
 * A choice is counted only when scored, not every time the code asks.
 * No timing or prediction of how the goodput ordering changes.
 *)
EXTENDS Naturals
CONSTANT Fault
VARIABLES bw, deep, caller, best, allowed, prior, known, turns, misses, credit, probes

fixed == <<bw, deep, caller, best, allowed, prior, known>>
vars == <<fixed, turns, misses, credit, probes>>
Init ==
    /\ bw \in {500, 2300, 2750}
    /\ deep \in BOOLEAN /\ (bw = 500 => deep)
    /\ caller \in BOOLEAN /\ best \in 2..5 /\ allowed \in BOOLEAN
    /\ prior \in 0..1 /\ known \in BOOLEAN
    /\ turns = 0 /\ misses = 0 /\ credit = prior * 625 /\ probes = 0

\* 'deep' denotes the 500 Hz calling mode, also possible on wider
\* sessions. It changes the floor, not the mode at level 2.
\* level_of_mode(PSK3) is 2 even when the session ladder has no PSK3.
Mode == IF bw = 500 THEN "DATAC4" ELSE "PSK3"
Try == /\ (~caller \/ Fault = "caller")
       /\ (Mode = "PSK3" \/ Fault = "index")
       /\ (~deep \/ Fault # "floor")
       /\ best > 2 /\ best <= 4 /\ allowed
       /\ misses >= 2 /\ (2 * credit < 625 \/ Fault = "ignore")
       /\ ((~known /\ probes = 0) \/ Fault = "again")

Miss ==
    /\ turns < 4 /\ turns' = turns + 1
    /\ \E n \in 1..2: misses' = misses + n
    /\ credit' = (credit * 4) \div 5
    /\ UNCHANGED <<probes, fixed>>

Probe == /\ Try /\ probes < 2 /\ probes' = probes + 1
         /\ UNCHANGED <<turns, misses, credit, fixed>>
Next == Miss \/ Probe \/ UNCHANGED vars
Spec == Init /\ [][Next]_vars

OnPSK == probes > 0 => bw # 500
OnlyS == probes > 0 => ~caller
Once == probes <= 1 /\ (known => probes = 0)
\* A single success still has 0.512 frames of credit after three losses.
Recent == prior = 1 /\ turns < 4 => probes = 0
Eligible == probes > 0 => allowed /\ best \in {3,4} /\ misses >= 2
Ready == ~caller /\ bw # 500 /\ allowed /\ ~known /\ probes = 0 /\
         best \in {3,4} /\ misses >= 2 /\ (prior = 0 \/ turns = 4) => Try
=============================================================================
