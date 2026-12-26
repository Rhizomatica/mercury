--------------------------- MODULE FinalReceipt ---------------------------
EXTENDS Naturals
\* The ordinary final ACK was erased. One direction, a fixed session, and
\* only the last opened block. A bad block check or a different session
\* cannot furnish a matching check (no corruption aliases in this model).
CONSTANT Mutant
VARIABLES number, sender, phase, complete, delivered, snapshot, frame, retired
vars == <<number, sender, phase, complete, delivered, snapshot, frame, retired>>

Init ==
    /\ number \in {1, 257, 4095, 4096}
    /\ sender \in {"ready", "short", "multiple", "disabled"}
    /\ phase = "open"
    /\ complete = FALSE /\ delivered = FALSE /\ snapshot = 0
    /\ frame = "none" /\ retired = FALSE

\* A verified block can finish during drain, when the carousel still runs
\* but the host receives nothing. Partial data never takes this step.
Finish ==
    /\ phase \in {"open", "draining"} /\ ~complete /\ sender # "short"
    /\ complete' = TRUE
    /\ delivered' = (phase = "open")
    /\ UNCHANGED <<number, sender, phase, snapshot, frame, retired>>

HangUp ==
    /\ phase = "open"
    /\ phase' = "draining"
    /\ snapshot' = IF complete /\ number <= 4095 THEN number ELSE 0
    /\ UNCHANGED <<number, sender, complete, delivered, frame, retired>>

\* Model old peers, loss and mismatches separately. A block 256 earlier
\* can have the very same data, low id and check as the outstanding one.
Receipt(f) ==
    CASE f = "current" -> IF Mutant = "late" /\ complete THEN number ELSE snapshot
      [] f = "old" -> IF number > 256 THEN number - 256 ELSE 0
      [] f \in {"reflected", "otherCheck"} -> number
      [] OTHER -> 0

Accept(f) ==
    LET r == Receipt(f) IN
    /\ sender = "ready" /\ number <= 4095
    /\ \/ /\ f \in {"current", "old"} /\ r > 0
          /\ IF Mutant = "wrap" THEN r % 256 = number % 256 ELSE r = number
       \/ (Mutant = "plain" /\ f = "legacy")

End ==
    /\ phase = "draining"
    /\ phase' = "done"
    /\ frame' \in {"current", "old", "reflected", "otherCheck", "legacy", "lost"}
    /\ retired' = Accept(frame')
    /\ UNCHANGED <<number, sender, complete, delivered, snapshot>>

Next == Finish \/ HangUp \/ End \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoFalseAck == retired => (delivered /\ frame = "current" /\
                          number <= 4095 /\ sender = "ready")
Recovers == (phase = "done" /\ frame = "current" /\ delivered /\
             number <= 4095 /\ sender = "ready") => retired
===========================================================================
