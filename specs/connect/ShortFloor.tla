----------------------------- MODULE ShortFloor -----------------------------
\* Complement to ConnectHandshake's bandwidth checks. Both hosts ask wide;
\* the ACCEPT carrier and the reading it reports may still select 500 Hz.
\* Positive tenths of dB below zero, either side of the rounding boundary.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, first, latest, narrowC, narrowE, wire, floorE, floorC
vars == <<phase, first, latest, narrowC, narrowE, wire, floorE, floorC>>

\* snr_byte and narrow_floor both use lrintf (nearest, ties to even).
DB(x) == IF x % 20 = 5 THEN x \div 10 ELSE (x + 5) \div 10
Report(x) == IF ~narrowE /\ DB(x) >= 11 THEN 10 ELSE DB(x)
Floor(x) == IF x >= 11 THEN 500 ELSE 1000

Init ==
    /\ phase = "call" /\ first \in {60,130} /\ latest \in {60,104,105,106,130}
    /\ narrowC \in BOOLEAN /\ narrowE \in BOOLEAN
    /\ wire = 0 /\ floorE = 0 /\ floorC = 0

\* A repeat on mode 106, possibly after the ACCEPT fallback.
Accept ==
    /\ phase = "call" /\ phase' = "accept"
    /\ LET x == IF Mutant = "stale" THEN first ELSE latest
           sent == IF Mutant = "unclamped" THEN DB(x) ELSE Report(x)
       IN /\ wire' = sent
          /\ floorE' = IF Mutant = "raw" /\ narrowE THEN Floor(x \div 10)
                       ELSE Floor(sent)
    /\ UNCHANGED <<first, latest, narrowC, narrowE, floorC>>

Receive ==
    /\ phase = "accept" /\ phase' = "done"
    /\ floorC' = IF ~narrowC /\ Floor(wire) = 500 /\ Mutant # "wide"
                 THEN 0 ELSE Floor(wire)
    /\ UNCHANGED <<first, latest, narrowC, narrowE, wire, floorE>>

Next == Accept \/ Receive \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

Fresh == phase # "call" /\ narrowE => wire = DB(latest)
WideAnswer == ~narrowE => floorE # 500
WideCaller == ~narrowC => floorC # 500
Agreement == phase = "done" /\ floorC # 0 => floorC = floorE
=============================================================================
