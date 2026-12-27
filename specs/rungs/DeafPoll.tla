------------------------------- MODULE DeafPoll -------------------------------
(***************************************************************************)
(* Where the caller's control goes when the callee is control-deaf: on the *)
(* MFSK floor, or on the rung the callee's payload decoder is on.  A deaf  *)
(* callee decodes the caller's control only where that decoder listens.    *)
(* Mirrors datalink_arq/carousel.c (my_ctl_mode, m_key_plan, m_on_ctl, the *)
(* master branch of car_on_pattern):                                       *)
(*                                                                         *)
(*   M keeps the rung S's decoder is on (s_prev_lv; None: the floor).  S's *)
(*   poll sets it to the rung asked, S's pattern to the rung of M's round, *)
(*   a deaf S's ack (which names nothing and binds the floor) to None.     *)
(*   S's data leaves it.  A keydown of M's that drew nothing of S's        *)
(*   (m_heard) clears it, and so does M's round.                           *)
(*                                                                         *)
(*   S may answer a round with its poll and its data in one keydown, and   *)
(*   M hear the data alone: M has heard S and not where S listens now.  *)
(*   That is what M's round clears the rung for (carousel_bench, seed 95  *)
(*   fade:-5 bidir).                                                       *)
(*                                                                         *)
(*   S moves its decoder only as it says in an answer, or, when it decodes *)
(*   nothing of a keydown, back to the rung M's rounds came on (CAR_T_W)   *)
(*   or to the floor (S_FALLBACK_MS).                                      *)
(*                                                                         *)
(* An exchange -- M's keydown and S's answer -- is one step; any keydown   *)
(* may be lost.  M's choice between a control frame and a round is free.   *)
(*                                                                         *)
(* Not modelled: time, S's deafness ending (its control then goes on the   *)
(* control mode, which S always decodes), a continuation of S's data       *)
(* reaching M when S missed M's keydown, and M's rung choice.              *)
(*                                                                         *)
(* Properties:                                                             *)
(*   OnRung      a control frame sent on a rung goes where S listens;      *)
(*   AfterHeard  after a keydown S answered and M heard, M's next control  *)
(*               frame goes where S listens, rung or floor -- unless S's   *)
(*               poll was lost and only its data came.                     *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS Rungs,   \* the rungs above the floor ({1, 2} is enough)
          Mutant   \* "none", or one rule changed:
                   \*   "floor":   control always on the floor (before the rule)
                   \*   "noreset": an unanswered keydown leaves the rung
                   \*   "pollonly": only a poll or a pattern counts as an
                   \*              answer; S's data clears the rung
                   \*   "noround": M's round leaves the rung

Floor == 0
None  == -1
All   == Rungs \cup {Floor}

VARIABLES
    mRung,     \* M: s_prev_lv, S's decoder as M takes it
    mTx,       \* M: tx_level, the rung S last asked its rounds on
    mHeard,    \* M: S keyed since M's last keydown, and M heard it
    mAnswered, \* M: ...with a poll or a pattern (s_answered)
    sBind,     \* S: where its payload decoder listens
    sPrev,     \* S: the rung M's rounds last came on (None: none)
    wArmed,    \* S: the fallback to sPrev is armed (CAR_T_W)
    half,      \* ghost: M heard S's data and not the poll sent with it
    offRung,   \* ghost: the last keydown was control on a rung S was not on
    lost       \* ghost: the last keydown was control, after an answered one,
               \* sent where S does not listen

vars == <<mRung, mTx, mHeard, mAnswered, sBind, sPrev, wArmed, half, offRung, lost>>

\* The rung after the reset an unanswered keydown makes (m_key_plan).
Kept ==
    CASE Mutant = "noreset"  -> mRung
      [] Mutant = "pollonly" -> IF mAnswered THEN mRung ELSE None
      [] OTHER               -> IF mHeard THEN mRung ELSE None

CtlOn(r) == IF Mutant = "floor" \/ r = None THEN Floor ELSE r

Init ==
    /\ mRung = None /\ mHeard = FALSE /\ mAnswered = FALSE
    /\ mTx \in All /\ sBind = mTx /\ sPrev = None /\ wArmed = FALSE
    /\ half = FALSE /\ offRung = FALSE /\ lost = FALSE

\* S decodes nothing of the keydown: it stays, or one of its timers moves it.
SMisses ==
    /\ \/ UNCHANGED <<sBind, wArmed>>
       \/ wArmed /\ sPrev # None /\ sBind' = sPrev /\ wArmed' = FALSE
       \/ sBind' = Floor /\ wArmed' = FALSE
    /\ UNCHANGED sPrev
    /\ mHeard' = FALSE /\ mAnswered' = FALSE

\* M hears nothing: S's answer, if any, is lost.
Unheard(r) == mHeard' = FALSE /\ mAnswered' = FALSE /\ mRung' = r /\ UNCHANGED mTx

\* S's poll asking for rung l, bound at once.
Ask(r, came) ==
    \E l \in All :
        /\ sBind' = l /\ sPrev' = came /\ wArmed' = (came # None /\ l # came)
        /\ \/ Unheard(r)
           \/ /\ mHeard' = TRUE /\ mAnswered' = TRUE /\ mTx' = l
              /\ mRung' = IF l = Floor THEN None ELSE l

\* A deaf S's ack: names nothing, binds the floor; M's next round goes there.
Ack(r, came) ==
    /\ sBind' = Floor /\ sPrev' = came /\ wArmed' = FALSE
    /\ \/ Unheard(r)
       \/ mHeard' = TRUE /\ mAnswered' = TRUE /\ mTx' = Floor /\ mRung' = None

\* S's own data, polled for: its decoder stays, and M learns nothing of it.
Data(r) ==
    /\ wArmed' = FALSE /\ UNCHANGED <<sBind, sPrev>>
    /\ \/ Unheard(r)
       \/ mHeard' = TRUE /\ mAnswered' = FALSE /\ mRung' = r /\ UNCHANGED mTx

\* S's poll asking for rung l, with its data after it; the poll alone is lost.
DataOnly(r, came) ==
    \E l \in All :
        /\ sBind' = l /\ sPrev' = came /\ wArmed' = (l # came)
        /\ mHeard' = TRUE /\ mAnswered' = FALSE /\ mRung' = r /\ UNCHANGED mTx

\* A pattern answering M's round: S stays where the round came.
Pattern(r, came) ==
    /\ sPrev' = came /\ wArmed' = FALSE /\ UNCHANGED sBind
    /\ \/ Unheard(r)
       \/ /\ mHeard' = TRUE /\ mAnswered' = TRUE /\ UNCHANGED mTx
          /\ mRung' = IF came = Floor THEN None ELSE came

\* M keys a control frame: a poll for S's data, an ack, or a REQ.
Control ==
    LET r  == Kept
        on == CtlOn(r)
    IN
    /\ offRung' = (on # Floor /\ on # sBind)
    /\ lost' = (mHeard /\ ~half /\ on # sBind)
    /\ half' = FALSE
    /\ \/ SMisses /\ mRung' = r /\ UNCHANGED mTx
       \/ /\ on = sBind
          /\ \/ Data(r)
             \/ Ask(r, sPrev)
             \/ Ack(r, sPrev)

\* M keys a round: on the rung asked, or after silence on any (its fall-back).
Round ==
    \E lv \in IF mHeard THEN {mTx} ELSE All :
        LET r == IF Mutant = "noround" THEN Kept ELSE None
        IN
        /\ offRung' = FALSE /\ lost' = FALSE
        /\ \/ SMisses /\ mRung' = r /\ UNCHANGED mTx /\ half' = FALSE
           \/ /\ lv = sBind
              /\ \/ (Ask(r, lv) \/ Ack(r, lv) \/ Pattern(r, lv)) /\ half' = FALSE
                 \/ DataOnly(r, lv) /\ half' = TRUE

Next == Control \/ Round
Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ mRung \in Rungs \cup {None} /\ mTx \in All /\ sBind \in All /\ sPrev \in All \cup {None}
    /\ mHeard \in BOOLEAN /\ mAnswered \in BOOLEAN /\ wArmed \in BOOLEAN
    /\ half \in BOOLEAN /\ offRung \in BOOLEAN /\ lost \in BOOLEAN
OnRung == ~offRung
AfterHeard == ~lost
=============================================================================
