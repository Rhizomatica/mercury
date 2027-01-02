--------------------------- MODULE FinalReceipt ---------------------------
EXTENDS Naturals
\* The ordinary final ACK was erased. One direction, a fixed session, and
\* only the last opened block. A bad block check or a different session
\* cannot furnish a matching check (no corruption aliases in this model).
CONSTANT Mutant
VARIABLES number, sender, phase, complete, delivered, snapshot, frame, retired, aborted
vars == <<number, sender, phase, complete, delivered, snapshot, frame, retired, aborted>>

Init ==
    /\ number \in {1, 257, 4095, 4096}
    /\ sender \in {"ready", "short", "multiple", "disabled"}
    /\ phase = "open"
    /\ complete = FALSE /\ delivered = FALSE /\ snapshot = 0
    /\ frame = "none" /\ retired = FALSE /\ aborted = FALSE

\* A verified block can finish during drain, when the carousel still runs
\* but the host receives nothing. Partial data never takes this step.
Finish ==
    /\ phase \in {"open", "draining"} /\ ~complete /\ sender # "short"
    /\ complete' = TRUE
    /\ delivered' = (phase = "open")
    /\ UNCHANGED <<number, sender, phase, snapshot, frame, retired, aborted>>

HangUp ==
    /\ phase = "open"
    /\ phase' = "draining"
    /\ snapshot' = IF complete /\ number <= 4095 THEN number ELSE 0
    /\ UNCHANGED <<number, sender, complete, delivered, frame, retired, aborted>>

\* Closing the control socket after DISCONNECT can issue a second
\* normal hang-up. It must not replace the first snapshot. Only ABORT
\* withdraws an unsent receipt; further hang-ups cannot restore it.
HangUpAgain ==
    /\ phase \in {"draining", "linger"}
    /\ snapshot' = CASE Mutant = "erase" -> 0
                      [] Mutant = "refresh" /\ complete /\ number <= 4095 -> number
                      [] OTHER -> snapshot
    /\ UNCHANGED <<number, sender, phase, complete, delivered, frame, retired, aborted>>

Abort ==
    /\ phase \in {"draining", "linger"} /\ ~aborted
    /\ aborted' = TRUE
    /\ snapshot' = IF Mutant = "abort" THEN snapshot ELSE 0
    /\ UNCHANGED <<number, sender, phase, complete, delivered, frame, retired>>

\* The original DISCONNECT also went unheard. A callee retains the
\* session while listening for a poll. A stale ACCEPT is not a poll.
Linger ==
    /\ phase = "draining" /\ phase' = "linger"
    /\ snapshot' = IF Mutant = "forget" THEN 0 ELSE snapshot
    /\ UNCHANGED <<number, sender, complete, delivered, frame, retired, aborted>>

\* Model old peers, loss and mismatches separately. A block 256 earlier
\* can have the very same data, low id and check as the outstanding one.
Receipt(f) ==
    CASE f = "current" -> IF Mutant = "late" /\ complete THEN number ELSE snapshot
      [] f = "poll" -> snapshot
      [] f = "stale" -> IF Mutant = "stale" THEN snapshot ELSE 0
      [] f = "old" -> IF number > 256 THEN number - 256 ELSE 0
      [] f \in {"reflected", "otherCheck"} -> number
      [] OTHER -> 0

Accept(f) ==
    LET r == Receipt(f) IN
    /\ sender = "ready" /\ number <= 4095
    /\ \/ /\ f \in {"current", "poll", "stale", "old"} /\ r > 0
          /\ IF Mutant = "wrap" THEN r % 256 = number % 256 ELSE r = number
       \/ (Mutant = "plain" /\ f = "legacy")

End ==
    /\ phase \in {"draining", "linger"}
    /\ phase' = "done"
    /\ frame' \in (IF phase = "linger"
                   THEN {"poll", "stale", "lost"}
                   ELSE {"current", "old", "reflected", "otherCheck", "legacy", "lost"})
    /\ retired' = Accept(frame')
    /\ UNCHANGED <<number, sender, complete, delivered, snapshot, aborted>>

Next == Finish \/ HangUp \/ HangUpAgain \/ Abort \/ Linger \/ End \/
        (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoFalseAck == retired => (delivered /\ frame \in {"current", "poll"} /\
                          number <= 4095 /\ sender = "ready")
NoAfterAbort == aborted => snapshot = 0
Recovers == (phase = "done" /\ frame \in {"current", "poll"} /\ delivered /\ ~aborted /\
             number <= 4095 /\ sender = "ready") => retired
===========================================================================
