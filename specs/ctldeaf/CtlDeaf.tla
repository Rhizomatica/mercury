------------------------------ MODULE CtlDeaf --------------------------------
(***************************************************************************)
(* When M, the caller, takes itself deaf to the control mode, and when it *)
(* stops: car_t.ctl_deaf in carousel.c (car_on_frame, ctl_deaf_on_asks,   *)
(* ctl_loss_expired).  Deaf, M says so in every frame it sends, and S's   *)
(* control goes on the MFSK floor.                                        *)
(*                                                                         *)
(*   band: where M's smoothed reading of S (snr_ema) sits, against        *)
(*   CTL_DEAF_ON_DB (-7.5), CTL_DEAF_OFF_DB (-6.0) and CTL_LOSS_OFF_DB    *)
(*   (-3.0): "low" < ON <= "hyst" < OFF <= "mid" < LOSS_OFF.                 *)
(*   "probe": [-3,+3); "high": from ARQ_SNR_MIN_CTL_FAST_DB.             *)
(*   The channel is free: any frame may read any band.                    *)
(*                                                                         *)
(*   deaf:                                                                 *)
(*     "snr"    the reading: set below ON, kept below OFF.                *)
(*     "hard"   the connect was heard only on MFSK: an MFSK or PSK       *)
(*              frame's reading does not clear it, an OFDM frame's does   *)
(*              (PSK3, differential, gets through where DATAC16 does not, *)
(*              #628 review).                                              *)
(*     "mfsktx" S transmits only MFSK: for good.                          *)
(*     "loss"   repeated misses while S is heard. Ends after LOSS_HOLD_MS *)
(*              (Hold ticks of CAR_T_F), outside BW500 at -3 dB or above, *)
(*              or on the next ask after a silent opening probe.          *)
(*                                                                         *)
(*   reqs: asks in a row including the next (capped at 5), fellBack: a   *)
(*   round unanswered, heard: S decoded within SILENT_MS. Any frame of S *)
(*   counts as heard; an answer also clears reqs and fellBack.           *)
(*   narrow: BW500. recent: valid DATAC16 control within S_FALLBACK_MS; *)
(*   expiration is nondeterministic. A strong reading alone says nothing *)
(*   about that control path when PSKC is unavailable (#863).            *)
(*   opening: "short" abstracts a complete single-frame request with no    *)
(*   full block or compression backlog. "queued" adds a later host write.  *)
(*   After any frame of S use "seen" until the session ends.               *)
(*   Trial: a probe still waiting, inferred from the existing state. The    *)
(*   model follows asks, not the physical duration of a reply slot.        *)
(*                                                                         *)
(* Not modelled: what S does with the report (it only picks the mode of  *)
(* its control), the reading's arithmetic (the bands stand for it), the  *)
(* rungs (specs/rungs), floor-round misses and the silence rule's own    *)
(* floor (FloorSilence). Model the ask path, with a valid SNR and a     *)
(* pattern-capable peer.                                                 *)
(*                                                                         *)
(* Properties:                                                             *)
(*   LossEnds       LOSS, once set, ends -- even if the reading stays in *)
(*                  "hyst" or "mid" for ever and asks keep going          *)
(*                  unanswered (it may be set again: each spell ends).    *)
(*   LossNeedsAsks  LOSS requires misses, S heard and a low enough       *)
(*                  reading, a return probe or the BW500 exception.       *)
(*   NarrowRecovers BW500 also sets LOSS at high SNR on enough misses.  *)
(*   OpeningRecovers a short opening in the probe band tries the return  *)
(*                   on ask 3 even if no frame followed ACCEPT.           *)
(*   OneSlot        no answer to this probe: end LOSS on the next ask. *)
(*   OtherHolds     an ordinary unanswered ask keeps the hold.           *)
(*   NarrowHolds    In BW500 only timer expiry may end LOSS (the silence *)
(*                  rule, not modelled, may make it "snr": still MFSK).   *)
(*   HardNeedsOfdm  HARD ends only on an OFDM frame (or for MFSK_TX,     *)
(*                  never: it cannot be left, by design).                 *)
(*   MfskTxStays    MFSK_TX is for good.                                  *)
(*                                                                         *)
(* Mutant: "none", the code; "nohold", LOSS held to the end of the       *)
(* session (#538 before review: ends only on "high"); "fellback", an     *)
(* unanswered round counted as a missed answer (also #538 before review); *)
(* "pskclears", a PSK frame's reading ends HARD (#628 before review);     *)
(* "snrgate"/"earlyclear", the old strong-reading rules at BW500;         *)
(* "norecent", even recent DATAC16 decodes buy no extra retries.         *)
(* "early", wider ladders probe the return one ask too soon.              *)
(* "noopen", no probe before data arrives; "bulk", any opening probes.  *)
(* "recheck", a late write cancels this probe; "sticky", a silent      *)
(* opening holds for the full timer; "all", clear unrelated LOSS too.   *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Hold,     \* LOSS_HOLD_MS, in ticks of the model's clock (>= 1)
          Mutant

Bands  == {"low", "hyst", "mid", "probe", "high"}
Clear  == {"probe", "high"}
Deafs  == {"none", "snr", "hard", "mfsktx", "loss"}
Kinds  == {"ofdm", "datac16", "mfsk", "psk"}
Ofdm   == {"ofdm", "datac16"}

VARIABLES deaf, band, reqs, fellBack, heard, hold, lastKind, narrow, recent, hadData, opening
vars == <<deaf, band, reqs, fellBack, heard, hold, lastKind, narrow, recent, hadData, opening>>

TypeOK == /\ deaf \in Deafs
          /\ band \in Bands
          /\ reqs \in 0..5
          /\ narrow \in BOOLEAN
          /\ recent \in BOOLEAN
          /\ hadData \in BOOLEAN
          /\ opening \in {"other", "short", "queued", "seen"}
          /\ (hadData => opening = "seen")
          /\ fellBack \in BOOLEAN
          /\ heard \in BOOLEAN
          /\ hold \in 0..Hold
          /\ lastKind \in Kinds

\* The SNR rule (car_on_frame): not deaf, deaf below ON; deaf, still below OFF.
SnrRule(was, b) == IF (IF was THEN b \in {"low", "hyst"} ELSE b = "low")
                   THEN "snr" ELSE "none"

\* What a frame of kind k read in band b does to deaf.
KeepsHard(k) == IF Mutant = "pskclears" THEN k = "mfsk" ELSE k \notin Ofdm
OnReading(d, b, k) ==
    CASE d = "loss"                -> IF b \in Clear /\ (~narrow \/ Mutant = "earlyclear")
                                      THEN "none" ELSE "loss"
      [] d = "mfsktx"              -> "mfsktx"
      [] d = "hard" /\ KeepsHard(k) -> "hard"
      [] OTHER                     -> SnrRule(d # "none", b)

Init == /\ deaf \in {"none", "snr", "hard", "mfsktx"}   \* seeded by the connect
        /\ band \in Bands
        /\ reqs = 0
        /\ fellBack = FALSE
        /\ heard = TRUE
        /\ hold = 0
        /\ lastKind \in Kinds
        /\ narrow \in BOOLEAN
        /\ recent = FALSE
        /\ hadData = FALSE
        /\ opening = "other"

\* A frame of S's: an answer (clears the misses) or anything else.
Frame(b, k, answer) ==
    /\ band' = b
    /\ lastKind' = k
    /\ recent' = (recent \/ k = "datac16")
    /\ hadData' \in {hadData, TRUE}   \* A payload received since connect.
    /\ opening' = "seen"
    /\ heard' = TRUE
    /\ deaf' = OnReading(deaf, b, k)
    /\ hold' = IF OnReading(deaf, b, k) = "loss" THEN hold ELSE 0
    /\ reqs' = IF answer THEN 0 ELSE reqs
    /\ fellBack' = IF answer THEN FALSE ELSE fellBack

\* An ask of mine gone unanswered (m_decide_send): ctl_deaf_on_asks.
Missed(r) == IF Mutant = "fellback" THEN r + (IF fellBack THEN 1 ELSE 0) ELSE r

\* This is the only way LOSS can still hold before any reply, outside
\* BW500 in the probe band, after asking about a complete short opening.
Trial == deaf = "loss" /\ ~narrow /\ band = "probe" /\ reqs = 3 /\
         opening \in {"short", "queued"}

\* ready stands for the last keydown, peer report and streaming guards.
AskUnanswered(ready) ==
    LET r == IF reqs < 5 THEN reqs + 1 ELSE 5
        strong == narrow /\ Mutant # "snrgate" /\
                  (~recent \/ Mutant = "norecent" \/ Missed(r) >= 5)
        short == opening = "short" \/ (opening = "queued" /\ Mutant # "recheck")
        first == (short /\ Mutant # "noopen") \/
                 (opening = "other" /\ Mutant = "bulk")
        probe == ~narrow /\ band = "probe" /\ (first \/ (ready /\ hadData)) /\
                 r = (IF Mutant = "early" THEN 2 ELSE 3)
        go == Missed(r) >= 2 /\ deaf = "none" /\ heard /\ (band \notin Clear \/ strong \/ probe)
        stop == deaf = "loss" /\ (IF Mutant = "all" THEN TRUE ELSE Trial /\ Mutant # "sticky")
    IN /\ reqs' = r
       /\ deaf' = IF go THEN "loss" ELSE IF stop THEN "none" ELSE deaf
       /\ hold' = IF go THEN Hold ELSE IF stop THEN 0 ELSE hold
       /\ UNCHANGED <<band, fellBack, heard, lastKind, recent, hadData, opening>>

\* A round of mine gone unanswered: the next goes back a rung (fell_back).
RoundUnanswered ==
    /\ ~Trial    \* No further round while waiting for the opening answer.
    /\ fellBack' = TRUE
    /\ opening' \in IF opening = "seen" THEN {"seen"} ELSE {"short", "other"}
    /\ UNCHANGED <<deaf, band, reqs, heard, hold, lastKind, recent, hadData>>

\* The pending input test belongs to the opening, not to ask 3.
LateWrite ==
    /\ opening = "short"
    /\ opening' = "queued"
    /\ UNCHANGED <<deaf, band, reqs, fellBack, heard, hold, lastKind, recent, hadData>>

ControlAges ==
    /\ recent' = FALSE
    /\ UNCHANGED <<deaf, band, reqs, fellBack, heard, hold, lastKind, hadData, opening>>

\* SILENT_MS passes with nothing of S's decoded.
Silence ==
    /\ heard' = FALSE
    /\ recent' = FALSE
    /\ UNCHANGED <<deaf, band, reqs, fellBack, hold, lastKind, hadData, opening>>

\* Time passes: CAR_T_F counts down LOSS's hold (ctl_loss_expired).
Tick ==
    /\ IF deaf = "loss" /\ hold > 0 /\ Mutant # "nohold"
       THEN /\ hold' = hold - 1
            /\ deaf' = IF hold = 1 THEN SnrRule(TRUE, band) ELSE "loss"
       ELSE UNCHANGED <<hold, deaf>>
    /\ UNCHANGED <<band, reqs, fellBack, heard, lastKind, recent, narrow, hadData, opening>>

Next == /\ UNCHANGED narrow
        /\ \/ \E b \in Bands, k \in Kinds, answer \in BOOLEAN : Frame(b, k, answer)
           \/ \E ready \in BOOLEAN : AskUnanswered(ready)
           \/ RoundUnanswered
           \/ ControlAges
           \/ LateWrite
           \/ Silence
           \/ Tick

\* Time always passes; nothing else is owed.
Spec == Init /\ [][Next]_vars /\ WF_vars(Tick)

LossEnds == deaf = "loss" ~> deaf # "loss"

LossNeedsAsks ==
    [][deaf # "loss" /\ deaf' = "loss" =>
        reqs' >= 2 /\ heard /\ (band \notin Clear \/
           IF narrow THEN ~recent \/ reqs' >= 5
           ELSE band = "probe" /\ reqs' = 3 /\ (hadData \/ opening \in {"short","queued"}))]_vars

OpeningRecovers ==
    [][~narrow /\ deaf = "none" /\ heard /\ band = "probe" /\ opening \in {"short","queued"} /\
       reqs = 2 /\ reqs' = 3 => deaf' = "loss"]_vars

OneSlot ==
    [][~narrow /\ deaf = "loss" /\ band = "probe" /\ opening \in {"short","queued"} /\
       reqs = 3 /\ reqs' = 4 => deaf' = "none" /\ hold' = 0]_vars

OtherHolds ==
    [][deaf = "loss" /\ reqs' > reqs /\
       (narrow \/ band # "probe" \/ reqs # 3 \/ opening \in {"other", "seen"}) =>
       deaf' = "loss"]_vars

NarrowRecovers ==
    [][narrow /\ deaf = "none" /\ heard /\ band \in Clear /\
       reqs' > reqs /\ reqs' >= (IF recent THEN 5 ELSE 2) => deaf' = "loss"]_vars

NarrowHolds == [][narrow /\ deaf = "loss" /\ deaf' # "loss" => Tick]_vars

HardNeedsOfdm ==
    [][deaf = "hard" /\ deaf' # "hard" => lastKind' \in Ofdm]_vars

MfskTxStays == [][deaf = "mfsktx" => deaf' = "mfsktx"]_vars
=============================================================================
