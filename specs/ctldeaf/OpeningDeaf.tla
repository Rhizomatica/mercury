--------------------------- MODULE OpeningDeaf ---------------------------
\* Companion to CtlDeaf. The latter follows local readings and asks.
\* Here a validated MFSK frame carries the other end's deaf bit; its
\* falling edge also releases HARD in frame_heard. Assume a pattern
\* decoder and a valid connect reading. Enter only if the ordinary
\* reading has NOT already selected SNR/LOSS/HARD/MFSK_TX.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, caller, history, ofdm, report, data, floor, silent, steady,
          peer, hard, follow, other
vars == <<phase, caller, history, ofdm, report, data, floor, silent, steady,
          peer, hard, follow, other>>

Init ==
    /\ phase = "opening" /\ hard = FALSE
    /\ caller \in BOOLEAN
    /\ ofdm \in BOOLEAN                        \* a prior OFDM rung has p_ok > 0
    /\ history \in {"none", "mfsk", "psk", "other"}  \* snr_ms / snr_data_mode
    /\ report \in {"none", "separate", "inline", "older"}
    /\ (report \in {"inline", "older"} => history \in {"mfsk", "psk"})
    /\ data \in BOOLEAN                       \* rx_data_lv >= 0
    /\ floor \in BOOLEAN                      \* peer_ctl_deaf before RX
    /\ silent \in BOOLEAN                     \* elapsed >= S_FALLBACK_MS
    /\ steady \in BOOLEAN                     \* within SNR_GATE_DB
    /\ peer \in BOOLEAN                       \* received deaf bit
    /\ follow \in {"mfsk","psk","ofdm"}
    /\ other \in BOOLEAN                      \* next received deaf bit

\* The initial message may itself have used MFSK. On M, the first
\* answer on the floor may carry a report before any payload arrives.
FirstAnswer == caller /\ floor /\ (~data \/ Mutant = "anyData")
\* peer_snr_ms <= peer_data_ms: an embedded report, or one followed by
\* more payload. Only a separate, newer report blocks this exception.
NoControl == report = "none" \/ (report \in {"inline", "older"} /\ Mutant # "inline")
Frame ==
    /\ phase = "opening" /\ phase' = "control"
    /\ hard' = (peer /\ steady /\ history # "other" /\ (NoControl \/ FirstAnswer)
                /\ (~ofdm \/ Mutant = "forget")
                /\ (silent \/ Mutant = "early"))
    /\ UNCHANGED <<caller, history, ofdm, report, data, floor, silent, steady,
                   peer, follow, other>>

\* Holding or releasing the newly established HARD state only.
Subsequent ==
    /\ phase = "control" /\ phase' = "done"
    /\ hard' = (hard /\ follow # "ofdm" /\ (other \/ Mutant = "sticky"))
    /\ UNCHANGED <<caller, history, ofdm, report, data, floor, silent, steady,
                   peer, follow, other>>

Next == Frame \/ Subsequent \/ (phase = "done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

NoPrematureFloor == hard => silent /\ steady /\ peer /\ history # "other" /\ ~ofdm
PriorReport == hard /\ report = "separate" => caller /\ floor /\ ~data
Released == phase = "done" /\ (~other \/ follow = "ofdm") => ~hard
\* On a sustained blackout, the next control request must still ask
\* for MFSK. A PSK payload is not evidence that DATAC16 works.
Recovers == phase # "opening" /\ history # "other" /\ ~ofdm /\ report # "separate" /\ peer
            /\ silent /\ steady /\ (phase = "control" \/ (other /\ follow # "ofdm"))
            => hard
=============================================================================
