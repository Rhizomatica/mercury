---------------------------- MODULE FloorFallback -----------------------------
(***************************************************************************)
(* RungAgreement and FloorSilence combined: the caller's fall-back onto   *)
(* the MFSK floor when the callee confirmed the rung above and stayed on  *)
(* it (#529).  Mirrors datalink_arq/carousel.c:                           *)
(*                                                                         *)
(*   RungAgreement's rules (rounds on tx_level, ok_lv, the one fall-back  *)
(*   to ok_lv in m_decide_send and m_decide_recv, the REQ, S binding      *)
(*   where it says it listens and its CAR_T_W fallback to s_prev_lv),     *)
(*   with the floor as one of the rungs (Floor).  At the floor S answers  *)
(*   a round with a pattern, an ack (naming a rung for M's next short    *)
(*   message, or nothing: s_idle_rung, nothing only for a deaf S) or,     *)
(*   every FLOOR_POLL_EVERY rounds, a poll naming the next rung, which    *)
(*   leaves M's ok_lv at the floor (m_on_ctl).                            *)
(*                                                                         *)
(*   At the floor, silence means "keep going" (m_decide_send): a round on *)
(*   the floor that drew nothing is followed by another, while the count  *)
(*   of silent floor rounds (floor_silent, ++ on each, reset only when M  *)
(*   hears S) stays within the cap: FB after an unconfirmed fall-back     *)
(*   (fell_back, #529), FMax (FLOOR_SILENT_MAX) otherwise.  Past it, the  *)
(*   fall-back, then the REQ.                                             *)
(*                                                                         *)
(*   At FL silent floor rounds (FLOOR_SILENT_LOSS, ctl_deaf_on_floor_     *)
(*   silence) M puts its control on MFSK (CAR_DEAF_LOSS): S decodes a     *)
(*   REQ there only bound to the floor.  Hearing S clears it; so may the  *)
(*   hold's expiry (LOSS_HOLD_MS), at any unanswered REQ.                 *)
(*                                                                         *)
(*   S falls back to the floor after FS exchanges with nothing of M's     *)
(*   decoded (S_FALLBACK_MS), once a silence, and stays there through     *)
(*   its round timer (FloorSilence).                                      *)
(*                                                                         *)
(* The case: M on the floor, S's floor poll moves it to rung r, ok_lv     *)
(* stays at the floor.  S decodes M's round on r and confirms it          *)
(* (s_prev_lv = r) in an answer that is lost.  M falls back to ok_lv, the *)
(* floor, where S is not listening; S, which has heard M, arms nothing.   *)
(* Only the REQ (on DATAC16, or on MFSK once S is at the floor) or S's    *)
(* own silence timer brings them together.  The count is cumulative, as  *)
(* in the code: the rule reads "after the fall-back, ask once the floor   *)
(* has been silent FB times since M last heard S".                        *)
(*                                                                         *)
(* A deaf S (Deaf: it hears M below the control mode, ctl_deaf, carried  *)
(* in every frame): M's control (its REQ, and its poll for S's reply)     *)
(* goes on MFSK (peer_ctl_on_floor), which S decodes only bound to the    *)
(* floor; no KD_BOTH (both_ok); S's ack names nothing (s_idle_rung).      *)
(* AckRule: "both" (#736), S's ack binds the floor (send_poll_ex) and M,  *)
(* on it, sends its next round there (m_on_ctl); "s", S's half alone (M   *)
(* keeps tx_level, taking an ack's rung only above 0); "old", the code    *)
(* before: S stays on the rung of its last poll.  After the ack M either  *)
(* polls for S's reply (S has one per message it has) or sends its next   *)
(* message unasked on tx_level.                                           *)
(*                                                                         *)
(* Not modelled: the channel going down (FloorSilence: the floor delivers *)
(* either way), time (exchanges are counted; specs/turns has the timing), *)
(* KD_BOTH on the floor (the floor streams rounds, m_kind KD_ROUND), and  *)
(* patterns (a floor round is decoded or not, as any other).              *)
(*                                                                         *)
(* Properties: Delivered, Agree, WastedF (rounds sent where S does not    *)
(* listen, since the last loss, at most W), as in RungAgreement; and      *)
(* WastedFB, the same rounds counted only while M's fall-back is          *)
(* unconfirmed, at most B: the bound the cap FB sets; and WastedAck,      *)
(* keydowns sent where S does not listen from a deaf S's ack until S      *)
(* keys again, at most A.                                                 *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS Rungs,   \* the rungs above the floor ({1} or {1, 2} is enough)
          N,       \* messages M sends
          L,       \* most keydowns the channel loses in a row
          W,       \* the bound WastedF checks
          B,       \* the bound WastedFB checks
          FB,      \* silent floor rounds allowed after an unconfirmed fall-back (#529: 1)
          FMax,    \* ...otherwise (FLOOR_SILENT_MAX: 6)
          FL,      \* silent floor rounds that put M's control on MFSK (FLOOR_SILENT_LOSS: 2)
          FS,      \* S's silence, in exchanges, before it listens at the floor
          Deaf,    \* S hears M below the control mode throughout (ctl_deaf)
          AckRule, \* after a deaf S's ack: "both" (#736), "s" (S's half), "old"
          A,       \* the bound WastedAck checks
          FloorAck,\* M on S's ack from the floor naming a rung: "ask" (no
                   \* fall-back, ok_lv -1: a lost round there is asked about),
                   \* "floor" (ok_lv the floor, #785's first version)
          PollWatch,\* S's CAR_T_W on M's poll (s_on_ctl): "data", re-armed when M
                   \* has data (its poll's has_data, its next turn a round) and S's
                   \* ack from the floor armed it; "clear", always cleared
                   \* (88780eee); "keep", always kept
          SData    \* S has data of its own: M gives it the turn on the quantum
                   \* with its round unanswered (m_decide_send, peer_has_data)

Floor == 0
None  == -2
ASSUME Floor \notin Rungs /\ None \notin Rungs /\ N \in Nat \ {0} /\ L \in Nat /\ W \in Nat /\ B \in Nat
ASSUME FB \in Nat /\ FMax \in Nat /\ FL \in Nat \ {0} /\ FS \in Nat \ {0}
ASSUME Deaf \in BOOLEAN /\ AckRule \in {"old", "s", "both"} /\ A \in Nat
ASSUME PollWatch \in {"data", "clear", "keep"} /\ SData \in BOOLEAN

All == Rungs \cup {Floor}

VARIABLES
    mTx,         \* M: the rung of its next round (tx_level)
    okLv,        \* M: ok_lv (-1: none yet)
    lastLv,      \* M: the rung its last round went on (last_lv)
    fellBack,    \* M: it went back to ok_lv once already
    lastKind,    \* M: its last keydown, "round", "both", "req" or "poll"
    mSent,       \* M: the message its rounds carry now
    mDone,       \* M: S has it, as M heard
    mHeard,      \* M: S answered M's last keydown
    mGot,        \* M: S's replies it has (Deaf: one per message S has)
    floorSilent, \* M: silent floor rounds since it last heard S (floor_silent)
    mCtlFloor,   \* M: its control on MFSK after silent floor rounds (CAR_DEAF_LOSS)
    sBind,       \* S: where its payload decoder listens
    sPrev,       \* S: the rung M's rounds last came on (s_prev_lv, -1: none)
    sHave,       \* S: messages it has
    wArmed,      \* S: the fallback to sPrev is armed (CAR_T_W)
    sSilent,     \* S: exchanges since it last decoded anything of M's
    sFell,       \* S: it fell back to the floor in this silence
    lossM, lossS,
    wf,          \* ghost: rounds on a rung S was not bound to, since the last loss
    wfb,         \* ghost: the same, counted only while M's fall-back is unconfirmed
    wa,          \* ghost: keydowns S was not bound for since a deaf S's ack, until
                 \* S keys again (-1: no such ack outstanding)
    wk           \* ghost: floor rounds sent while S listens on a rung, since S's ack
                 \* from the floor named one, until S decides anew (-1: none)

vars == <<mTx, okLv, lastLv, fellBack, lastKind, mSent, mDone, mHeard, mGot, floorSilent, mCtlFloor,
          sBind, sPrev, sHave, wArmed, sSilent, sFell, lossM, lossS, wf, wfb, wa, wk>>

Max(a, b) == IF a > b THEN a ELSE b
Min(a, b) == IF a < b THEN a ELSE b
WCap  == Max(W, B) + 1             \* wf, wfb saturate: a finite model
FsCap == FMax + 1                  \* so does floor_silent
ACap  == A + 1                     \* and wa
Lossy(lr, clean) == IF clean \/ lr >= L THEN {FALSE} ELSE BOOLEAN
Names == All \cup {None}
\* What an ack may name: nothing while S is deaf (s_idle_rung returns 0
\* there: io.pattern and ctl_deaf), any rung otherwise -- at the floor too,
\* for M's next short message (2026-12-13: before, nothing at the floor
\* either, and UUCP's handshake went on 13.5 s MFSK frames where PSK3 decoded).
AckNames(r) == IF Deaf THEN {None} ELSE Names
\* Where S listens after an ack: the rung it names; naming nothing, the floor
\* if it is deaf (AckRule "s" or "both"), else where it was.
BindAck(n) == IF n # None THEN n ELSE IF Deaf /\ AckRule # "old" THEN Floor ELSE sBind
\* M's ok_lv and tx_level after an ack: the rung it names; naming nothing, a
\* deaf S's: the floor ("both"), else keep, M's own (m_on_ctl); a pattern at
\* the floor: the floor, where S is.
AckLv(n)   == IF n # None THEN n ELSE sBind
MAck(n, keep) == IF n # None \/ ~Deaf THEN AckLv(n) ELSE IF AckRule = "both" THEN Floor ELSE keep
PrevAck(n, p) == IF n # None THEN n ELSE p
\* M's ok_lv on S's ack from the floor (m_on_ctl): none for a rung it names.
FloorOk(n, r) == IF n # None /\ n # Floor /\ FloorAck = "ask" THEN -1 ELSE r

Init ==
    /\ mTx \in All /\ sBind = mTx
    /\ okLv = -1 /\ lastLv = -1 /\ fellBack = FALSE /\ lastKind = "none"
    /\ mSent = 0 /\ mDone = TRUE /\ mHeard = TRUE /\ mGot = 0 /\ floorSilent = 0 /\ mCtlFloor = FALSE
    /\ sPrev = -1 /\ sHave = 0 /\ wArmed = FALSE /\ sSilent = 0 /\ sFell = FALSE
    /\ lossM = 0 /\ lossS = 0 /\ wf = 0 /\ wfb = 0 /\ wa = -1 /\ wk = -1

\* S decoded nothing of M's keydown: its silence grows; S_FALLBACK_MS takes it
\* to the floor once a silence, else CAR_T_W back to sPrev (not off a floor it
\* fell back to).
SDeaf ==
    /\ sSilent' = Min(sSilent + 1, FS)
    /\ IF sSilent + 1 >= FS /\ ~sFell THEN
          sBind' = Floor /\ sFell' = TRUE /\ wArmed' = FALSE
       ELSE IF wArmed /\ ~(sFell /\ sBind = Floor) THEN
          sBind' = sPrev /\ wArmed' = FALSE /\ sFell' = sFell
       ELSE UNCHANGED <<sBind, wArmed, sFell>>
    /\ UNCHANGED <<sPrev, sHave>>

\* S decoded a keydown of M's.
SHeard == sSilent' = 0 /\ sFell' = FALSE

\* S keys: an ack from a deaf S starts wa's count, anything else ends it.
SKeys(ack) == wa' = IF ack /\ Deaf THEN 0 ELSE -1
\* S decoded nothing of M's keydown; bound: not lost, S listened elsewhere.
WaMiss(bound) == wa' = IF wa < 0 \/ ~bound THEN wa ELSE Min(wa + 1, ACap)

\* M heard S: its silence ends.
MHeard == floorSilent' = 0 /\ mCtlFloor' = FALSE

\* M sends message k on rung r (fb: this is the one fall-back to ok_lv); S
\* answers if it decoded the round.  fs, cf: M's floor_silent and control
\* placement if S's answer is not heard.
Round(k, r, fb, kind, fs, cf, clean) ==
    /\ lastLv' = r /\ lastKind' = kind /\ mSent' = k /\ UNCHANGED mGot
    /\ \E lostM \in Lossy(lossM, clean),
         lostR \in (IF kind = "both" THEN Lossy(lossM, clean) ELSE {FALSE}) :
        LET decoded  == sBind = r /\ ~lostM /\ ~lostR
            pollOnly == kind = "both" /\ ~lostM /\ ~decoded
            Bw == IF lostM \/ lostR \/ decoded THEN 0
                  ELSE IF sBind # r THEN Min(wf + 1, WCap) ELSE wf
        IN
        /\ lossM' = IF lostM \/ lostR THEN lossM + 1 ELSE 0
        /\ IF pollOnly THEN
              /\ SHeard /\ SKeys(FALSE) /\ UNCHANGED <<sHave, sPrev>>
              /\ wk' = -1                         \* S's poll: its own decision
              /\ \E l \in All, lostS \in Lossy(lossS, clean) :
                   /\ sBind' = l
                   /\ wArmed' = (sPrev # -1 /\ l # sPrev)
                   /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                   /\ mDone' = FALSE
                   /\ IF lostS THEN
                         /\ wf' = 0 /\ mHeard' = FALSE /\ floorSilent' = fs /\ mCtlFloor' = cf
                         /\ mTx' = r /\ fellBack' = fb /\ okLv' = okLv
                      ELSE
                         /\ wf' = Bw /\ mHeard' = TRUE /\ fellBack' = FALSE /\ MHeard
                         /\ okLv' = r /\ mTx' = l
           ELSE IF ~decoded THEN
              /\ SDeaf /\ WaMiss(~lostM /\ ~lostR)
              /\ wk' = IF wk < 0 \/ lostM \/ lostR \/ r # Floor \/ sBind = Floor THEN wk
                      ELSE Min(wk + 1, WCap)
              /\ mDone' = FALSE /\ mHeard' = FALSE /\ wf' = Bw
              /\ floorSilent' = fs /\ mCtlFloor' = cf
              /\ lossS' = lossS
              /\ mTx' = r /\ fellBack' = fb
              /\ UNCHANGED okLv
           ELSE
              /\ SHeard
              /\ sHave' = Max(sHave, k)
              /\ \/ \* an ack (a pattern at the floor), naming a rung or not.  At the
                    \* floor, as its poll there: S keeps its fall-back at the floor and
                    \* arms CAR_T_W for a rung it names, and M keeps ok_lv there.
                    /\ SKeys(TRUE)
                    /\ \E n \in AckNames(r), lostS \in Lossy(lossS, clean) :
                         /\ sBind' = BindAck(n)
                         /\ sPrev' = IF r = Floor THEN r ELSE PrevAck(n, r)
                         /\ wArmed' = (r = Floor /\ n # None /\ n # r)
                         \* S decides anew, heard by M or not: WastedF and
                         \* WastedFB bound what follows
                         /\ wk' = IF r = Floor /\ n # None /\ n # Floor THEN 0 ELSE -1
                         /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                         /\ IF lostS THEN
                               /\ wf' = 0 /\ mDone' = FALSE /\ mHeard' = FALSE
                               /\ floorSilent' = fs /\ mCtlFloor' = cf
                               /\ mTx' = r /\ fellBack' = fb /\ okLv' = okLv
                            ELSE
                               /\ wf' = Bw /\ mDone' = TRUE /\ mHeard' = TRUE /\ fellBack' = FALSE
                               /\ MHeard
                               /\ okLv' = IF r = Floor THEN FloorOk(n, r) ELSE MAck(n, r)
                               /\ mTx' = MAck(n, r)
                 \/ \* at the floor, S's poll (FLOOR_POLL_EVERY) naming the next rung l:
                    \* M's ok_lv is the floor, the rung of the round it answers
                    \* (m_on_ctl: pat_waiting or floor_waiting), and S, asking for
                    \* a rung M's rounds have not come on, arms CAR_T_W
                    /\ r = Floor /\ SKeys(FALSE)
                    /\ \E l \in All, lostS \in Lossy(lossS, clean) :
                         /\ sBind' = l /\ sPrev' = r /\ wArmed' = (l # r)
                         /\ wk' = -1                  \* a poll, not an ack: WastedFB's
                         /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                         /\ IF lostS THEN
                               /\ wf' = 0 /\ mDone' = FALSE /\ mHeard' = FALSE
                               /\ floorSilent' = fs /\ mCtlFloor' = cf
                               /\ mTx' = r /\ fellBack' = fb /\ okLv' = okLv
                            ELSE
                               /\ wf' = Bw /\ mDone' = TRUE /\ mHeard' = TRUE /\ fellBack' = FALSE
                               /\ MHeard
                               /\ okLv' = r /\ mTx' = l
        \* after the branches: fellBack' is set there
        /\ wfb' = IF ~fellBack' \/ lostM \/ lostR \/ decoded THEN 0
                  ELSE IF sBind # r THEN Min(wfb + 1, WCap) ELSE wfb

\* M asks S where it stands: on DATAC16, which S decodes on any rung, or on
\* MFSK (mCtlFloor), which S decodes only bound to the floor.
Req(clean) ==
    /\ lastKind' = "req"
    /\ UNCHANGED <<lastLv, mSent, mGot>>
    /\ \E lostM \in Lossy(lossM, clean) :
        IF lostM \/ ((mCtlFloor \/ Deaf) /\ sBind # Floor) THEN
           /\ SDeaf /\ WaMiss(~lostM)
           /\ mHeard' = FALSE /\ floorSilent' = floorSilent
           /\ mCtlFloor' \in {mCtlFloor, FALSE}          \* LOSS_HOLD_MS may expire
           /\ lossM' = IF lostM THEN lossM + 1 ELSE lossM
           /\ wf' = IF lostM THEN 0 ELSE wf
           /\ UNCHANGED <<mTx, okLv, fellBack, mDone, lossS>>
        ELSE
           /\ SHeard /\ UNCHANGED sHave /\ lossM' = 0
           /\ SKeys(sHave >= mSent)
           /\ IF sHave >= mSent THEN
                 \E n \in AckNames(sBind), lostS \in Lossy(lossS, clean) :
                   \* from the floor: the REQ is about a round of M's there
                   \* (s_floor_ack: req_lv), as M decides it (last_lv)
                   LET fl == lastLv = Floor IN
                   /\ sBind' = BindAck(n)
                   /\ sPrev' = IF fl /\ n # None THEN Floor ELSE PrevAck(n, sPrev)
                   /\ wArmed' = (fl /\ n # None /\ n # Floor)
                   /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                   /\ IF lostS THEN
                         /\ wf' = 0 /\ mHeard' = FALSE
                         /\ UNCHANGED <<mTx, okLv, fellBack, mDone, floorSilent, mCtlFloor>>
                      ELSE
                         /\ wf' = wf /\ mDone' = TRUE /\ mHeard' = TRUE /\ fellBack' = FALSE
                         /\ MHeard
                         \* a deaf S's ack names nothing: ok_lv = last_lv, tx_level kept
                         \* ("old", "s") or the floor ("both")
                         /\ IF Deaf THEN okLv' = MAck(n, lastLv) /\ mTx' = MAck(n, mTx)
                            ELSE /\ mTx' = AckLv(n)
                                 /\ okLv' = IF lastLv = Floor THEN FloorOk(n, AckLv(n)) ELSE AckLv(n)
              ELSE
                 \E l \in All, lostS \in Lossy(lossS, clean) :
                   /\ sBind' = l /\ sPrev' = sPrev
                   /\ wArmed' = (sPrev # -1 /\ l # sPrev)
                   /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                   /\ mDone' = FALSE
                   /\ IF lostS THEN
                         /\ wf' = 0 /\ mHeard' = FALSE
                         /\ UNCHANGED <<mTx, okLv, fellBack, floorSilent, mCtlFloor>>
                      ELSE
                         /\ wf' = wf /\ mHeard' = TRUE /\ fellBack' = FALSE
                         /\ MHeard
                         /\ okLv' = lastLv /\ mTx' = l
    /\ wfb' = IF fellBack' THEN wfb ELSE 0           \* a REQ sends no round
    \* S's answer, heard or not, is its own decision
    /\ wk' = IF lastKind' = "req" /\ sSilent' = 0 THEN -1 ELSE wk

\* M polls S for its reply, its control on MFSK (Deaf): S decodes it only
\* bound to the floor, and answers with what it has, in a poll that asks
\* for nothing: an ack (send_poll_ex), which M takes as one (m_on_ctl).  A
\* poll S is not bound for counts in wf, as a round would.
Poll(clean) ==
    /\ lastKind' = "poll"
    /\ UNCHANGED <<lastLv, mSent, fellBack, mDone, wfb, wk>>
    /\ \E lostM \in Lossy(lossM, clean) :
        IF lostM \/ sBind # Floor THEN
           /\ SDeaf /\ WaMiss(~lostM)
           /\ mHeard' = FALSE
           /\ lossM' = IF lostM THEN lossM + 1 ELSE lossM
           /\ wf' = IF lostM THEN 0 ELSE Min(wf + 1, WCap)
           /\ UNCHANGED <<mGot, floorSilent, mCtlFloor, lossS, mTx, okLv>>
        ELSE
           /\ SHeard /\ lossM' = 0 /\ SKeys(TRUE)
           /\ sBind' = BindAck(None) /\ wArmed' = FALSE
           /\ UNCHANGED <<sPrev, sHave>>
           /\ \E lostS \in Lossy(lossS, clean) :
                /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                /\ IF lostS THEN
                      /\ wf' = 0 /\ mHeard' = FALSE /\ UNCHANGED <<mGot, floorSilent, mCtlFloor, mTx, okLv>>
                   ELSE
                      /\ wf' = wf /\ mHeard' = TRUE /\ mGot' = sHave /\ MHeard
                      /\ mTx' = MAck(None, mTx) /\ okLv' = MAck(None, okLv)

\* M polls S, its control on the control mode (not Deaf): S decodes it on
\* any rung.  Between two messages (M has nothing waiting) the poll disarms
\* S's CAR_T_W, as anything of M's does (s_heard_m); with M's round
\* unanswered (SData: m_decide_send gives the turn away on the quantum) M has data
\* waiting, its next turn a round, and under "data" a watch S's ack from the
\* floor armed (wk >= 0: the code's poll_n <= 0 with s_prev_lv at the floor)
\* is re-armed for it after S's answer (s_on_ctl).  S's answer, when M hears it, then asks M's round on
\* the rung S listens on, and M takes it (m_on_ctl: tx_level from the poll's
\* level); between messages M is there already.  At most one poll in a row.
CtlPoll(clean, keep) ==
    /\ lastKind' = "poll"
    /\ UNCHANGED <<lastLv, mSent, fellBack, mDone, wfb, okLv, mGot, wk>>
    /\ \E lostM \in Lossy(lossM, clean) :
        IF lostM THEN
           /\ SDeaf /\ WaMiss(FALSE)
           /\ mHeard' = FALSE /\ lossM' = lossM + 1 /\ wf' = 0
           /\ UNCHANGED <<floorSilent, mCtlFloor, lossS, mTx>>
        ELSE
           /\ SHeard /\ lossM' = 0 /\ SKeys(FALSE)
           /\ wArmed' = (wArmed /\ (PollWatch = "keep" \/ (keep /\ wk >= 0)))
           /\ UNCHANGED <<sBind, sPrev, sHave>>
           /\ wf' = wf
           /\ \E lostS \in Lossy(lossS, clean) :
                /\ lossS' = IF lostS THEN lossS + 1 ELSE 0
                /\ IF lostS THEN mHeard' = FALSE /\ UNCHANGED <<floorSilent, mCtlFloor, mTx>>
                   ELSE mHeard' = TRUE /\ MHeard /\ mTx' = sBind

\* KD_BOTH only above the floor, and not to a deaf S (both_ok).
Kinds(r) == IF r = Floor \/ Deaf THEN {"round"} ELSE {"round", "both"}

CanFallBack == okLv # -1 /\ lastLv # okLv /\ ~fellBack

\* The floor rule of m_decide_send: another floor round while the cap allows.
\* A poll after an unanswered floor round leaves M on the floor (lastLv).
OnFloor  == lastKind \in {"round", "poll"} /\ lastLv = Floor
FloorCap == IF fellBack THEN FB ELSE FMax
FsNext   == Min(floorSilent + 1, FsCap)
Continue(clean) ==
    Round(mSent, Floor, fellBack, "round", FsNext, mCtlFloor \/ FsNext >= FL, clean)

\* m_decide_send after silence: the floor rule, then the fall-back, then the REQ.
SilentSend(clean) ==
    IF OnFloor /\ floorSilent + 1 <= FloorCap THEN Continue(clean)
    ELSE IF CanFallBack THEN
       Round(mSent, okLv, TRUE, "round", IF OnFloor THEN FsNext ELSE floorSilent, mCtlFloor, clean)
    ELSE Req(clean)

\* m_decide_recv after a KD_BOTH that drew nothing: the fall-back once (#448).
TurnMine(clean) ==
    IF CanFallBack THEN Round(mSent, okLv, TRUE, "round", floorSilent, mCtlFloor, clean)
    ELSE Round(mSent, mTx, fellBack, "round", floorSilent, mCtlFloor, clean)

MStep(clean) ==
    \/ /\ mDone /\ mSent < N
       /\ \E kd \in Kinds(mTx) : Round(mSent + 1, mTx, fellBack, kd, floorSilent, mCtlFloor, clean)
    \/ /\ Deaf /\ mDone /\ mGot < mSent
       /\ Poll(clean)
    \/ /\ ~Deaf /\ mDone /\ mSent < N /\ lastKind # "poll"
       /\ CtlPoll(clean, FALSE)
    \/ /\ SData /\ ~Deaf /\ ~mDone /\ ~mHeard /\ lastKind = "round"
       /\ CtlPoll(clean, PollWatch = "data")
    \/ /\ ~mDone /\ mHeard
       /\ \E kd \in Kinds(mTx) : Round(mSent, mTx, fellBack, kd, floorSilent, mCtlFloor, clean)
    \/ /\ ~mDone /\ ~mHeard
       /\ IF lastKind = "both" THEN (Req(clean) \/ TurnMine(clean))
          ELSE SilentSend(clean)
MNext == MStep(FALSE)

Finished == mDone /\ mSent = N /\ (~Deaf \/ mGot = N)
Done == Finished /\ UNCHANGED vars
Next == MNext \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(MNext)
        /\ SF_vars(MStep(TRUE) /\ lastKind' = "round" /\ lastLv' = sBind)
        /\ SF_vars(MStep(TRUE) /\ lastKind' = "req")
        /\ SF_vars(MStep(TRUE) /\ lastKind' = "poll")

TypeOK ==
    /\ mTx \in All /\ sBind \in All /\ lastKind \in {"none", "round", "both", "req", "poll"}
    /\ okLv \in All \cup {-1} /\ lastLv \in All \cup {-1} /\ sPrev \in All \cup {-1}
    /\ mSent \in 0 .. N /\ sHave \in 0 .. N /\ mGot \in 0 .. N /\ lossM \in 0 .. L /\ lossS \in 0 .. L
    /\ floorSilent \in 0 .. FsCap /\ sSilent \in 0 .. FS /\ wf \in 0 .. WCap /\ wfb \in 0 .. WCap
    /\ wa \in -1 .. ACap /\ wk \in -1 .. WCap
    /\ fellBack \in BOOLEAN /\ mCtlFloor \in BOOLEAN /\ wArmed \in BOOLEAN /\ sFell \in BOOLEAN
Delivered == <>Finished
Agree == mHeard => mTx = sBind
WastedF == wf <= W
\* After an unconfirmed fall-back, rounds sent where S does not listen (#529).
WastedFB == wfb <= B
\* After a deaf S's ack, keydowns sent where S does not listen before it keys
\* again (#736): what the rung S's ack leaves it on costs.
WastedAck == wa <= A
\* M asks rather than fall back blind to the floor after S's ack from the
\* floor named a rung: at most the one floor round S's CAR_T_W cannot save
\* (the ack lost, M's round again on the floor, S still on the rung), until
\* S decides anew (its next answer, heard by M or not).
WastedFloorAck == wk <= 1
=============================================================================
