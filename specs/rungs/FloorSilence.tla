---------------------------- MODULE FloorSilence ------------------------------
(***************************************************************************)
(* Silence, and the floor: what keeps a session alive when the channel    *)
(* falls below every mode but the MFSK floor.  Mirrors carousel.c:         *)
(*                                                                         *)
(*   The channel is up, then at any step may go down for good: only the  *)
(*   floor decodes then, either way (frames, MFSK control, patterns).     *)
(*   Up, everything does.  Any keydown can also be lost, at most L in a   *)
(*   row.  (Down for good is the case at issue; a channel that comes back *)
(*   is measured again, and the floor delivers either way.)               *)
(*                                                                         *)
(*   M, the caller, keys a round on mRung, or after a silent exchange its *)
(*   control (a handover, a REQ) on mCtl: DATAC16 ("c16"), which S's      *)
(*   control decoder takes on any rung while the channel is up, or MFSK   *)
(*   ("floor"), which S decodes only when bound to the floor.  Silence:   *)
(*   after FM exchanges with nothing of S's heard, M takes both ways to   *)
(*   be below the control mode (car_on_tx_done, SILENT_MS): its control  *)
(*   and its rounds go on the floor, and its frames tell S so, so S's    *)
(*   answers go there too.                                                *)
(*                                                                         *)
(*   S, the callee, answers what it decodes, naming the rung M's next     *)
(*   round goes on -- any while the link is up (the SNR's, the next one), *)
(*   the floor once it is down, as the reading of what it decoded says    *)
(*   (choose_level's fall_level) -- and binds there;                      *)
(*   a rung other than the one M's rounds came on arms its round timer    *)
(*   (CAR_T_W): with nothing decoded, back to that rung (sPrev).  After   *)
(*   FS exchanges with nothing decoded S falls back to the floor          *)
(*   (S_FALLBACK_MS), once a silence: the timer is armed when S hears M.  *)
(*   A fallen-back S stays at the floor through its round timer.          *)
(*                                                                         *)
(* Not modelled: rounds lost in part, the turn timing (specs/turns), what *)
(* M and S do when the channel comes back (they measure it again: the    *)
(* floor delivers either way).                                            *)
(*                                                                         *)
(* S's answers say whether it hears M below the control mode.  Down, S   *)
(* decodes only M's floor keydowns, and an MFSK frame's reading alone     *)
(* says so (car_on_frame), so its answer keeps M's control on the floor.  *)
(*                                                                         *)
(* M's lost-peer watchdog (car_lost_at), with LOST > 0: after LOST        *)
(* exchanges with nothing of S's heard M ends the session, and not before *)
(* FM + FS + 2 (car_recover_by_ms, #623): S may have decoded M's last     *)
(* keydown before the move and falls back only FS exchanges after it, and *)
(* M's next floor exchange is the first S can hear.  The mark holds        *)
(* before the move too: with FM >= LOST (silence_fallback_s past the      *)
(* watchdog) the move comes only after LOST.  LOST = 0: no watchdog (the  *)
(* checks before #623).                                                    *)
(* A watchdog ends any session whose losses outlast it, so with LT > 0    *)
(* the losses are LT in all, and only while the channel is up: the        *)
(* asymmetry (S hears M, M misses S) that sets up the race, then a clean  *)
(* floor.  LT = 0: L in a row each way, as before.                        *)
(*                                                                         *)
(* S's lost-peer watchdog, with SLOST > 0: after SLOST exchanges with     *)
(* nothing of M's decoded S ends the session -- and not before M's        *)
(* control, moved by its silence counted from S's last keydown, has had   *)
(* a floor exchange with S there: Max(FM + 1, FS) + 1 (car_recover_by_ms, *)
(* the callee's).  S's watchdog counts from its last decode, M's silence   *)
(* from S's answer to it, which may end up to an exchange later (sLate:   *)
(* a 27 s MFSK keydown at 500 Hz); the code's mark counts from that end   *)
(* (s_tx_end).  SLOST = 0: no watchdog on S.                               *)
(*                                                                         *)
(* Properties: Delivered, every message gets through, with the channel   *)
(* down for ever if the adversary likes; FloorHolds, down, M's control    *)
(* once on the floor stays there.                                         *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS N,      \* messages M sends
          L,      \* most keydowns the channel loses in a row (each way)
          FM,     \* M's silence, in exchanges, before its control goes to the floor
          FS,     \* S's silence, in exchanges, before it listens at the floor
          LOST,   \* M's lost-peer watchdog, in exchanges since it heard S (0: none)
          LT,     \* most keydowns lost in all, either way (0: no budget, L alone)
          SLOST,  \* S's lost-peer watchdog, in exchanges since it decoded M (0: none)
          Mutant  \* "none", or one rule broken (to show the model can fail):
                  \*   "nosilence": M never takes the control mode to be out
                  \*   "nostay":    S's round timer takes it off the floor it fell back to
                  \*   "noread":    S, having read the channel down, names a faster rung
                  \*   "lagread":   S's answer to M's floor control says it hears M above the
                  \*                control mode, as its smoothed reading did (#431), and M's
                  \*                control goes back to DATAC16
                  \*   "oldmark":   M's watchdog at LOST alone, as before #623
                  \*   "soldmark":  S's watchdog at SLOST alone, as before
                  \*   "floorgate": M's mark past LOST only once its control is on the
                  \*                floor, as #623 had it
                  \*   "anycarrier": after the silence a carrier in S's slot, anyone's, puts M's
                  \*                control back on DATAC16 (#653's first version)
                  \* or "alternate": sound, not the code's: M's control then alternates

Floor == 0
Fast  == 1
Rungs == {Floor, Fast}

VARIABLES
    up,        \* the channel: TRUE, every mode decodes; FALSE, only the floor
    mRung,     \* M: the rung of its next round
    mCtl,      \* M: where its control goes, "c16" or "floor"
    mSilent,   \* M: exchanges since it last heard S
    mSent,     \* M: the message its rounds carry
    mDone,     \* M: S has it, as M heard
    sBind,     \* S: where its payload decoder listens
    sPrev,     \* S: the rung M's rounds last came on
    sArmed,    \* S: its round timer is armed (it asked for a rung they never came on)
    sSilent,   \* S: exchanges since it last decoded anything of M's
    sFell,     \* S: it fell back to the floor in this silence
    sHave,     \* S: messages it has
    lossM, lossS,
    mQuiet,    \* M: exchanges since it last heard S, for its watchdog (0 without one)
    lossT,     \* keydowns lost so far (0 without a budget)
    sQuiet,    \* S: exchanges since it last decoded M, for its watchdog (0 without one)
    sLate,     \* S: its last answer ended an exchange after its last decode (0 or 1)
    tick       \* flips every exchange, so that one which changes nothing else is still
               \* a step: without it a session stuck repeating the same exchange was a
               \* stutter, and the fairness below, which asks for steps that change
               \* vars, ruled the stuck session out instead of reporting it

vars == <<up, mRung, mCtl, mSilent, mSent, mDone, sBind, sPrev, sArmed, sSilent, sFell, sHave,
          lossM, lossS, mQuiet, lossT, sQuiet, sLate, tick>>

Lossy(lr, clean) == IF clean \/ lr >= L \/ (LT > 0 /\ (lossT >= LT \/ ~up)) THEN {FALSE} ELSE BOOLEAN
Spent(lost) == IF LT > 0 /\ lost THEN 1 ELSE 0
Max(a, b) == IF a > b THEN a ELSE b
Decodes(r) == up \/ r = Floor                        \* a keydown on rung r gets through
SCtl == IF mCtl = "floor" THEN Floor ELSE Fast       \* S answers at the floor once M says so
\* M's watchdog mark (car_lost_at): LOST, and no earlier than M's silence
\* moving its control to the floor, S's fallback after the move and one
\* floor exchange more (car_recover_by_ms), whether the move has come yet or
\* not.
Mark == IF Mutant = "oldmark" \/ (Mutant = "floorgate" /\ mCtl # "floor") THEN LOST
        ELSE Max(LOST, FM + FS + 2)
MaxMark == Max(LOST, FM + FS + 2)
\* S's mark: SLOST, and no earlier than M's control on the floor, counted
\* from S's last keydown, and one floor exchange with S listening there.
SMark == IF Mutant # "soldmark" THEN Max(SLOST, sLate + Max(FM + 1, FS) + 1) ELSE SLOST
SMaxMark == Max(SLOST, 1 + Max(FM + 1, FS) + 1)
Lost == \/ LOST > 0 /\ mQuiet >= Mark                \* M ended the session
        \/ SLOST > 0 /\ sQuiet >= SMark             \* S did

Init ==
    /\ up = TRUE /\ mRung = Fast /\ sBind = Fast /\ sPrev = Fast
    /\ mCtl = "c16" /\ mSilent = 0 /\ mSent = 1 /\ mDone = FALSE
    /\ sArmed = FALSE /\ sSilent = 0 /\ sFell = FALSE /\ sHave = 0 /\ lossM = 0 /\ lossS = 0
    /\ mQuiet = 0 /\ lossT = 0 /\ sQuiet = 0 /\ sLate = 0 /\ tick = 0

\* S decoded nothing of M's keydown: its silence grows, and its timers fire.
\* The round timer runs to the end of the round S asked for, which may come
\* before S's fallback or after it: it fires on any silent exchange (w).
SDeaf ==
    /\ sSilent' = IF sSilent < FS THEN sSilent + 1 ELSE FS
    /\ sQuiet' = IF SLOST > 0 /\ sQuiet < SMaxMark THEN sQuiet + 1 ELSE sQuiet
    /\ UNCHANGED sLate
    /\ \E w \in BOOLEAN :
        IF sSilent + 1 >= FS /\ ~sFell THEN                \* S_FALLBACK_MS; the round
           /\ sBind' = Floor /\ sFell' = TRUE /\ UNCHANGED <<sPrev, sArmed>>  \* timer stays armed
        ELSE IF w /\ sArmed /\ ~(sFell /\ sBind = Floor /\ Mutant # "nostay") THEN  \* CAR_T_W
           /\ sBind' = sPrev /\ sArmed' = FALSE /\ UNCHANGED <<sFell, sPrev>>
        ELSE UNCHANGED <<sBind, sArmed, sFell, sPrev>>
    /\ UNCHANGED sHave

\* Where M's control goes once its silence is up: the floor.  The other two
\* guard the model itself (README, "Two flaws that hid a stuck session").
AfterSilence == CASE Mutant = "anycarrier" -> {"floor", "c16"}
                  [] Mutant = "alternate"  -> {IF mCtl = "floor" THEN "c16" ELSE "floor"}
                  [] OTHER                 -> {"floor"}

\* M heard nothing back: its silence grows; at FM, the floor.
MDeaf ==
    /\ mSilent' = IF mSilent < FM THEN mSilent + 1 ELSE FM
    /\ mQuiet' = IF LOST > 0 /\ mQuiet < MaxMark THEN mQuiet + 1 ELSE mQuiet
    /\ IF mSilent + 1 >= FM /\ Mutant # "nosilence"
       THEN mCtl' \in AfterSilence /\ mRung' = Floor
       ELSE UNCHANGED <<mCtl, mRung>>
    /\ UNCHANGED mDone

\* One exchange: M's keydown (a round, or control after silence), S's answer.
\* Only while M has a message S has not acknowledged.
Exchange(clean) ==
    /\ ~mDone /\ ~Lost
    /\ tick' = 1 - tick
    /\ up' \in (IF up THEN BOOLEAN ELSE {FALSE})
    /\ \E lostM \in Lossy(lossM, clean), lostS \in Lossy(lossS, clean),
          n \in (IF up \/ Mutant = "noread" THEN Rungs ELSE {Floor}) :
        LET round   == mSilent = 0                   \* after silence M sends control
            onRung  == IF round THEN mRung ELSE SCtl  \* the rung S must listen on for it
            heardS  == ~lostM /\ Decodes(onRung) /\
                       (IF round \/ mCtl = "floor" THEN sBind = onRung ELSE TRUE)
            heardM  == ~lostS /\ Decodes(SCtl)       \* S's answer, on its control mode
        IN
        \* L bounds a run of the keydowns the channel could have carried.  One
        \* it could not (DATAC16 with the channel down) came through no more
        \* than a lost one, so it leaves the run as it is: resetting it let
        \* the keydowns on either side of it be lost without bound.
        /\ lossM' = IF lostM THEN lossM + 1 ELSE IF Decodes(onRung) THEN 0 ELSE lossM
        \* S's answer is a keydown only when S decoded M's
        /\ lossT + Spent(lostM) + Spent(heardS /\ lostS) <= Max(LT, 0)
        /\ lossT' = lossT + Spent(lostM) + Spent(heardS /\ lostS)
        /\ IF ~heardS THEN
              /\ SDeaf /\ MDeaf /\ lossS' = lossS
              /\ UNCHANGED <<mSent>>
           ELSE
              \* S has M's keydown; it answers naming rung n for the next round
              /\ sSilent' = 0 /\ sFell' = FALSE
              /\ sLate' \in (IF SLOST > 0 THEN {0, 1} ELSE {0}) /\ sQuiet' = sLate'
              /\ sHave' = IF round THEN Max(sHave, mSent) ELSE sHave
              /\ sBind' = n /\ sPrev' = IF round THEN mRung ELSE sPrev
              /\ sArmed' = (n # (IF round THEN mRung ELSE sPrev))
              /\ lossS' = IF lostS THEN lossS + 1 ELSE IF Decodes(SCtl) THEN 0 ELSE lossS
              /\ IF heardM THEN
                    /\ mSilent' = 0 /\ mQuiet' = 0 /\ mRung' = n
                    /\ mDone' = (sHave' >= mSent)
                    /\ mCtl' \in (IF Mutant = "lagread" /\ ~up THEN {mCtl, "c16"} ELSE {mCtl})
                    /\ mSent' = mSent
                 ELSE
                    /\ MDeaf /\ UNCHANGED <<mSent>>

\* M moves to the next message once S has this one.
NextMsg ==
    /\ mDone /\ mSent < N
    /\ mSent' = mSent + 1 /\ mDone' = FALSE
    /\ UNCHANGED <<up, mRung, mCtl, mSilent, sBind, sPrev, sArmed, sSilent, sFell, sHave, lossM, lossS, mQuiet, lossT, sQuiet, sLate, tick>>

Finished == mDone /\ mSent = N
Step(clean) == ~Finished /\ (NextMsg \/ Exchange(clean))
Done == (Finished \/ Lost) /\ UNCHANGED vars       \* delivered, or an end has ended it
Next == Step(FALSE) \/ Done

\* M keeps going; an exchange that could go through loss-free, again and
\* again, does at last -- per kind, as in RungAgreement: a round S can
\* decode, and M's control.  The channel itself may stay down for ever.
CleanRound == Step(TRUE) /\ mSilent = 0 /\ mRung = sBind /\ Decodes(mRung)
Spec == Init /\ [][Next]_vars /\ WF_vars(Step(FALSE))
        /\ SF_vars(CleanRound) /\ SF_vars(Step(TRUE))

TypeOK ==
    /\ up \in BOOLEAN /\ mRung \in Rungs /\ sBind \in Rungs /\ sPrev \in Rungs
    /\ mCtl \in {"c16", "floor"} /\ mSilent \in 0 .. FM /\ sSilent \in 0 .. FS
    /\ mSent \in 1 .. N /\ sHave \in 0 .. N /\ lossM \in 0 .. L /\ lossS \in 0 .. L
    /\ mQuiet \in 0 .. MaxMark /\ lossT \in 0 .. Max(LT, 0) /\ sQuiet \in 0 .. SMaxMark /\ sLate \in {0, 1}
    /\ tick \in {0, 1}
Delivered == <>Finished
FloorHolds == [][~up /\ mCtl = "floor" => mCtl' = "floor"]_vars
=============================================================================
