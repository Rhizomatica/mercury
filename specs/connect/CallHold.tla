------------------------------ MODULE CallHold ------------------------------
(***************************************************************************)
(* The hold of a CALL to a station heard taking another caller            *)
(* (datalink_arq/arq_fsm.c call_held_for_rival, rival_hold_until;          *)
(* arq_protocol.c arq_protocol_rival_heard), on top of call_must_wait,     *)
(* with the callers that wait for the same callee K, in discrete time.     *)
(*                                                                         *)
(*   At t = 0 every caller decoded a third station's CALL to K: the proof  *)
(*   that holds them.  Each CONNECTs at a time of its own in 0 .. CW and   *)
(*   draws its spread d in 0 .. SPREAD.  Its first CALL is due at once and *)
(*   goes as every other one does (TIMER_RETRY): held until               *)
(*     min(ev + HOLD, start + MAX) + d,                                    *)
(*   ev its latest proof, then call_must_wait: a decoder of its on a frame *)
(*   (one that began SA or more ago), or, once it has waited, DW past that *)
(*   frame's end.  A CALL is LC long; the next is due IV after it ends; R  *)
(*   CALLs, then the call ends.  K answers nobody (a callee still busy):   *)
(*   the callers keep calling, the harder case.                            *)
(*                                                                         *)
(*   A caller decodes another's CALL to K (it did not key over it) within  *)
(*   DD < DW of its end, whatever its state: a third station's CALL to K,  *)
(*   whose run of CALLs is proof from its first, not its repeats (a new    *)
(*   run after HOLD of silence).  K's own exchanges, one every KI (0:      *)
(*   none), are proof when heard, each.  Other stations' frames, one every *)
(*   NI (0: none), LC long, are proof of nothing: they only hold a CALL    *)
(*   through call_must_wait.                                               *)
(*                                                                         *)
(* arq:call_max_s is 0 here: a positive one only ends a call sooner.       *)
(*                                                                         *)
(* Properties:                                                            *)
(*   NoOverlap  two callers whose draws are SA or more apart never key at  *)
(*              once (draws closer than a sync time are the spread's       *)
(*              residue: SA / SPREAD of pairs, about one in ten);          *)
(*   Bounded    a caller held by a callee that stays busy, with frames on  *)
(*              the channel, has keyed a CALL or ended its call by H.      *)
(*                                                                         *)
(* Mutants:                                                                *)
(*   "samerelease": no spread, the release is the proof's (#677 as       *)
(*                  opened): callers released by one exchange key at once; *)
(*   "anyframe":    any frame a decoder catches while held renews it, and  *)
(*                  no ceiling (#677 as opened);                           *)
(*   "noceiling":   the proof narrowed, but no ceiling: a callee taking    *)
(*                  caller after caller holds a call forever.              *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS Callers, HOLD, SPREAD, MAX, SA, LC, DD, DW, IV, R, CW, H,
          KI, NI, Mutant

ASSUME DD < DW /\ SA < LC

VARIABLES t,
          st,      \* "idle" (no CONNECT yet), "calling", "ended"
          start,   \* when it CONNECTed
          d,       \* its spread
          ev,      \* its latest proof
          first,   \* first[p][q]: the first of q's run of CALLs p decoded (-1)
          last,    \*  ... and the latest
          nxt,     \* when its next CALL is due (-1: after its keydown)
          waited,  \* call_must_wait has held this CALL
          k,       \* CALLs keyed
          tx,      \* its latest keydown [s, e]
          dec      \* dec[p][q]: when p decodes q's latest CALL (-1: none)

vars == <<t, st, start, d, ev, first, last, nxt, waited, k, tx, dec>>

Min(a, b) == IF a < b THEN a ELSE b
Max(a, b) == IF a > b THEN a ELSE b
Dist(a, b) == IF a > b THEN a - b ELSE b - a
On(x) == x.s <= t /\ t < x.e
Meet(x, y) == x.s < y.e /\ y.s < x.e

\* rival_hold_until
Until(p) == LET base == IF Mutant \in {"anyframe", "noceiling"} THEN ev[p] + HOLD
                        ELSE Min(ev[p] + HOLD, start[p] + MAX)
            IN base + (IF Mutant = "samerelease" THEN 0 ELSE d[p])

\* Another station's frame: one every NI from NI on, LC long.
NoiseOn    == NI > 0 /\ t >= NI /\ t % NI < LC
NoiseSeen  == NoiseOn /\ t % NI >= SA
NoiseAfter == NI > 0 /\ t >= NI + LC /\ t % NI >= LC /\ t % NI < LC + DW

\* call_must_wait: a decoder on a frame begun SA ago; once waited, DW past its end.
Others(p) == Callers \ {p}
Busy(p) == \/ NoiseSeen
           \/ \E q \in Others(p) : tx[q].s >= 0 /\ tx[q].s + SA <= t /\ t < tx[q].e
           \/ waited[p] /\ (NoiseAfter \/
                            \E q \in Others(p) : tx[q].s >= 0 /\ tx[q].e <= t /\ t < tx[q].e + DW)

Init == /\ t = 0 /\ st = [p \in Callers |-> "idle"]
        /\ start = [p \in Callers |-> 0] /\ d = [p \in Callers |-> 0]
        /\ ev = [p \in Callers |-> 0]
        /\ first = [p \in Callers |-> [q \in Callers |-> -1]]
        /\ last = [p \in Callers |-> [q \in Callers |-> -1]]
        /\ nxt = [p \in Callers |-> -1] /\ waited = [p \in Callers |-> FALSE]
        /\ k = [p \in Callers |-> 0] /\ tx = [p \in Callers |-> [s |-> -1, e |-> -1]]
        /\ dec = [p \in Callers |-> [q \in Callers |-> -1]]

Connect(p) == /\ st[p] = "idle" /\ t <= CW
              /\ \E x \in 0 .. SPREAD : d' = [d EXCEPT ![p] = x]
              /\ st' = [st EXCEPT ![p] = "calling"] /\ start' = [start EXCEPT ![p] = t]
              /\ nxt' = [nxt EXCEPT ![p] = t]
              /\ UNCHANGED <<t, ev, first, last, waited, k, tx, dec>>

Due(p) == st[p] = "calling" /\ nxt[p] = t

\* call_held_for_rival: the deadline goes to the hold's end.
Hold(p) == /\ Due(p) /\ k[p] < R /\ t < Until(p)
           /\ nxt' = [nxt EXCEPT ![p] = Until(p)]
           /\ UNCHANGED <<t, st, start, d, ev, first, last, waited, k, tx, dec>>

Wait(p) == /\ Due(p) /\ k[p] < R /\ t >= Until(p) /\ Busy(p)
           /\ nxt' = [nxt EXCEPT ![p] = t + 1] /\ waited' = [waited EXCEPT ![p] = TRUE]
           /\ UNCHANGED <<t, st, start, d, ev, first, last, k, tx, dec>>

Key(p) == /\ Due(p) /\ k[p] < R /\ t >= Until(p) /\ ~Busy(p)
          /\ k' = [k EXCEPT ![p] = k[p] + 1]
          /\ tx' = [tx EXCEPT ![p] = [s |-> t, e |-> t + LC]]
          /\ nxt' = [nxt EXCEPT ![p] = -1] /\ waited' = [waited EXCEPT ![p] = FALSE]
          /\ UNCHANGED <<t, st, start, d, ev, first, last, dec>>

GiveUp(p) == /\ Due(p) /\ k[p] = R
             /\ st' = [st EXCEPT ![p] = "ended"] /\ nxt' = [nxt EXCEPT ![p] = -1]
             /\ UNCHANGED <<t, start, d, ev, first, last, waited, k, tx, dec>>

\* A CALL ends: the next is due IV later; the others may decode it.
End(p) == /\ st[p] = "calling" /\ nxt[p] = -1 /\ tx[p].s >= 0 /\ tx[p].e = t
          /\ nxt' = [nxt EXCEPT ![p] = t + IV]
          /\ \E dd \in [Others(p) -> 0 .. DD] :
               dec' = [q \in Callers |-> IF q # p /\ ~Meet(tx[q], tx[p]) /\ dec[q][p] = -1
                                         THEN [dec[q] EXCEPT ![p] = t + dd[q]]
                                         ELSE dec[q]]
          /\ UNCHANGED <<t, st, start, d, ev, first, last, waited, k, tx>>

\* p decodes q's CALL to K: a third station's, proof from its run's first.
Decode(p, q) ==
    /\ dec[p][q] = t
    /\ LET newrun == first[p][q] < 0 \/ t >= last[p][q] + HOLD
           f      == IF newrun THEN t ELSE first[p][q]
       IN /\ first' = [first EXCEPT ![p][q] = f]
          /\ last' = [last EXCEPT ![p][q] = t]
          /\ ev' = [ev EXCEPT ![p] = Max(ev[p], IF Mutant = "anyframe" THEN t ELSE f)]
    /\ dec' = [dec EXCEPT ![p][q] = -1]
    /\ UNCHANGED <<t, st, start, d, nxt, waited, k, tx>>

Pending == \/ \E p \in Callers : Due(p)
           \/ \E p \in Callers : st[p] = "calling" /\ nxt[p] = -1 /\ tx[p].s >= 0 /\ tx[p].e = t
           \/ \E p, q \in Callers : dec[p][q] = t
           \/ \E p \in Callers : st[p] = "idle" /\ t = CW

\* Time passes.  At the new time: K's own exchange heard (proof, each one);
\* with "anyframe", a frame a decoder is on renews a hold it is in.
Tick == /\ ~Pending /\ t < H
        /\ t' = t + 1
        /\ ev' = [p \in Callers |->
                    IF KI > 0 /\ (t + 1) % KI = 0 THEN t + 1
                    ELSE IF Mutant = "anyframe" /\ st[p] = "calling" /\ t < Until(p) /\
                            (NoiseSeen \/ \E q \in Others(p) : tx[q].s >= 0 /\ tx[q].s + SA <= t /\ t < tx[q].e)
                         THEN t
                    ELSE ev[p]]
        /\ UNCHANGED <<st, start, d, first, last, nxt, waited, k, tx, dec>>

Done == t = H /\ ~Pending /\ UNCHANGED vars

Next == \/ \E p \in Callers : Connect(p) \/ Hold(p) \/ Wait(p) \/ Key(p) \/ GiveUp(p) \/ End(p)
        \/ \E p, q \in Callers : Decode(p, q)
        \/ Tick \/ Done
Spec == Init /\ [][Next]_vars

\* ---- properties ----
TypeOK == /\ t \in 0 .. H
          /\ \A p \in Callers : st[p] \in {"idle", "calling", "ended"} /\ k[p] \in 0 .. R

NoOverlap == \A p, q \in Callers :
               (p # q /\ st[p] # "idle" /\ st[q] # "idle" /\ Dist(d[p], d[q]) >= SA)
                 => ~(On(tx[p]) /\ On(tx[q]))

Bounded == t = H => \A p \in Callers : st[p] = "calling" => k[p] >= 1
=============================================================================
