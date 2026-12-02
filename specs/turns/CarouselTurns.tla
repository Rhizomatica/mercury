---------------------------- MODULE CarouselTurns -----------------------------
(***************************************************************************)
(* Who may key, and when: the turn rules of docs/CAROUSEL-TURNS.md, in    *)
(* discrete time.  Two half-duplex stations share one channel.            *)
(*                                                                         *)
(*   M, the caller, is the session's only timing master.  It may key a    *)
(*   keydown of any length at any time, as long as the keydown (with a     *)
(*   guard either side) misses every interval in which S could be on the  *)
(*   air.  M computes those intervals from its own keydowns' end times,   *)
(*   which it knows exactly; it never relies on hearing or sensing S.     *)
(*                                                                         *)
(*   S, the callee, keys only in slots anchored to the end of an M        *)
(*   keydown it decoded: the response slot (Tg after that end) and up to  *)
(*   K continuation slots after it, each P(r) later.  It learns the end   *)
(*   only by decoding, at most D after it (late decodes are not answered),*)
(*   and anchors to the time it decoded, so its slots start up to D late. *)
(*   Each S keydown is at most r long, the length M's keydown allowed.   *)
(*   A newer decoded M keydown replaces the anchor.                       *)
(*                                                                         *)
(* The channel loses any M keydown (S does not decode it); what S sends   *)
(* is irrelevant to safety, because M never acts on it for timing.        *)
(*                                                                         *)
(* Safety: the two are never on the air at the same time.                 *)
(*                                                                         *)
(* With CLOSE, what lets M take a slot as over (m_close_slot,             *)
(* m_close_from, m_close_spent, pattern_in_time in carousel.c):           *)
(*   - S's keydown is a round (its frames name the M keydown and slot),   *)
(*     a status saying it has nothing (in a response slot), or a pattern  *)
(*     (no name; in a response slot).  S continues in a later slot only   *)
(*     after a round of its own on that anchor.                           *)
(*   - M, hearing a round, closes its slot; a status, every slot of that  *)
(*     keydown; either way, every slot of every older keydown too (S      *)
(*     re-anchors on each M keydown it decodes).                          *)
(*   - M detects a pattern up to DP after it ends; it takes it -- as the  *)
(*     answer to its latest keydown, closing slot 0 and older keydowns --  *)
(*     only off the air, and only in time: no sooner than Tg + PMIN after *)
(*     that keydown, no later than DP past its response slot.             *)
(*   - M watches the response slot of a keydown with continuation slots *)
(*     (m_watch): when it is over with no carrier of S's since it opened, *)
(*     S sent no round in it, so it will not continue: all its slots are  *)
(*     over.  Not for a keydown M keyed after hearing a round of S's     *)
(*     (#670): S is mid-stream, and continues on one anchor or the other. *)
(*     Carrier sense is ideal unless CSMISS lets it miss a whole round, or *)
(*     Mutant = "csmiss".  A round of S's M then hears in one of those   *)
(*     slots proves it wrong: the slots after it open again (#670).       *)
(* With DISC, M also keys the FSM's DISCONNECT, which S answers TgD after *)
(* it decodes it (one slot), and logs it (car_log_ctl).  With FALSEPAT,   *)
(* M's pattern detector may false-alarm.  With ONE, an M keydown may be a *)
(* poll for one frame (an idle ask): it has the response slot only, no    *)
(* continuations, at both ends -- each reads it from the keydown itself. *)
(* With LINGER, S may leave the session at any time it is off the air     *)
(* (its DISCONNECT unanswered, arq_fsm.c end_unanswered) and linger: M,   *)
(* which never heard it, keys on by its slot rule, and S answers only an  *)
(* M keydown it decodes the end of (a frame with left = 0), in that       *)
(* keydown's response slot, with its DISCONNECT (LD long), and only if it *)
(* fits the slot (LD <= r).  An M keydown may then be two frames: a head  *)
(* that ends h into it (a poll with a round behind it) and the rest; S    *)
(* may decode the head, but the in-slot rule does not answer it.          *)
(* With QUIET, M may also key the DISCONNECT it keys for a peer it has    *)
(* not heard from in ARQ_CAR_PEER_QUIET_MS (car_disconnect_must_wait):    *)
(* it waits out the response slot of each keydown in its log it has not  *)
(* heard S finish (car_answer_due_ms), and no continuation slot.  M hears *)
(* nothing on a one-way path while S answers it, so this is the slot S    *)
(* is surely in; a continuation it is in only after a round of its own    *)
(* (K7EK answered VE4KLM's polls, 2026-11-28, #695).  NoOverlapAnswer is   *)
(* NoOverlap but for a quiet DISCONNECT over a continuation slot; that    *)
(* overlap the rule accepts (CarouselTurns_quietcont.cfg shows it).       *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

(* With EARLY (#495), M also takes an empty response slot as over before  *)
(* its end: of a keydown with no continuation slots, once S's keydown,     *)
(* had it come, would have been sensed -- ES after the latest S may start  *)
(* in the slot (D after it opens) -- if nothing of S's was sensed since    *)
(* the slot opened.  Sensing is ideal but takes ES, unless                *)
(* Mutant = "csmiss".                                                      *)

CONSTANTS Tg,    \* turnaround: S's slot opens this long after the end it anchors to
          D,     \* the latest S decodes (and so learns the end of) an M keydown
          G,     \* M's guard either side of a slot
          K,     \* continuation slots after the response slot
          A,     \* continuation spacing: the gap after an S keydown's latest end
          ML,    \* the lengths M's keydowns may have
          RL,    \* the S keydown lengths an M keydown may allow
          H,     \* horizon (time bound for TLC)
          CLOSE, \* the slot-closing rules (above)
          DP,    \* the latest M detects a pattern after it ends
          PMIN,  \* pattern_in_time: no sooner than Tg + PMIN after M's keydown
          DISC,  \* M also keys DISCONNECTs
          TgD,   \* ...which S answers this long after it decodes one
          FALSEPAT, \* M's pattern detector may false-alarm
          ONE,   \* M keys one-frame polls, which have no continuation slots
          LINGER, \* S may leave the session and linger (above)
          LD,    \* ...its DISCONNECT's length
          QUIET, \* M also keys a quiet peer's DISCONNECT (above)
          CSMISS, \* M's carrier sense may miss a whole keydown of S's (m_watch):
                 \*   "none"  ideal
                 \*   "after" in the response slot of a keydown M logged after a
                 \*           round of S's it heard (S mid-stream: VE4KLM <- K7EK,
                 \*           2026-11-24, a floor round neither decoded nor sensed)
                 \*   "any"   in any response slot
          EARLY, \* M ends an empty response slot early (#495, m_early_close)
          ES,    \* ...once S's keydown, had it come, would be sensed: this long
                 \* after the latest it may start
          Mutant \* "none", or one rule broken (to show the model can fail):
                 \*   "nogrid": M minds only the response slot, not continuations
                 \*   "late":   S answers a decode up to D+1 late
                 \*   "long":   S keys one unit longer than allowed
                 \*   "blind":  S also keys on a timer of its own (today's design)
                 \*   "reuse":  S keys twice in one slot (M took it as over)
                 \*   with CLOSE / DISC:
                 \*   "spentany":  S continues after a status of nothing
                 \*   "anytime":   M takes a pattern whenever it hears one
                 \*   "closenewer": M closes newer keydowns' slots too, not only older
                 \*   "nologdisc": M does not log its DISCONNECT
                 \*   "csmiss":    M's carrier sense misses a keydown of S's
                 \*                (m_watch frees slots S continues in)
                 \*   "freeafter": m_watch frees a keydown's slots although M
                 \*                logged it after a round of S's it heard (the
                 \*                rule before #670)
                 \*   "noreopen":  a round of S's heard in a slot m_watch had freed
                 \*                leaves the slots after it freed (before #670's
                 \*                second rule)
                 \*   with EARLY:
                 \*   "earlynod": M's early time forgets S's decode delay D
                 \*                (m_watch frees slots S continues in; with
                 \*                EARLY, an empty-looking slot S keys in)
                 \*   with ONE:
                 \*   "onecont":  S continues after a one-frame poll (M keeps
                 \*               no continuation slots for it)
                 \*   with LINGER:
                 \*   "lingerdecode": the lingering S answers any frame it
                 \*               decodes, a head too, a guard after it, fit or
                 \*               not (#679 as first written)
                 \*   "lingerfit": ...only a keydown's end, in its slot, but
                 \*               whether or not the DISCONNECT fits
                 \*   with QUIET:
                 \*   "quietany": the quiet peer's DISCONNECT keys at once,
                 \*               clear of no slot (before #695)

ASSUME Tg \in Nat /\ D \in Nat /\ G \in Nat /\ K \in Nat /\ A \in Nat
ASSUME ML \subseteq Nat \ {0} /\ RL \subseteq Nat \ {0}
ASSUME CLOSE \in BOOLEAN /\ DISC \in BOOLEAN /\ FALSEPAT \in BOOLEAN /\ ONE \in BOOLEAN
ASSUME DP \in Nat /\ PMIN \in Nat /\ TgD \in Nat
ASSUME LINGER \in BOOLEAN /\ LD \in Nat \ {0}
ASSUME QUIET \in BOOLEAN
ASSUME CSMISS \in {"none", "after", "any"}
ASSUME EARLY \in BOOLEAN /\ ES \in Nat

VARIABLES
    t,         \* now
    mOn,       \* M on the air
    mEnd,      \* ...until then
    mR,        \* ...allowing S keydowns this long
    mDc,       \* ...a DISCONNECT
    mQ,        \* ...a quiet peer's DISCONNECT (QUIET)
    mOne,      \* ...a one-frame poll
    mHead,     \* ...whose head frame ends then (LINGER), or -1
    mLog,      \* M's recent keydowns: [e: end, r: allowed length, dc: a DISCONNECT,
               \*   one: a one-frame poll]
    inflight,  \* M frames S may still decode: [e, r, dc, one, last]; last:
               \*   it ends its keydown, else a head frame (LINGER)
    sOn,       \* S on the air
    sEnd,      \* ...until then
    sBeg,      \* ...from then (tracked with EARLY only; else -1)
    sSlot,     \* ...in this slot: [e: the M keydown it answers, i, dc]
    sKind,     \* ...as "round", "status" (nothing to send) or "pattern"
    anchor,    \* S's slots: [e: which M keydown, eh: its end as S learned it,
               \*   r, i: next slot, dc, one, sr: S sent a round on it] or NoAnchor
    pPend,     \* the end of S's pattern M may still detect, or -1
    mDone,     \* slots M heard S's keydown in, end to end: S keys once per
               \* slot, so they are over (S's frames name keydown and slot)
    lg,        \* S has left the session and lingers (LINGER)
    hr,        \* M heard a round of S's since its last keydown ended: the next
               \* keydown it logs is after a round (car_mlog_t: after_round)
    mW,        \* M's keydowns whose slots MWatch freed on silence alone, no round
               \* of S's heard in them since (CAR_LOG_WATCHED)
    mHc        \* history: keydowns M heard S continue on after MWatch freed them

SetMax(S) == CHOOSE x \in S : \A y \in S : y <= x
SetMin(S) == CHOOSE x \in S : \A y \in S : x <= y

vars == <<t, mOn, mEnd, mR, mDc, mQ, mOne, mHead, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, lg, hr, mW, mHc>>
NoAnchor == [e |-> 0, eh |-> 0, r |-> 0, i |-> -1, dc |-> FALSE, one |-> FALSE, sr |-> FALSE, lg |-> FALSE]

P(r) == r + A                                   \* slot period
Gt(dc) == IF dc THEN TgD ELSE Tg                \* turnaround
\* A DISCONNECT has one slot, and so has a one-frame poll: M's count...
Kof(k) == IF k.dc \/ k.one THEN 0 ELSE K
\* ...and S's (a lingering S keys in the response slot only)
KofS(a) == IF a.dc \/ a.lg \/ (a.one /\ Mutant # "onecont") THEN 0 ELSE K
\* Slot i of an M keydown that ended at e, allowing r: S starts in
\* [e + Tg + i*P(r), e + Tg + D + i*P(r)] and is done r later at most.
SLo(k, i) == k.e + Gt(k.dc) + i * P(k.r)
SHi(k, i) == k.e + Gt(k.dc) + D + i * P(k.r) + k.r
\* [a, b) and [c, d) meet
Meet(a, b, c, d) == a < d /\ c < b

\* M's only rule: [s - G, s + L + G) misses every slot of every keydown in
\* its log that it has not heard S finish.
FreeFor(s, L) ==
    \A k \in mLog : \A i \in 0 .. Kof(k) :
        \/ (Mutant = "nogrid" /\ i > 0)
        \/ [e |-> k.e, i |-> i] \in mDone
        \/ ~Meet(s - G, s + L + G, SLo(k, i), SHi(k, i))

\* A keydown's slots are all over: M forgets it.
Expired(k) == t >= SHi(k, Kof(k)) + G

\* M closes: every slot of every keydown older than the one S answered
\* (m_close_from), and every slot of a keydown S said it has nothing for.
Older(e) == IF CLOSE THEN {[e |-> k.e, i |-> j] : k \in {x \in mLog : x.e < e \/ (Mutant = "closenewer" /\ x.e # e)},
                                                  j \in 0 .. K} ELSE {}
AllOf(e) == {[e |-> e, i |-> j] : j \in 0 .. K}
\* M's latest keydown, which a pattern is taken to answer
Latest == CHOOSE k \in mLog : \A x \in mLog : x.e <= k.e
InTime == mLog # {} /\ (Mutant = "anytime" \/
          (t >= Latest.e + Tg + PMIN /\ t <= SHi(Latest, 0) + DP))
TakePattern == mDone' = mDone \cup {[e |-> Latest.e, i |-> 0]} \cup Older(Latest.e)

Init ==
    /\ t = 0 /\ mOn = FALSE /\ mEnd = 0 /\ mR = 0 /\ mDc = FALSE /\ mQ = FALSE /\ mOne = FALSE /\ mHead = -1 /\ mLog = {}
    /\ inflight = {} /\ sOn = FALSE /\ sEnd = 0 /\ sBeg = -1 /\ anchor = NoAnchor
    /\ sSlot = [e |-> 0, i |-> -1, dc |-> FALSE] /\ sKind = "round" /\ pPend = -1 /\ mDone = {} /\ lg = FALSE
    /\ hr = FALSE /\ mW = {} /\ mHc = {}

\* ---- M ----
\* (a DISCONNECT as any other: car_disconnect_must_wait keys it free).  h > 0:
\* its first frame ends h into it.
MStart(L, R, dc, one, h) ==
    /\ ~mOn
    /\ FreeFor(t, L)
    /\ t + L <= H
    /\ mOn' = TRUE /\ mEnd' = t + L /\ mR' = R /\ mDc' = dc /\ mQ' = FALSE /\ mOne' = one
    /\ mHead' = IF h > 0 THEN t + h ELSE -1
    /\ UNCHANGED <<lg, t, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

MStop ==
    /\ mOn /\ t = mEnd
    /\ mOn' = FALSE
    /\ mLog' = {k \in mLog : ~Expired(k)} \cup
              (IF mDc /\ Mutant = "nologdisc" THEN {} ELSE {[e |-> t, r |-> mR, dc |-> mDc, one |-> mOne, ar |-> hr]})
    /\ hr' = FALSE
    /\ mDone' = {d \in mDone : \E k \in mLog' : k.e = d.e}
    /\ mW' = {e \in mW : \E k \in mLog' : k.e = e}
    /\ inflight' = inflight \cup {[e |-> t, r |-> mR, dc |-> mDc, one |-> mOne, last |-> TRUE]}
    /\ UNCHANGED <<mHead, lg, t, mEnd, mR, mDc, mQ, mOne, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mHc>>

\* A quiet peer's DISCONNECT (QUIET): it keys once every response slot in
\* M's log not heard over has ended, a guard after it (car_answer_due_ms),
\* whatever continuation slots are still ahead.
MStartQuiet(L, R) ==
    /\ QUIET /\ ~mOn
    /\ \/ Mutant = "quietany"
       \/ \A k \in mLog : [e |-> k.e, i |-> 0] \in mDone \/ t >= SHi(k, 0) + G
    /\ t + L <= H
    /\ mOn' = TRUE /\ mEnd' = t + L /\ mR' = R /\ mDc' = TRUE /\ mQ' = TRUE /\ mOne' = FALSE
    /\ mHead' = -1
    /\ UNCHANGED <<lg, t, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

\* The head frame of a two-frame keydown ends, M still on the air.
MHead ==
    /\ mOn /\ t = mHead
    /\ mHead' = -1
    /\ inflight' = inflight \cup {[e |-> t, r |-> mR, dc |-> mDc, one |-> mOne, last |-> FALSE]}
    /\ UNCHANGED <<lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

\* #510 (m_watch): a keydown with continuation slots whose response slot is
\* over with no carrier of S's since it opened: all its slots are over.
\* Carrier sense is ideal unless Mutant = "csmiss" (a keydown of S's unsensed).
\* Only with CLOSE: without it S continues without a round of its own in the
\* response slot (Kinds), and the rule does not hold.
\* #670: not a keydown M logged after a round of S's it heard (k.ar): S is
\* mid-stream, and its silence in the response slot is no sign it stopped.
\* The carrier M senses is S's unless CSMISS lets it miss one (above).
CsMiss(k) == CSMISS = "any" \/ (CSMISS = "after" /\ k.ar)

\* #495 (m_early_close): a keydown with no continuation slots (an ack, a REQ,
\* a round whose answer opens with a control frame) whose response slot shows
\* nothing of S's ES after the latest S may key in it: the slot is over.
\* S keys in the slot at once (s_slot checks no carrier), at most D late, so a
\* keydown of S's in it started by SLo + D and is sensed by SLo + D + ES.
\* Sensing is ideal past ES -- S's latest keydown, if it started in the slot
\* and has been on the air at least ES -- unless Mutant = "csmiss".
EarlyAt(k) == SLo(k, 0) + (IF Mutant = "earlynod" THEN 0 ELSE D) + ES
SensedSince(lo) == sBeg >= lo /\ (IF sOn THEN t ELSE sEnd) - sBeg >= ES /\ Mutant # "csmiss"
MEarly(k) ==
    /\ EARLY /\ k \in mLog /\ Kof(k) = 0 /\ ~k.dc
    /\ [e |-> k.e, i |-> 0] \notin mDone
    /\ t >= EarlyAt(k) /\ t < SHi(k, 0) + G
    /\ ~SensedSince(SLo(k, 0))
    /\ mDone' = mDone \cup {[e |-> k.e, i |-> 0]}
    /\ UNCHANGED <<lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mHead, mLog, inflight,
                   sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, hr, mW, mHc>>

MWatch(k) ==
    /\ CLOSE /\ k \in mLog /\ Kof(k) > 0 /\ t >= SHi(k, 0)
    /\ ~k.ar \/ Mutant = "freeafter"
    /\ [e |-> k.e, i |-> 0] \notin mDone          \* S's answer not heard (done & 1u)
    /\ (~sOn /\ sEnd < SLo(k, 0)) \/ CsMiss(k) \/ Mutant = "csmiss"
    /\ mDone' = mDone \cup AllOf(k.e)
    /\ mW' = mW \cup {k.e}
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, hr, mHc>>

\* ---- S ----
\* Decoding an M keydown, no later than D after it ended (a frame decoded later
\* is still data, but not answered).  Its head frame is answered by no rule
\* but "lingerdecode"'s; a lingering S answers no DISCONNECT of M's (the
\* linger ends on it).
SDecode(k) ==
    /\ k \in inflight /\ t >= k.e /\ t <= k.e + D + (IF Mutant = "late" THEN 1 ELSE 0)
    /\ k.last \/ (lg /\ Mutant = "lingerdecode")
    /\ ~(lg /\ k.dc)
    /\ anchor' = [e |-> k.e, eh |-> t, r |-> k.r, i |-> 0, dc |-> k.dc, one |-> k.one, sr |-> FALSE, lg |-> lg]
    /\ inflight' = inflight \ {k}
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, sOn, sEnd, sBeg, sSlot, sKind, pPend, mDone, hr, mW, mHc>>

SLose(k) ==
    /\ k \in inflight
    /\ inflight' = inflight \ {k}
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

SlotNow == anchor.i >= 0 /\ t = anchor.eh + Gt(anchor.dc) + anchor.i * P(anchor.r)
NextOf(a) == IF a.i + 1 > KofS(a) THEN NoAnchor ELSE [a EXCEPT !.i = @ + 1]
NextSlot == NextOf(anchor)
\* What S may key in this slot: anything in a response slot; in a later one,
\* with CLOSE, only more of a round it sent on this anchor (s_slot: sent_round).
Kinds == IF anchor.lg THEN {"disc"}
         ELSE IF ~CLOSE THEN {"round"}
         ELSE IF anchor.i = 0 /\ ~anchor.dc THEN {"round", "status", "pattern"}
         ELSE IF anchor.sr \/ anchor.dc \/ Mutant = "spentany" THEN {"round"} ELSE {}

\* In a slot S sends anything up to r long -- or nothing (no data, or a
\* continuation it does not need).
\* A lingering S keys its DISCONNECT, LD long, only where it fits.
SStart(r, kind) ==
    /\ ~sOn /\ SlotNow /\ ~(mOn /\ t = mEnd)
    /\ kind \in Kinds
    /\ IF anchor.lg
       THEN r = LD /\ (LD <= anchor.r \/ Mutant \in {"lingerdecode", "lingerfit"})
       ELSE r \in 1 .. anchor.r + (IF Mutant = "long" THEN 1 ELSE 0)
    /\ t + r <= H
    /\ sOn' = TRUE /\ sEnd' = t + r /\ sKind' = kind
    /\ sBeg' = IF EARLY THEN t ELSE -1
    /\ sSlot' = [e |-> anchor.e, i |-> anchor.i, dc |-> anchor.dc]
    /\ anchor' = NextOf([anchor EXCEPT !.sr = @ \/ (CLOSE /\ kind = "round")])
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, pPend, mDone, hr, mW, mHc>>

\* "blind": S keys after Tg + D + A of silence since its last keydown, as
\* today's callee repeats a handover or nudges a silent peer.
SBlind ==
    /\ Mutant = "blind" /\ ~sOn /\ ~(mOn /\ t = mEnd) /\ anchor.i < 0
    /\ t = sEnd + Tg + D + A /\ t + 1 <= H
    /\ sOn' = TRUE /\ sEnd' = t + 1 /\ sBeg' = IF EARLY THEN t ELSE -1
    /\ sSlot' = [e |-> 0, i |-> -1, dc |-> FALSE]
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sKind, anchor, pPend, mDone, hr, mW, mHc>>

\* "reuse": S keys again in the slot it just finished.
SReuse ==
    /\ Mutant = "reuse" /\ ~sOn /\ sSlot.i >= 0 /\ t = sEnd /\ t + 1 <= H
    /\ ~(mOn /\ t = mEnd)
    /\ sOn' = TRUE /\ sEnd' = t + 1 /\ sBeg' = IF EARLY THEN t ELSE -1
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

\* S leaves the session, off the air (LINGER): its DISCONNECT is out and
\* unanswered (ABORT's one, or its retries spent).  What it was anchored on
\* goes with the session.
SLeave ==
    /\ LINGER /\ ~lg /\ ~sOn
    /\ lg' = TRUE /\ anchor' = NoAnchor
    /\ UNCHANGED <<mHead, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, pPend, mDone, hr, mW, mHc>>

SSkip ==
    /\ SlotNow
    /\ anchor' = NextSlot
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, pPend, mDone, hr, mW, mHc>>

\* S's keydown ends; M may hear it (at the earliest: as it ends) and so
\* learn that slot is over.  The answer to a DISCONNECT is the FSM's: the
\* carousel closes nothing on it.  A pattern M may detect later, or not.
Named == [e |-> sSlot.e, i |-> sSlot.i]
\* #670, second rule (m_close_slot, CAR_LOG_WATCHED): a round of S's in slot i
\* of a keydown MWatch had freed proves the guess wrong: S answered it and is
\* continuing.  Slots 0 .. i are over, the ones after it open again.
Reopened == (mDone \ AllOf(sSlot.e)) \cup {[e |-> sSlot.e, i |-> j] : j \in 0 .. sSlot.i}
SStop ==
    /\ sOn /\ t = sEnd
    /\ sOn' = FALSE
    /\ \/ UNCHANGED <<mDone, pPend, hr, mW, mHc>>
       \/ /\ sSlot.i >= 0 /\ ~sSlot.dc /\ sKind = "round"
          /\ mDone' = IF sSlot.e \in mW /\ Mutant # "noreopen" THEN Reopened \cup Older(sSlot.e)
                      ELSE mDone \cup {Named} \cup Older(sSlot.e)
          /\ mW' = IF Mutant = "noreopen" THEN mW ELSE mW \ {sSlot.e}
          /\ mHc' = IF sSlot.e \in mW THEN mHc \cup {sSlot.e} ELSE mHc
          /\ hr' = TRUE /\ UNCHANGED pPend
       \/ /\ sSlot.i >= 0 /\ ~sSlot.dc /\ sKind = "status"
          /\ mDone' = mDone \cup AllOf(sSlot.e) \cup Older(sSlot.e) /\ UNCHANGED <<pPend, hr, mW, mHc>>
       \/ sKind = "pattern" /\ pPend' = t /\ UNCHANGED <<mDone, hr, mW, mHc>>
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sEnd, sBeg, sSlot, sKind, anchor>>

\* M's detector fires on S's pattern (car_on_pattern): ignored on the air or
\* out of time.
PatHear ==
    /\ pPend >= 0 /\ t >= pPend /\ pPend' = -1
    /\ IF ~mOn /\ InTime THEN TakePattern ELSE UNCHANGED mDone
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, hr, mW, mHc>>
PatMiss ==
    /\ pPend >= 0 /\ pPend' = -1
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, mDone, hr, mW, mHc>>
\* ...or on nothing at all
PatFalse ==
    /\ FALSEPAT /\ ~mOn /\ InTime /\ TakePattern
    /\ UNCHANGED <<mHead, lg, t, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, hr, mW, mHc>>

\* ---- time ----
\* Time moves on once everything due now has happened.
Tick ==
    /\ t < H
    /\ ~(mOn /\ t = mEnd) /\ ~(mOn /\ t = mHead) /\ ~(sOn /\ t = sEnd) /\ ~SlotNow
    /\ \A k \in inflight : t < k.e + D + (IF Mutant = "late" THEN 1 ELSE 0)
    /\ ~(Mutant = "blind" /\ ~sOn /\ anchor.i < 0 /\ t = sEnd + Tg + D + A)
    /\ ~(pPend >= 0 /\ t >= pPend + DP)
    /\ t' = t + 1
    /\ UNCHANGED <<mHead, lg, mOn, mEnd, mR, mDc, mQ, mOne, mLog, inflight, sOn, sEnd, sBeg, sSlot, sKind, anchor, pPend, mDone, hr, mW, mHc>>

\* The horizon: TLC stops here (a deadlock before it is a real one).
Done == t = H /\ UNCHANGED vars

Next ==
    \/ Done
    \/ \E L \in ML, R \in RL, dc \in (IF DISC THEN BOOLEAN ELSE {FALSE}),
          one \in (IF ONE THEN BOOLEAN ELSE {FALSE}) :
          \E h \in (IF LINGER THEN 0 .. L - 1 ELSE {0}) : MStart(L, R, dc, one, h)
    \/ \E L \in ML, R \in RL : MStartQuiet(L, R)
    \/ MStop \/ MHead \/ SStop \/ SSkip \/ SLeave \/ Tick
    \/ \E r \in RL \cup {SetMax(RL) + 1, LD}, kind \in {"round", "status", "pattern", "disc"} : SStart(r, kind)
    \/ SBlind \/ SReuse
    \/ PatHear \/ PatMiss \/ PatFalse
    \/ \E k \in mLog : MWatch(k) \/ MEarly(k)
    \/ \E k \in inflight : SDecode(k) \/ SLose(k)

Spec == Init /\ [][Next]_vars

\* ---- properties ----
NoOverlap == ~(mOn /\ sOn)
\* ...but for a quiet peer's DISCONNECT over a continuation slot (QUIET)
NoOverlapAnswer == ~(mOn /\ sOn) \/ (mQ /\ sSlot.i > 0)
\* ...nor over a continuation of S's in particular (Mut_freeafter: the
\* VE4KLM collision, not its shorter cousin at a response slot's end).
NoContOverlap == ~(mOn /\ sOn /\ sSlot.i > 0)
\* ...and never over a continuation of a keydown M has heard S continue on
\* after MWatch freed it (Mut_noreopen: VE4KLM <- K7EK, 2026-11-28 23:16Z).
NoKnownContOverlap == ~(mOn /\ sOn /\ sSlot.i > 0 /\ sSlot.e \in mHc)
TypeOK == /\ t \in 0 .. H /\ mOn \in BOOLEAN /\ mQ \in BOOLEAN /\ sOn \in BOOLEAN
          /\ anchor.i \in -1 .. K /\ lg \in BOOLEAN
\* M is never shut out: off the air, it has a time to key its shortest
\* keydown within one whole slot pattern from now (whatever S does).
W == SetMax({Tg, TgD}) + D + K * P(SetMax(RL)) + SetMax(RL) + 2 * G + SetMin(ML)
MNotShutOut == ~mOn => \E s \in t .. t + W : FreeFor(s, SetMin(ML))
=============================================================================
