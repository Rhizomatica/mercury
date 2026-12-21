---------------------------- MODULE CalleeNotices ----------------------------
(***************************************************************************)
(* What a callee tells its host about an incoming call -- PENDING,         *)
(* CANCELPENDING, CONNECTED -- as datalink_arq/arq_fsm.c and arq.c say it: *)
(* fsm_listening's RX_CALL (cb_notify_pending), fsm_accepting's ACCEPT-   *)
(* retry exhaustion, the ACCEPT fallback and its hold of the host         *)
(* (ARQ_TD_HOLDING, ARQ_ACCEPT_FALLBACK_HOLD_MS, release_fallback_hold),  *)
(* car_connect_callee, pending_hold and arrival_hold.                     *)
(*                                                                         *)
(* The callee's states:                                                    *)
(*   "idle"       LISTENING, no fallback                                   *)
(*   "accepting"  ACCEPTING: answering a CALL it decoded                   *)
(*   "fallback"   LISTENING after the ACCEPT retries ran out, still seeded *)
(*                for the caller (accept_fallback): a frame of its         *)
(*                completes the session                                    *)
(*   "connected"  CONNECTED                                                *)
(*   "off"        the host took the radio: LISTEN OFF, or its CONNECT      *)
(*                                                                         *)
(* held is the code's hold (teardown = ARQ_TD_HOLDING); inHold is time:    *)
(* within ARQ_ACCEPT_FALLBACK_HOLD_MS of our last ACCEPT, when a caller    *)
(* that took it may still come.  aPend is arrival_hold's own PENDING: a    *)
(* decoder locked on a frame while LISTENING, before it decodes (#527).   *)
(*                                                                         *)
(* The host's view is hp: a PENDING not yet ended by a CANCELPENDING or a *)
(* CONNECTED.  PENDING may repeat (pending_hold, every 20 s).  CONNECTED   *)
(* may come with no PENDING before it: a late connect after the hold, from *)
(* a frame no decoder locked on first (the 500 Hz MFSK is not watched).   *)
(*                                                                         *)
(* Time is abstract: the hold's end and the fallback's end are actions,   *)
(* the hold's always first.  The caller is not modelled: its frame, its   *)
(* DISCONNECT and a new CALL may come at any time they could.             *)
(*                                                                         *)
(* Properties (invariants):                                                *)
(*   NoStrayCancel -- no CANCELPENDING without a PENDING open: one end per *)
(*                    PENDING.                                             *)
(*   Settled       -- the host is held exactly while the callee answers   *)
(*                    (ACCEPTING), holds the fallback, or an arrival lock  *)
(*                    lasts.  No path leaves a PENDING open behind it.    *)
(*   LateHeld      -- in the fallback, within the hold's time, the host   *)
(*                    is held: a late connect finds it on the channel.    *)
(*   HeldInTime    -- the code holds only in the fallback, within its time.*)
(*                                                                         *)
(* Early: arq:short_connect, an ACCEPT on a short connect frame, whose end  *)
(* tells the host CONNECTED (accept_connects_early).  early is the code's  *)
(* host_connected_early; hc is the host's view, a CONNECTED with no        *)
(* DISCONNECTED after it, and twice a notice that repeats it.              *)
(*   HostKnows     -- the host thinks it is connected exactly while a      *)
(*                    session is up or it was told early and the call is   *)
(*                    still on.  No path leaves it connected to nobody.   *)
(*   OneEach       -- no CONNECTED to a host that has one, and no          *)
(*                    DISCONNECTED to a host that has none.                *)
(*                                                                         *)
(* Mutant:                                                                 *)
(*   "earlypend" pending_hold repeats PENDING to a host told early.       *)
(*   "earlysilent" the hold's end tells such a host CANCELPENDING, not    *)
(*             DISCONNECTED.                                               *)
(*   "early"   CANCELPENDING as the retries run out (before #657).        *)
(*   "noguard" arrival_hold runs during the hold (#657 before 77bcbd4c):  *)
(*             a caller's poll that locks and does not decode ends in a   *)
(*             CANCELPENDING mid-hold.                                    *)
(*   "silent"  the host's DISCONNECT leaves a held fallback without its   *)
(*             CANCELPENDING.                                              *)
(***************************************************************************)
EXTENDS TLC

CONSTANTS Mutant, Early

VARIABLES st, held, inHold, aPend, hp, stray, early, hc, twice

vars == <<st, held, inHold, aPend, hp, stray, early, hc, twice>>

States == {"idle", "accepting", "fallback", "connected", "off"}
Listening == {"idle", "fallback"}

TypeOK ==
    /\ st \in States
    /\ held \in BOOLEAN
    /\ inHold \in BOOLEAN
    /\ aPend \in BOOLEAN
    /\ hp \in BOOLEAN
    /\ stray \in BOOLEAN
    /\ early \in BOOLEAN
    /\ hc \in BOOLEAN
    /\ twice \in BOOLEAN

Init ==
    /\ st = "idle"
    /\ held = FALSE
    /\ inHold = FALSE
    /\ aPend = FALSE
    /\ hp = FALSE
    /\ stray = FALSE
    /\ early = FALSE
    /\ hc = FALSE
    /\ twice = FALSE

(* The host notices. *)
Pending   == hp' = TRUE  /\ UNCHANGED <<stray, hc, twice>>
Cancel    == hp' = FALSE /\ stray' = (stray \/ ~hp) /\ UNCHANGED <<hc, twice>>
Connected == hp' = FALSE /\ hc' = TRUE /\ twice' = (twice \/ hc) /\ UNCHANGED stray
Disconnected == hp' = FALSE /\ hc' = FALSE /\ twice' = (twice \/ ~hc) /\ UNCHANGED stray
(* DISCONNECTED, then the PENDING of the call that takes its place. *)
DiscPending == hp' = TRUE /\ hc' = FALSE /\ twice' = (twice \/ ~hc) /\ UNCHANGED stray
Quiet     == UNCHANGED <<hp, stray, hc, twice>>
(* The host's own LISTEN OFF or CONNECT: it has let the call go itself, so *)
(* an arrival hold ends with nothing said (arrival_hold, "!idle").        *)
HostLets  == hp' = FALSE /\ hc' = FALSE /\ UNCHANGED <<stray, twice>>

(* arrival_hold runs while LISTENING, not keyed, not holding the fallback. *)
ArrivalOn == st \in Listening /\ (~held \/ Mutant = "noguard")

(* -------------------------------------------------------------------- *)

(* fsm_listening RX_CALL: a CALL for us decodes, in LISTENING or the      *)
(* fallback (then handed over): ACCEPTING, cb_notify_pending.  An arrival *)
(* hold in progress is the session's now (arrival_hold resets).  To a host *)
(* told early, a repeat of the same call says nothing, and another call   *)
(* ends that one first.                                                    *)
CallDecoded ==
    /\ st \in Listening
    /\ st' = "accepting"
    /\ held' = FALSE /\ inHold' = FALSE /\ aPend' = FALSE
    /\ \/ ~early /\ Pending /\ UNCHANGED early
       \/ early /\ Quiet /\ UNCHANGED early
       \/ early /\ DiscPending /\ early' = FALSE

(* fsm_accepting RX_CALL, the caller in another session (its redial). *)
Redial ==
    /\ st = "accepting"
    /\ early
    /\ DiscPending
    /\ early' = FALSE
    /\ UNCHANGED <<st, held, inHold, aPend>>

(* fsm_accepting TX_COMPLETE: the ACCEPT on a short connect frame is out. *)
AcceptOut ==
    /\ Early
    /\ st = "accepting"
    /\ ~early
    /\ early' = TRUE
    /\ Connected
    /\ UNCHANGED <<st, held, inHold, aPend>>

(* pending_hold: PENDING again while the call is answered or held. *)
HoldRepeats ==
    /\ st = "accepting" \/ held
    /\ ~early \/ Mutant = "earlypend"
    /\ Pending
    /\ UNCHANGED <<st, held, inHold, aPend, early>>

(* arrival_hold: a decoder locks on a frame -- PENDING. *)
LockStart ==
    /\ ArrivalOn
    /\ ~aPend
    /\ aPend' = TRUE
    /\ Pending
    /\ UNCHANGED <<st, held, inHold, early>>

(* arrival_hold: the lock is gone and no CALL for us came of it (another *)
(* station's frame, noise, a caller's poll that did not decode).          *)
LockGone ==
    /\ ArrivalOn
    /\ aPend
    /\ aPend' = FALSE
    /\ Cancel
    /\ UNCHANGED <<st, held, inHold, early>>

(* fsm_accepting TIMER_RETRY, retries spent.  keyed: an ACCEPT went out   *)
(* (the seed is set): the fallback.  soon: within the hold's time of it.  *)
(* Told early (an ACCEPT did go out), past the hold: DISCONNECTED, no      *)
(* fallback.                                                               *)
RetriesOut ==
    /\ st = "accepting"
    /\ \E keyed \in BOOLEAN, soon \in BOOLEAN :
         LET hold == keyed /\ soon /\ Mutant # "early" IN
         /\ early => keyed
         /\ st' = IF keyed /\ (hold \/ ~early) THEN "fallback" ELSE "idle"
         /\ inHold' = (keyed /\ soon)
         /\ held' = hold
         /\ aPend' = FALSE
         /\ early' = (early /\ hold)
         /\ IF hold THEN Quiet ELSE IF early THEN Disconnected ELSE Cancel

(* fsm_listening TIMER_RETRY at ARQ_ACCEPT_FALLBACK_HOLD_MS after our    *)
(* last ACCEPT: release_fallback_hold, which ends the fallback too for a  *)
(* host told early.                                                        *)
HoldEnds ==
    /\ st = "fallback"
    /\ inHold
    /\ inHold' = FALSE
    /\ held' = FALSE
    /\ early' = FALSE
    /\ st' = IF early THEN "idle" ELSE "fallback"
    /\ IF early /\ Mutant # "earlysilent" THEN Disconnected
       ELSE IF held THEN Cancel ELSE Quiet
    /\ UNCHANGED aPend

(* fsm_listening TIMER_RETRY at ARQ_CAR_PEER_LOST_MS: end_accept_fallback. *)
FallbackEnds ==
    /\ st = "fallback"
    /\ ~inHold
    /\ st' = "idle"
    /\ held' = FALSE
    /\ Quiet
    /\ UNCHANGED <<inHold, aPend, early>>

(* car_connect_callee: the caller's first frame, in ACCEPTING or the     *)
(* fallback.  CONNECTED, unless the host has it.                          *)
CallerFrame ==
    /\ st \in {"accepting", "fallback"}
    /\ st' = "connected"
    /\ held' = FALSE /\ inHold' = FALSE /\ aPend' = FALSE
    /\ early' = FALSE
    /\ IF early THEN Quiet ELSE Connected

(* The caller's DISCONNECT for this call (fsm_accepting / fsm_listening  *)
(* RX_DISCONNECT), or the host's DISCONNECT or ABORT (APP_DISCONNECT).   *)
EndsCall(silent) ==
    /\ st \in {"accepting", "fallback"}
    /\ st' = "idle"
    /\ held' = FALSE /\ inHold' = FALSE
    /\ early' = FALSE
    /\ IF early THEN Disconnected
       ELSE IF st = "accepting" \/ (held /\ ~silent) THEN Cancel ELSE Quiet
    /\ UNCHANGED aPend

CallerDisc == EndsCall(FALSE)
HostDisc   == EndsCall(Mutant = "silent")

(* LISTEN OFF (APP_STOP_LISTEN) or a host CONNECT (APP_CONNECT).  A host  *)
(* told early hears DISCONNECTED at the first, and nothing at the second:  *)
(* it would read as the new call failing.                                  *)
HostTakes ==
    /\ st \in {"idle", "accepting", "fallback"}
    /\ st' = "off"
    /\ held' = FALSE /\ inHold' = FALSE /\ aPend' = FALSE
    /\ early' = FALSE
    /\ IF early THEN Disconnected \/ HostLets
       ELSE IF st = "accepting" \/ held THEN Cancel ELSE HostLets

ListenOn ==
    /\ st = "off"
    /\ st' = "idle"
    /\ Quiet
    /\ UNCHANGED <<held, inHold, aPend, early>>

SessionEnds ==
    /\ st = "connected"
    /\ st' = "idle"
    /\ Disconnected
    /\ UNCHANGED <<held, inHold, aPend, early>>

Next ==
    \/ CallDecoded \/ LockStart \/ LockGone \/ RetriesOut \/ HoldEnds
    \/ FallbackEnds \/ CallerFrame \/ CallerDisc \/ HostDisc \/ HostTakes
    \/ ListenOn \/ SessionEnds \/ Redial \/ AcceptOut \/ HoldRepeats

Spec == Init /\ [][Next]_vars

(* -------------------------------------------------------------------- *)

NoStrayCancel == ~stray

Settled == hp = (((st = "accepting" \/ held) /\ ~early) \/ aPend)

LateHeld == (st = "fallback" /\ inHold) => (hp \/ hc)

HeldInTime == held => (st = "fallback" /\ inHold)

HostKnows == hc = (early \/ st = "connected")

OneEach == ~twice

=============================================================================
