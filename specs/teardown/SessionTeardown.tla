---------------------------- MODULE SessionTeardown ----------------------------
(***************************************************************************)
(* How a carousel session ends, as datalink_arq/arq_fsm.c runs it          *)
(* (car_begin_disconnect, fsm_disconnecting, the RX_DISCONNECT and RX_CALL *)
(* cases, the carousel watchdogs).                                        *)
(*                                                                         *)
(*   M, the caller, keys its DISCONNECT when its application asks, and   *)
(*   again up to R times while nothing answers; then it gives up.  It    *)
(*   keeps polling while connected, and each poll gives S a slot.  With   *)
(*   its last word not yet confirmed, M holds the DISCONNECT while its    *)
(*   drain delivers it (ARQ_TD_DRAINING; how, specs/carousel DirDone),   *)
(*   up to a deadline or the peer's silence.  The host, told DISCONNECTED *)
(*   only when the session ends, may still ask again meanwhile -- a second *)
(*   DISCONNECT, or a CONNECT -- and either ends the drain at once.       *)
(*   Once S has said M_END, M remembers it; if S then falls silent as    *)
(*   long as S's own drain would last, M ends with one DISCONNECT.       *)
(*   S, the callee, keys nothing of its own: its DISCONNECT goes in its   *)
(*   next slot, and in every slot after it while it is ending; with M    *)
(*   silent ARQ_CAR_PEER_QUIET_MS it gives up, its DISCONNECT keyed once  *)
(*   out of turn first if no slot carried it (#745).  While it waits      *)
(*   for its data to drain, its answers in its slots say its application *)
(*   has hung up (M_END, poll type 3); M, connected, hearing one of its   *)
(*   session and holding all S has, ends the session as if its own       *)
(*   application had asked.  S may hang up with a last word not yet with  *)
(*   M; it reaches M while both are in the session.  M's last word (B2F's *)
(*   FQ) reaches S, which owes an answer acknowledging it; S hanging up   *)
(*   owing it answers first, saying so (M_END), not with its DISCONNECT. *)
(*   Likewise S's last word reaches M, which owes it an ack; M hanging up *)
(*   owing it acks first (an ack saying M_END, which opens no slot), and  *)
(*   only then keys its DISCONNECT (#585).                                *)
(*   Either end, hearing the peer's DISCONNECT: connected, it replies one *)
(*   guard later and ends; ending, it ends -- replying first if its own   *)
(*   had not gone out yet (the crossed case).  Hearing its peer CALL     *)
(*   again while ending, it ends and takes the CALL; a callee whose      *)
(*   DISCONNECT is out takes a CALL from any callsign (a station calls    *)
(*   with another MYCALL per application).  Silence ends a connected      *)
(*   session (ARQ_CAR_PEER_LOST_MS), the peer told once, as at ABORT.     *)
(*   ABORT (the host's, with ABORT = TRUE): the peer is told once.  M     *)
(*   sends one DISCONNECT, no retries, also when one is already out; S's  *)
(*   goes in its next slot, or out of turn before its host's scan takes  *)
(*   the radio (SAbortKey), and S ends once it is out.                    *)
(*   With LINGER, a callee whose DISCONNECT went unanswered (ABORT's one,  *)
(*   or its retries spent; not the watchdog's, nor a quiet caller's) does  *)
(*   not go idle but lingers (arq_fsm.c, ARQ_TD_LINGER): its host told,   *)
(*   it keeps the session's seed, and answers each poll of that session   *)
(*   it hears with its DISCONNECT again -- in that poll's response slot,  *)
(*   whose timing is specs/turns' (LINGER).  The peer's ACK pattern, its  *)
(*   DISCONNECT, a CALL, or the linger's timer ends it.                   *)
(*   A DISCONNECT is taken on its session id (7 bits on the air, 6 of     *)
(*   them random, or none for a compression offer, #506) alone:           *)
(*   its CRC is plain.  Every other in-session frame is seeded with the   *)
(*   session's nonce, so only its own session decodes it.                 *)
(*                                                                         *)
(* Time is abstract: a timer fires only once nothing more is coming        *)
(* (the timers are far longer than an exchange) -- or, on a lossy channel,*)
(* whenever the queue to it is empty.  The channel delivers in order and  *)
(* may lose any frame.  The caller may call again (a deferred CONNECT)    *)
(* once it has ended, up to NS sessions.                                   *)
(*                                                                         *)
(* Properties:                                                             *)
(*   NoKill  -- no end leaves a session on another session's frame.       *)
(*   NoRevive -- no end is ever back in a session it has left (a linger   *)
(*              answers its session's polls, but never resumes it).      *)
(*   Clean   -- on a lossless channel no end ever times out: every        *)
(*              teardown is answered.                                     *)
(*   Mutual  -- once one end has finished a session, eventually neither   *)
(*              is in it.                                                  *)
(*   Answered -- a callee that is idle, or ending with its DISCONNECT out *)
(*              (waiting only for the answer), never drops a CALL for it.  *)
(*   NoUnasked -- M ends a session on an M_END only of that session.      *)
(*   NoLostWord -- M never ends on an M_END while S holds a last word M   *)
(*              has not got (the application wrote it, then hung up).     *)
(*              Not M ending on S's silence after one: that word is lost  *)
(*              to the channel, as at the watchdog (ghost wordgone).      *)
(*   NoCut   -- M ends a session on silence only once S's application    *)
(*              has hung up in it (N3JXB -> KG9NI-1, 2026-11-05).        *)
(*   NoInherited -- S holds a DISCONNECT back only for the session whose  *)
(*              application hung up: no teardown step outlives its        *)
(*              session (sess_enter resets arq_session_t.teardown).       *)
(*   SConfirmed -- on a lossless channel S, hung up on by M, never leaves *)
(*              with its last word unacknowledged (car_owes_ack on the   *)
(*              caller, #585).  Not when S's own application hung up    *)
(*              (its drain, above), nor when a host had it dropped.      *)
(*   Confirmed -- on a lossless channel M never leaves a session with its *)
(*              last word unacknowledged (car_owes_ack, 2026-11-05).      *)
(*              Not when the host had it dropped (a second DISCONNECT,  *)
(*              a redial while M drains).                                 *)
(*   Released -- once the host has asked again, M no longer holds its    *)
(*              DISCONNECT (N3JXB, 1.9.22, 2026-11-04).                   *)
(*   ToldOnce -- each end's host hears DISCONNECTED at most once per      *)
(*              session (#493; ABORT's answer and the end's, VE4KLM 5 Nov). *)
(*   ToldAtEnd -- ...and only once that end has left the session, never   *)
(*              while its drain or DISCONNECT exchange goes on -- except   *)
(*              after an ABORT, which is answered at once.                 *)
(*                                                                         *)
(* The host's notice (arq.c): a host DISCONNECT is answered at once only  *)
(* when the FSM owes no notice (arq_fsm_notice_owed: no session, and no   *)
(* reply to the peer's DISCONNECT still to go); otherwise the FSM's end   *)
(* says it.  ABORT is answered at once, and its session's end then says   *)
(* nothing (g_host_told).  A host DISCONNECT answered at once is still    *)
(* queued for the FSM, and a CALL may come first: the notice is the       *)
(* no-session one (before PENDING), and the session that CALL opens ends  *)
(* on that DISCONNECT with its own.                                       *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS NS,      \* sessions the caller may place
          SIDS,    \* session ids on the air
          R,       \* DISCONNECT retries (ARQ_DISCONNECT_RETRY_SLOTS)
          QMAX,    \* frames queued each way (bounds TLC)
          LOSS,    \* the channel may lose frames
          FOREIGN, \* another station's DISCONNECT may be heard
          FPAT,    \* ...or another station's pattern
          FEND,    \* ...or another station's M_END
          ABORT,   \* the hosts may send ABORT (#514: MAbort, SAbort), answered
                   \*   with DISCONNECTED at once (#493)
          CALLS,   \* the callsigns the caller may call with (MYCALL per application)
          HOST,    \* what else the hosts may do: a subset of {"race"} (a host
                   \*   DISCONNECT answered at once, then a CALL first)
          LINGER,  \* the callee lingers after an unanswered DISCONNECT (#679)
          Mutant   \* "none", or one rule broken:
                   \*   "crossedsilent": ending, the peer's DISCONNECT before mine
                   \*                    went out ends me without a reply
                   \*   "samecall":      ending, only a CALL from the callsign of the
                   \*                    session being torn down ends it (before
                   \*                    the on-air NNCP-after-UUCP failure)
                   \*   "anypattern":    a pattern ends an end whatever its state,
                   \*                    not only one whose DISCONNECT is out
                   \*   "ignorepattern": an end waiting for the answer to its
                   \*                    DISCONNECT does not take the pattern
                   \*   "unkeyed":       a pattern is taken whatever session keyed it
                   \*   "unkeyedend":    an M_END is taken whatever session sent it
                   \*   "endheld":       an M_END is taken while S holds a word M
                   \*                    has not got (status_seen, 2026-10-18)
                   \*   "staleteardown": a CALL taken keeps the DISCONNECT the
                   \*                    last session held back to drain (the
                   \*                    flag that outlived it, 2026-10-19)
                   \*   "skipreply":     an end owing the reply to its peer's
                   \*                    DISCONNECT goes idle without keying it
                   \*                    (another transmission's TX_COMPLETE)
                   \*   "ackless":       S's application hangs up owing the ack
                   \*                    of M's last word, and S's DISCONNECT
                   \*                    takes that ack's slot (before
                   \*                    car_owes_ack, KG9NI-K7EK 2026-11-04)
                   \*   "mackless":      M's application hangs up owing the ack
                   \*                    of S's last word, and M's DISCONNECT
                   \*                    goes at once (before car_owes_ack
                   \*                    covered the caller, #585)
                   \*   "rearm":         a second DISCONNECT while M drains
                   \*                    re-arms the drain (N3JXB, 2026-11-04)
                   \*   "redialwait":    a CONNECT while M drains waits behind
                   \*                    it, the old session keying on
                   \*   "endsilence":    M ends on silence without having heard
                   \*                    an M_END (MEndSilent unguarded)
                   \*   "toldearly":     M's host is told when it hangs up, the
                   \*                    session still up (1.9.22, before #493)
                   \*   "aborttwice":    the end of an ABORTed session tells the
                   \*                    host again (1.9.22, VE4KLM 5 Nov)
                   \*   "activeonly":    a host DISCONNECT is answered at once
                   \*                    whenever no session is active, though
                   \*                    the reply to the peer's DISCONNECT and
                   \*                    its notice are still to go
                   \*   "abortnow":      M's ABORT with its DISCONNECT out ends
                   \*                    it at once, the answer not awaited
                   \*                    (#514 as first written)
                   \*   "abortsilent":   S's ABORT ends it without keying its
                   \*                    DISCONNECT (#218 undone)
                   \*   "holdlate":      the ABORT hold's CANCELPENDING goes
                   \*                    after the event loop's pass, not as
                   \*                    the session ends (#560 as opened)
                   \*   "lingerconnect": a lingering callee hearing a poll of
                   \*                    its session takes the session back up
                   \*                    (connects on the frame, as the ACCEPT
                   \*                    fallback does)
                   \*   "quietheard":    the callee's quiet exit (SQuietKey,
                   \*                    SGiveUp) taken while its caller is
                   \*                    still heard, not only once silent
                   \*   "quietunkeyed":  the callee's quiet exit with its
                   \*                    DISCONNECT not out ends it without
                   \*                    keying it (before #745 the end wait's
                   \*                    give-up did so, at 180 s)

E == {"M", "S"}
Other(e) == IF e = "M" THEN "S" ELSE "M"

VARIABLES
    st,      \* [E -> {"idle", "calling", "conn", "ending", "reply", "linger"}]
             \*   "reply": ended, its reply to the peer's DISCONNECT still to key
             \*   "linger": S ended, its DISCONNECT unanswered (LINGER): gen and
             \*   sid are still the session's
    gen,     \* [E -> 0..NS]: the session it is (or last was) in -- the nonce
    sid,     \* [E -> SIDS \cup {0}]: that session's id on the air
    sent,    \* [E -> BOOLEAN]: its DISCONNECT went out (arq_td_sent: ARQ_TD_SENT,
             \* or ARQ_TD_LOST_SENT for the watchdog's)
    tries,   \* M's DISCONNECT retries left
    slot,    \* S holds a slot (heard an M poll since its last keydown)
    q,       \* [E -> Seq(frame)]: frames on their way to e
    placed,  \* sessions placed so far
    mcall,   \* the callsign M calls with this session; S keeps its caller's in scall
    scall,
    how,     \* ghost: {[e, g, why]} -- how each end left each session
    dropped, \* ghost: S dropped a CALL for it while idle or ending
    wish,    \* S: the session whose application has hung up, its DISCONNECT
             \*   waiting for the drain (ARQ_TD_DRAINING); 0 none
    unasked, \* ghost: M began ending on another session's M_END
    word,    \* S's last word: "none", "held" (written before the hang-up, not
             \*   yet with M) or "got" (M has it)
    lostword, \* ghost: M began ending on an M_END while S held its word
    mw,      \* M's last word this session: "none"; "owed" (S has it, its ack
             \*   not yet keyed: car_owes_ack); "acked" (S's ack is out);
             \*   "conf" (M heard it)
    sw,      \* S's last word this session, read by M's application: "none";
             \*   "owed" (M has it, its ack not yet keyed: car_owes_ack on the
             \*   caller); "acked" (M's ack is out); "conf" (S heard it)
    mdrain,  \* M, connected: its application hung up and the DISCONNECT is held
             \*   to deliver M's last word (ARQ_TD_DRAINING)
    asked,   \* ghost: the host asked again (DISCONNECT, CONNECT) while M held
             \*   its DISCONNECT, and M held it on
    forced,  \* ghost: the host had M drop what its drain had not delivered
    mend,    \* M heard an M_END of this session, acted on or not
             \*   (car_peer_ending: end_req = CAR_END_WISH on M)
    cut,     \* ghost: M ended a session on silence while S, in it, had not
             \*   hung up
    wordgone, \* ghost: M ended on silence after the M_END with S's last word
             \*   not yet got (lost to the channel, as at the watchdog)
    told,    \* [E -> [1..NS -> 0..2]]: DISCONNECTED notices e's host has had
             \*   for each session (2 stands for "more than 1"); one with no
             \*   session up is no session's, and not counted
    htold,   \* [E -> 0..NS]: the session whose notice e's host had at its
             \*   ABORT (arq.c g_host_told); 0 none
    hq,      \* [E -> BOOLEAN]: e's host DISCONNECT, answered at once, still
             \*   queued for the FSM
    raced,   \* ghost: such a DISCONNECT found its end in a session
    sab,     \* S's one DISCONNECT ends it once out (abort_teardown,
             \*   tx_retries_left = 0 on the callee): "abort", its host's ABORT;
             \*   "lost", the watchdog or a quiet caller (ARQ_TD_LOST); "no"
    held     \* [E -> 0..NS]: the session whose ABORT hold is on, PENDING said
             \*   after the ABORT's DISCONNECTED and no CANCELPENDING yet
             \*   (arq.c abort_hold); 0 none

\* The air side's variables; the actions on them (Air) leave the host's
\* notice to FSMNotice, and their fairness is stated over these.
avars == <<st, gen, sid, sent, tries, slot, q, placed, mcall, scall, how, dropped, wish, unasked, word, lostword, mw, sw,
          mdrain, asked, forced, mend, cut, wordgone, sab>>
HostVars == <<htold, hq, raced>>
vars == <<avars, told, HostVars, held>>

Frame(k, s, g) == [k |-> k, sid |-> s, g |-> g, c |-> mcall]
\* The reply to a DISCONNECT is an ACK pattern (send_disconnect_reply): no
\* session id, but keyed by the session's seed, which the replying end keeps
\* until the reply is out (car_stop).  g is that session (0: another
\* station's).
Pattern(g) == [k |-> "pat", sid |-> 0, g |-> g, c |-> mcall]
CallFrame(s, g, c) == [k |-> "call", sid |-> s, g |-> g, c |-> c]
Send(e, f) == Len(q[e]) < QMAX /\ q' = [q EXCEPT ![e] = Append(@, f)]     \* (TLC's bound: waits for room)
Pop(e) == q' = [q EXCEPT ![e] = Tail(@)]
End(e, why) == how' = how \cup {[e |-> e, g |-> gen[e], why |-> why]}

Init == /\ st = [e \in E |-> "idle"] /\ gen = [e \in E |-> 0] /\ sid = [e \in E |-> 0]
        /\ sent = [e \in E |-> FALSE] /\ tries = 0 /\ slot = FALSE
        /\ q = [e \in E |-> <<>>] /\ placed = 0 /\ how = {}
        /\ mcall = (CHOOSE c \in CALLS : TRUE) /\ scall = mcall /\ dropped = FALSE
        /\ wish = 0 /\ unasked = FALSE /\ word = "none" /\ lostword = FALSE /\ mw = "none" /\ sw = "none"
        /\ mdrain = FALSE /\ asked = FALSE /\ forced = FALSE
        /\ mend = FALSE /\ cut = FALSE /\ wordgone = FALSE /\ sab = "no"
        /\ told = [e \in E |-> [g \in 1 .. NS |-> 0]] /\ htold = [e \in E |-> 0]
        /\ hq = [e \in E |-> FALSE] /\ raced = FALSE /\ held = [e \in E |-> 0]

\* Something more will come to e from its peer, or is already on its way:
\* a peer in the same session talks while connected (M polls at least every
\* ~90 s, S answers), M keys its DISCONNECT, S keys its own in its slot.
Coming(e) == LET o == Other(e) IN
             \/ q[e] # <<>>
             \/ st[o] = "reply"
             \/ st[o] = "linger" /\ gen[o] = gen[e] /\ st[e] = "conn"   \* answers a poll
             \/ /\ gen[o] = gen[e]
                /\ \/ st[o] = "conn"
                   \/ st[o] = "ending" /\ o = "M" /\ ~sent["M"]
                   \/ st[o] = "ending" /\ o = "S" /\ (slot \/ st["M"] = "conn")
\* e's timer may fire: nothing more is coming; on a lossy channel, whenever
\* nothing is queued to it (what was lost is not coming).
TimerOK(e) == IF LOSS THEN q[e] = <<>> ELSE ~Coming(e) /\ q[Other(e)] = <<>>

\* ---- the caller ----
Call == /\ st["M"] = "idle" /\ placed < NS
        /\ \E s \in SIDS, c \in CALLS :
             /\ placed' = placed + 1 /\ mcall' = c
             /\ st' = [st EXCEPT !["M"] = "calling"] /\ gen' = [gen EXCEPT !["M"] = placed + 1]
             /\ sid' = [sid EXCEPT !["M"] = s] /\ sent' = [sent EXCEPT !["M"] = FALSE]
             /\ Send("S", CallFrame(s, placed + 1, c))
        /\ mw' = "none" /\ sw' = "none" /\ mdrain' = FALSE /\ asked' = FALSE /\ forced' = FALSE /\ mend' = FALSE
        /\ UNCHANGED <<cut, wordgone, sab>>
        /\ UNCHANGED <<tries, slot, scall, how, dropped, wish, unasked, word, lostword>>
CallFails == /\ st["M"] = "calling" /\ TimerOK("M")
             /\ st' = [st EXCEPT !["M"] = "idle"] /\ End("M", "nocall")
             /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
Poll == /\ st["M"] = "conn"
        /\ Send("S", Frame("poll", sid["M"], gen["M"]))
        /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* The application hangs up with nothing of M's left to deliver, and no ack
\* owed for S's last word: the DISCONNECT goes now.  Mutant "mackless": the
\* owed ack is not waited for (before car_owes_ack covered the caller, #585).
MAppDisc == /\ st["M"] = "conn" /\ ~mdrain /\ mw \notin {"owed", "acked"}
            /\ (sw # "owed" \/ Mutant = "mackless")
            /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
            /\ tries' = R
            /\ UNCHANGED <<gen, sid, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* ...with its last word not yet confirmed, or owing the ack of S's: the
\* DISCONNECT is held while the drain delivers it, or the ack goes
\* (fsm_connected_carousel, ARQ_TD_DRAINING).  The host hears DISCONNECTED
\* when the session ends, as VARA's (arq.c).
MHold == /\ st["M"] = "conn" /\ ~mdrain
         /\ (mw \in {"owed", "acked"} \/ (sw = "owed" /\ Mutant # "mackless"))
         /\ mdrain' = TRUE
         /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, asked, forced, mend, cut, wordgone, sab>>
\* The drain delivers it, and the ack M owed is out: the DISCONNECT goes.
MDrained == /\ st["M"] = "conn" /\ mdrain /\ mw \notin {"owed", "acked"} /\ sw # "owed"
            /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
            /\ tries' = R /\ mdrain' = FALSE
            /\ UNCHANGED <<gen, sid, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, asked, forced, mend, cut, wordgone, sab>>
\* Its deadline passes, or the peer has been silent ARQ_CAR_PEER_QUIET_MS: the
\* DISCONNECT goes whatever is undelivered (a timer: only once nothing more
\* is coming).
MDrainEnd == /\ st["M"] = "conn" /\ mdrain /\ TimerOK("M")
             /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
             /\ tries' = R /\ mdrain' = FALSE
             /\ UNCHANGED <<gen, sid, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, asked, forced, mend, cut, wordgone, sab>>
\* The host asks again while the drain holds (it need not wait for
\* DISCONNECTED, and before 2026-11-07 it had it already): a second
\* DISCONNECT, or a CONNECT (the redial, placed once M is idle: Call).  Each
\* ends the drain at once and drops what it has not delivered, as ABORT
\* does.  Before (N3JXB, 1.9.22, 2026-11-04) a second DISCONNECT re-armed the
\* drain and a CONNECT waited behind it, the old session keying on.
HostAgain(mut) == /\ st["M"] = "conn" /\ mdrain
                  /\ IF Mutant = mut
                     THEN /\ asked' = TRUE
                          /\ UNCHANGED <<st, sent, tries, mdrain, forced>>
                     ELSE /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
                          /\ tries' = R /\ mdrain' = FALSE /\ forced' = TRUE
                          /\ UNCHANGED asked
                  /\ UNCHANGED <<gen, sid, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mend, cut, wordgone, sab>>
MAgain  == HostAgain("rearm")
MRedial == placed < NS /\ HostAgain("redialwait")
\* S said its application hung up (M_END) and has been silent since, as long
\* as its own drain would last (a timer: only once nothing more is coming):
\* M ends the session with one DISCONNECT, no retries, whatever of S's last
\* word has not come (fsm_connected_carousel, car_peer_end_wait_ms; N3JXB ->
\* KG9NI-1, 1.9.22: the watchdog's 240 s before, and no DISCONNECT).
MEndSilent == /\ st["M"] = "conn" /\ (mend \/ Mutant = "endsilence") /\ TimerOK("M")
              /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
              /\ tries' = 0 /\ mdrain' = FALSE
              /\ cut' = (cut \/ (gen["S"] = gen["M"] /\ st["S"] \in {"conn", "ending", "reply"} /\ wish # gen["M"]))
              /\ wordgone' = (wordgone \/ (word = "held" /\ gen["S"] = gen["M"]))
              /\ UNCHANGED <<gen, sid, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw,
                             asked, forced, mend, sab>>
MDisc == /\ st["M"] = "ending" /\ ~sent["M"]
         /\ sent' = [sent EXCEPT !["M"] = TRUE]
         /\ Send("S", Frame("disc", sid["M"], gen["M"]))
         /\ UNCHANGED <<st, gen, sid, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
MRetry == /\ st["M"] = "ending" /\ sent["M"] /\ tries > 0 /\ TimerOK("M")
          /\ tries' = tries - 1
          /\ Send("S", Frame("disc", sid["M"], gen["M"]))
          /\ UNCHANGED <<st, gen, sid, sent, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
MGiveUp == /\ st["M"] = "ending" /\ sent["M"] /\ tries = 0 /\ TimerOK("M")
           /\ st' = [st EXCEPT !["M"] = "idle"] /\ End("M", "timeout")
           /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>

\* M's last word reaches S's application (rounds and their repair,
\* abstracted): S now owes an answer acknowledging it.
MWord == /\ mw = "none" /\ st["M"] = "conn" /\ ~mdrain /\ st["S"] = "conn" /\ gen["M"] = gen["S"] /\ wish = 0
         /\ mw' = "owed" /\ sw' = sw
         /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mdrain, asked, forced, mend, cut, wordgone, sab>>

\* S's last word reaches M's application, which has not hung up (rounds and
\* their repair, abstracted): M now owes an ack of it (car_owes_ack).
SWord == /\ sw = "none" /\ st["S"] = "conn" /\ st["M"] = "conn" /\ ~mdrain /\ gen["M"] = gen["S"] /\ wish = 0
         /\ sw' = "owed"
         /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw,
                        mdrain, asked, forced, mend, cut, wordgone, sab>>
\* M's ack of it, connected (its DONE): S's blocks retire.  It opens no slot
\* here: once M's application has hung up it says so (M_END) and gives none,
\* and before that a slot is any poll's (Poll), not this one's.
MAck == /\ st["M"] = "conn" /\ sw = "owed"
        /\ sw' = "acked"
        /\ Send("S", Frame("mack", sid["M"], gen["M"]))
        /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw,
                       mdrain, asked, forced, mend, cut, wordgone, sab>>

\* ---- the callee ----
\* The application hangs up with nothing owed either way: the DISCONNECT goes
\* in the next slot.  Its own last word not yet confirmed is data of S's not
\* yet acknowledged (has_data counts its blocks): that is SWish's drain.
SAppDisc == /\ st["S"] = "conn" /\ (mw # "owed" \/ Mutant = "ackless") /\ sw \notin {"owed", "acked"}
            /\ st' = [st EXCEPT !["S"] = "ending"] /\ sent' = [sent EXCEPT !["S"] = FALSE]
            /\ UNCHANGED <<gen, sid, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* The application hangs up with data of S's not yet acknowledged, or owing
\* the ack of M's last word (car_owes_ack): the DISCONNECT waits
\* (ARQ_TD_DRAINING, car_wish_end), and S's answers say so; the drain then
\* completes (or its deadline passes).
SWish == /\ st["S"] = "conn" /\ wish = 0
         /\ wish' = gen["S"] /\ word' \in {"none", "held"}
         /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, unasked, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* S's last word reaches M: rounds and their repair, abstracted (any loss
\* only delays it while both are in the session).
SDeliver == /\ word = "held" /\ st["S"] = "conn" /\ st["M"] = "conn" /\ gen["M"] = gen["S"]
            /\ word' = "got"
            /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* S's answer in its slot acknowledges what it has of M's: an M_END while
\* its application is hanging up, an ordinary ack otherwise.
SAck == /\ st["S"] = "conn" /\ wish = 0 /\ mw = "owed" /\ slot
        /\ slot' = FALSE /\ mw' = "acked" /\ sw' = sw
        /\ Send("M", Frame("ack", sid["S"], gen["S"]))
        /\ UNCHANGED <<st, gen, sid, sent, tries, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mdrain, asked, forced, mend, cut, wordgone, sab>>
SEndPoll == /\ st["S"] = "conn" /\ wish # 0 /\ slot
            /\ slot' = FALSE /\ mw' = (IF mw = "owed" THEN "acked" ELSE mw) /\ sw' = sw
            /\ Send("M", Frame("end", sid["S"], gen["S"]))
            /\ UNCHANGED <<st, gen, sid, sent, tries, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* ...and once nothing is owed either way, its DISCONNECT goes in its next slot.
SDrained == /\ st["S"] = "conn" /\ wish # 0 /\ word # "held" /\ mw # "owed"
            /\ st' = [st EXCEPT !["S"] = "ending"] /\ sent' = [sent EXCEPT !["S"] = FALSE]
            /\ UNCHANGED <<gen, sid, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* Where S goes once its unanswered DISCONNECT ends it: it lingers, unless the
\* watchdog or a quiet caller ended it (arq_td_lost).
Gone == IF LINGER /\ sab # "lost" THEN "linger" ELSE "idle"
\* What the watchdog's one DISCONNECT says in sab: "lost" only where the
\* linger asks (without it, the model as before: one value for both)
LostSab == IF LINGER THEN "lost" ELSE "abort"
SSlotDisc == /\ st["S"] = "ending" /\ slot
             /\ slot' = FALSE /\ sent' = [sent EXCEPT !["S"] = TRUE]
             /\ Send("M", Frame("disc", sid["S"], gen["S"]))
             /\ IF sab # "no" THEN st' = [st EXCEPT !["S"] = Gone] /\ End("S", "abort")
                       ELSE UNCHANGED <<st, how>>
             /\ UNCHANGED <<gen, sid, tries, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* ABORT's DISCONNECT with no slot of M's in time (abort_key_by): the host
\* takes the radio 15 s after its ABORT (BPQ32's SCANSTART 15), so S keys it
\* out of turn and ends once it is out -- on a clear channel only, never over
\* a frame of M's it hears (q["S"] empty), which it would be lost on.  Time
\* is abstract: it may come before any slot or after.
SAbortKey == /\ st["S"] = "ending" /\ sab # "no" /\ ~sent["S"] /\ q["S"] = <<>>
             /\ sent' = [sent EXCEPT !["S"] = TRUE]
             /\ Send("M", Frame("disc", sid["S"], gen["S"]))
             /\ st' = [st EXCEPT !["S"] = Gone] /\ End("S", "abort")
             /\ UNCHANGED <<gen, sid, tries, slot, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* ABORT (#514, abort_teardown).  S, connected or ending: its DISCONNECT goes
\* in its next slot, or out of turn by its key-by time (SAbortKey), and S
\* ends once it is out; one already out ends S now.  SGiveUp stays, a timer,
\* as before.
\* Mutant "abortsilent": S ends at once, its DISCONNECT never keyed.
\* The host's side (DISCONNECTED at once) is SAbort, below.
SAbortAir ==
          /\ IF Mutant = "abortsilent" \/ (st["S"] = "ending" /\ sent["S"])
             THEN /\ st' = [st EXCEPT !["S"] = IF Mutant = "abortsilent" THEN "idle" ELSE Gone]
                  /\ End("S", "abort") /\ UNCHANGED <<sent, sab>>
             ELSE /\ sab' = "abort"
                  /\ IF st["S"] = "conn"
                     THEN st' = [st EXCEPT !["S"] = "ending"] /\ sent' = [sent EXCEPT !["S"] = FALSE]
                     ELSE UNCHANGED <<st, sent>>
                  /\ UNCHANGED how
          /\ forced' = TRUE      \* what S owes M (car_owes_ack) is dropped, as ABORT says
          /\ UNCHANGED <<gen, sid, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, mend, cut, wordgone>>
\* M, connected (draining or not) or ending: one DISCONNECT, no retries
\* (tries = 0, then MGiveUp after one retry interval, or the answer), also
\* with one already out: ending at once, an immediate redial's CALL meets
\* S still replying (Mut_abortnow).  From CONNECTED it drops what is
\* undelivered.  Replying to S's DISCONNECT, it keys that reply as before.
\* The host's side is MAbort, below.
MAbortAir ==
          /\ CASE st["M"] = "conn" ->
                    /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
                    /\ tries' = 0 /\ mdrain' = FALSE /\ forced' = TRUE /\ UNCHANGED how
                [] st["M"] = "ending" /\ sent["M"] /\ Mutant = "abortnow" ->
                    \* #514 as first written: one already out ends M
                    \* now, the answer not awaited
                    /\ st' = [st EXCEPT !["M"] = "idle"] /\ End("M", "abort")
                    /\ UNCHANGED <<sent, tries, mdrain, forced>>
                [] st["M"] = "ending" ->
                    /\ tries' = 0 /\ UNCHANGED <<st, sent, mdrain, forced, how>>
                [] OTHER ->
                    /\ UNCHANGED <<st, sent, tries, mdrain, forced, how>>
          /\ UNCHANGED <<gen, sid, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, asked, mend, cut, wordgone, sab>>
\* S's timer in its teardown.  The callee keys its DISCONNECT only in M's
\* slots, so an M silent ARQ_CAR_PEER_QUIET_MS gives it none: the quiet exit
\* (callee_quiet_end_at, #745), the rule that ends the drain (SQuietDisc's,
\* on hang-up).  It counts from M's last frame, the end wait
\* (ARQ_CAR_END_WAIT_MS) from the teardown's start, which comes first only
\* after a frame of M's in the teardown's last minute; abstract, both are a
\* timer that fires once nothing more is coming.  With its DISCONNECT out,
\* S ends here (the linger after); not out, SQuietKey.  The ABORT's
\* and the watchdog's teardowns (sab # "no") give up here as before.
\* Mutant "quietheard": the exit taken whether or not M is still heard.
QuietTimer == TimerOK("S") \/ Mutant = "quietheard"
SGiveUp == /\ st["S"] = "ending" /\ QuietTimer
           /\ (sent["S"] \/ sab # "no")
           /\ st' = [st EXCEPT !["S"] = Gone] /\ End("S", "timeout")
           /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* ...its DISCONNECT not out: no slot is coming for it, so it goes once, out
\* of turn on a clear channel or in a slot if one comes first (SAbortKey,
\* SSlotDisc), as the watchdog's does (ARQ_TD_LOST), and S ends once it is
\* out.  On air (K7EK -> VE4KLM, 2026-12-05) the teardown with retries
\* waited the whole end wait for a caller gone 3 min before.
\* Mutant "quietunkeyed": S ends at once, its DISCONNECT never keyed.
SQuietKey == /\ st["S"] = "ending" /\ sab = "no" /\ ~sent["S"] /\ QuietTimer
             /\ IF Mutant = "quietunkeyed"
                THEN /\ st' = [st EXCEPT !["S"] = "idle"] /\ End("S", "quiet")
                     /\ UNCHANGED sab
                ELSE /\ sab' = LostSab /\ UNCHANGED <<st, how>>
             /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone>>

\* ---- either end ----
\* The lost-peer watchdog (car_end_lost): nothing heard, but the path may be
\* one way, so e tells its peer once, as at ABORT: M one DISCONNECT, no
\* retries (MDisc, then MGiveUp); S out of turn or in a slot (SAbortKey,
\* SSlotDisc).  What is undelivered is dropped.  The host hears DISCONNECTED
\* at the end (FSMNotice), not at the watchdog.
\* Mutant "lostsilent": the rule before #648, idle at once and nothing sent.
Lost(e) == /\ st[e] = "conn" /\ TimerOK(e)
           /\ IF Mutant = "lostsilent"
              THEN /\ st' = [st EXCEPT ![e] = "idle"] /\ End(e, "lost")
                   /\ UNCHANGED <<sent, tries, mdrain, forced, sab>>
              ELSE /\ st' = [st EXCEPT ![e] = "ending"] /\ sent' = [sent EXCEPT ![e] = FALSE]
                   /\ forced' = TRUE /\ UNCHANGED how
                   /\ IF e = "M" THEN tries' = 0 /\ mdrain' = FALSE /\ UNCHANGED sab
                                ELSE sab' = LostSab /\ UNCHANGED <<tries, mdrain>>
           /\ UNCHANGED <<gen, sid, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, asked, mend, cut, wordgone>>
\* S's application hangs up with M quiet ARQ_CAR_PEER_QUIET_MS (a timer: only
\* once nothing more is coming).  No slot of M's is coming, and nothing is
\* drained to a peer that silent, but the path may be one way: S tells M
\* once, as the watchdog does -- out of turn or in a slot (SAbortKey,
\* SSlotDisc), what is undelivered dropped (car_begin_disconnect; on air,
\* K7EK -> VE4KLM 2026-11-24, M sent on 128 s for a callee gone silently).
\* Mutant "quietsilent": the rule before, idle at once and nothing sent.
SQuietDisc == /\ st["S"] = "conn" /\ TimerOK("S")
              /\ IF Mutant = "quietsilent"
                 THEN /\ st' = [st EXCEPT !["S"] = "idle"] /\ End("S", "quiet")
                      /\ UNCHANGED <<sent, forced, sab>>
                 ELSE /\ st' = [st EXCEPT !["S"] = "ending"] /\ sent' = [sent EXCEPT !["S"] = FALSE]
                      /\ forced' = TRUE /\ sab' = LostSab /\ UNCHANGED how
              /\ UNCHANGED <<gen, sid, tries, slot, q, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, mend, cut, wordgone>>
Reply(e) == /\ st[e] = "reply"
            /\ st' = [st EXCEPT ![e] = "idle"]
            /\ Send(Other(e), Pattern(gen[e]))
            /\ UNCHANGED <<gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* The end of another transmission while the reply is owed (TX_COMPLETE):
\* only the reply's own ends the teardown (ARQ_TD_REPLYING), so only under
\* the mutant.
SkipReply(e) == /\ Mutant = "skipreply" /\ st[e] = "reply"
                /\ st' = [st EXCEPT ![e] = "idle"]
                /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>

\* S takes a CALL when idle; ending (fsm_disconnecting: RX_CALL), from its
\* caller's callsign -- or from any once its DISCONNECT is out and it only
\* waits for the answer.
Waiting == st["S"] = "ending" /\ sent["S"]
\* ...and in a session, its caller's CALL of another session: the caller has
\* left this one (it gave up, its watchdog fired) and redials, so S ends it
\* and answers (fsm_connected, fsm_accepting: RX_CALL; specs/connect).
\* Trace validation found the code doing this, sim seeds 20 and 36: the spec
\* had a connected S drop that CALL before 2026-11-23.
Takes(f) == \/ st["S"] \in {"idle", "linger"}
            \/ st["S"] = "ending" /\ f.c = scall
            \/ Waiting /\ Mutant # "samecall"
            \/ st["S"] = "conn" /\ f.c = scall /\ f.g # gen["S"]
\* e takes the frame at the head of its queue.
Mine(e, f) == f.g = gen[e]                                   \* seeded: its session's
HearDisc(e, f) ==
    /\ f.k = "disc" /\ st[e] \in {"conn", "ending"}
    /\ f.sid = sid[e]
    /\ LET why == IF f.g = gen[e] THEN "peer" ELSE "killed" IN
       IF st[e] = "ending" /\ (sent[e] \/ Mutant = "crossedsilent")
       THEN st' = [st EXCEPT ![e] = "idle"] /\ End(e, why)
       ELSE st' = [st EXCEPT ![e] = "reply"] /\ End(e, why)
    /\ UNCHANGED <<gen, sid, sent, tries, slot, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* A pattern ends only an end whose DISCONNECT is out and that waits for the
\* answer (fsm_disconnecting: RX_PATTERN; the caller's, or the callee's in
\* its ending carousel); anywhere else it is the carousel's, not modelled.
TakesPat(e) == CASE Mutant = "anypattern"    -> st[e] \in {"conn", "ending"}
                  [] Mutant = "ignorepattern" -> FALSE
                  [] OTHER                    -> st[e] = "ending" /\ sent[e]
HearPat(e, f) ==
    /\ f.k = "pat" /\ TakesPat(e) /\ (Mine(e, f) \/ Mutant = "unkeyed")
    /\ st' = [st EXCEPT ![e] = "idle"]
    /\ End(e, IF f.g = gen[e] THEN "peer" ELSE IF f.g = 0 THEN "foreign" ELSE "stale")
    /\ UNCHANGED <<gen, sid, sent, tries, slot, placed, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
\* An M_END is a carousel control frame: seeded, so only its session's.
\* M takes it holding all S has: the poll names S's latest block and whether
\* bytes wait unopened, and M knows which it holds (peer_ended).
TakesEnd(f) == /\ f.k = "end" /\ st["M"] = "conn" /\ (Mine("M", f) \/ Mutant = "unkeyedend")
               /\ (word # "held" \/ f.g # gen["S"] \/ Mutant = "endheld")
Repeat(f) == /\ st["S"] = "idle" /\ f.k = "disc" /\ f.sid = sid["S"]
             /\ \E h \in how : h.e = "S" /\ h.g = gen["S"] /\ h.why \in {"peer", "killed"}
Receive(e) ==
    /\ q[e] # <<>>
    /\ LET f == Head(q[e]) IN
       \/ HearDisc(e, f) /\ Pop(e)
       \/ HearPat(e, f) /\ Pop(e)
       \* S answers a CALL when idle, or when in a session (ending, or not yet)
       \* and its peer calls again
       \/ /\ e = "S" /\ f.k = "call" /\ Takes(f)
          /\ st' = [st EXCEPT !["S"] = "conn"] /\ gen' = [gen EXCEPT !["S"] = f.g]
          /\ scall' = f.c /\ wish' = (IF Mutant = "staleteardown" THEN wish ELSE 0) /\ word' = "none" /\ UNCHANGED <<dropped, unasked, lostword, mw, sw>>
          /\ sid' = [sid EXCEPT !["S"] = f.sid] /\ sent' = [sent EXCEPT !["S"] = FALSE]
          /\ slot' = FALSE
          /\ IF st["S"] \in {"ending", "conn"} THEN End("S", "recall") ELSE UNCHANGED how
          /\ Len(q["M"]) < QMAX
          /\ q' = [q EXCEPT !["S"] = Tail(@), !["M"] = Append(@, Frame("accept", f.sid, f.g))]
          /\ sab' = "no"
          /\ UNCHANGED <<tries, placed, mcall, mdrain, asked, forced, mend, cut, wordgone>>
       \/ /\ e = "M" /\ f.k = "accept" /\ st["M"] = "calling" /\ Mine("M", f)
          /\ st' = [st EXCEPT !["M"] = "conn"] /\ Pop("M")
          /\ UNCHANGED <<gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* M, connected, hears S's M_END: it ends the session as for its application
       \* (the M_END acknowledges what S has of M's)
       \/ /\ e = "M" /\ TakesEnd(f)
          /\ st' = [st EXCEPT !["M"] = "ending"] /\ sent' = [sent EXCEPT !["M"] = FALSE]
          /\ tries' = R /\ unasked' = (unasked \/ f.g # gen["M"]) /\ Pop("M")
          /\ lostword' = (lostword \/ (word = "held" /\ gen["S"] = gen["M"]))
          /\ mw' = (IF Mine("M", f) /\ mw = "acked" THEN "conf" ELSE mw) /\ sw' = sw
          /\ UNCHANGED <<gen, sid, slot, placed, how, mcall, scall, dropped, wish, word, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* M, connected, hears S's ack of its session
       \/ /\ e = "M" /\ f.k = "ack" /\ st["M"] = "conn" /\ Mine("M", f)
          /\ mw' = (IF mw = "acked" THEN "conf" ELSE mw) /\ sw' = sw /\ Pop("M")
          /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* S hears M's ack of its last word (apply_need): confirmed
       \/ /\ e = "S" /\ f.k = "mack" /\ st["S"] \in {"conn", "ending"} /\ Mine("S", f)
          /\ sw' = (IF sw = "acked" THEN "conf" ELSE sw) /\ Pop("S")
          /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw,
                         mdrain, asked, forced, mend, cut, wordgone, sab>>
       \/ /\ e = "S" /\ f.k = "poll" /\ st["S"] \in {"conn", "ending"} /\ Mine("S", f)
          /\ slot' = TRUE /\ Pop("S")
          /\ UNCHANGED <<st, gen, sid, sent, tries, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* S lingering hears a poll of its session: its DISCONNECT again
       \* (in the poll's slot: specs/turns).  "lingerconnect": the session
       \* is taken back up instead.
       \/ /\ e = "S" /\ f.k = "poll" /\ st["S"] = "linger" /\ Mine("S", f)
          /\ IF Mutant = "lingerconnect"
             THEN /\ st' = [st EXCEPT !["S"] = "conn"] /\ slot' = TRUE /\ Pop("S")
             ELSE /\ Len(q["M"]) < QMAX
                  /\ q' = [q EXCEPT !["S"] = Tail(@), !["M"] = Append(@, Frame("disc", sid["S"], gen["S"]))]
                  /\ UNCHANGED <<st, slot>>
          /\ UNCHANGED <<gen, sid, sent, tries, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* ...the answer to it (the ACK pattern of its session), or the peer's
       \* own DISCONNECT (its session id): the linger is over
       \/ /\ e = "S" /\ st["S"] = "linger"
          /\ \/ f.k = "pat" /\ Mine("S", f)
             \/ f.k = "disc" /\ f.sid = sid["S"]
          /\ st' = [st EXCEPT !["S"] = "idle"] /\ Pop("S")
          /\ UNCHANGED <<gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* S, back to idle on M's DISCONNECT, hears it again: M missed the
       \* answer, and gets it again (await_repeat; its wait ends at any time:
       \* the drop below.  Other stations': RepeatEnd.tla)
       \/ /\ e = "S" /\ Repeat(f)
          /\ Len(q["M"]) < QMAX
          /\ q' = [q EXCEPT !["S"] = Tail(@), !["M"] = Append(@, Pattern(gen["S"]))]
          /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
       \* anything else: not for it, or not in its state -- dropped
       \/ /\ ~(f.k = "disc" /\ st[e] \in {"conn", "ending"} /\ f.sid = sid[e])
          /\ ~(f.k = "pat" /\ TakesPat(e) /\ (Mine(e, f) \/ Mutant = "unkeyed"))
          /\ ~(e = "S" /\ f.k = "call" /\ Takes(f))
          /\ ~(e = "M" /\ f.k = "accept" /\ st["M"] = "calling" /\ Mine("M", f))
          /\ ~(e = "S" /\ f.k = "poll" /\ st["S"] \in {"conn", "ending"} /\ Mine("S", f))
          /\ ~(e = "S" /\ f.k = "mack" /\ st["S"] \in {"conn", "ending"} /\ Mine("S", f))
          /\ ~(e = "M" /\ TakesEnd(f))
          /\ ~(e = "M" /\ f.k = "ack" /\ st["M"] = "conn" /\ Mine("M", f))
          /\ ~(e = "S" /\ st["S"] = "linger" /\ f.k \in {"poll", "pat"} /\ Mine("S", f))
          /\ ~(e = "S" /\ st["S"] = "linger" /\ f.k = "disc" /\ f.sid = sid["S"])
          /\ Pop(e)
          /\ dropped' = (dropped \/ (e = "S" /\ f.k = "call" /\ (st["S"] = "idle" \/ Waiting)))
          \* an M_END M does not act on still acknowledges what S has of M's
          /\ mw' = (IF e = "M" /\ f.k = "end" /\ st["M"] = "conn" /\ Mine("M", f) /\ mw = "acked"
                    THEN "conf" ELSE mw)
          /\ sw' = sw
          \* ...and M remembers it (car_peer_ending, end_req on M)
          /\ mend' = (mend \/ (e = "M" /\ f.k = "end" /\ st["M"] = "conn" /\ Mine("M", f)))
          /\ UNCHANGED <<wish, unasked, word, lostword>>
          /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, mcall, scall, how, mdrain, asked, forced, cut, wordgone, sab>>

\* The linger's timer (ARQ_LINGER_MS): S is idle.
LingerEnd == /\ st["S"] = "linger"
             /\ st' = [st EXCEPT !["S"] = "idle"]
             /\ UNCHANGED <<gen, sid, sent, tries, slot, q, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>

\* ---- the channel ----
Lose(e) == LOSS /\ q[e] # <<>> /\ Pop(e) /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>
Foreign(e) == /\ \/ FOREIGN /\ \E s \in SIDS : Send(e, Frame("disc", s, 0))
                 \/ FEND /\ e = "M" /\ \E s \in SIDS : Send(e, Frame("end", s, 0))
                 \/ FPAT /\ Send(e, Pattern(0))
              /\ UNCHANGED <<st, gen, sid, sent, tries, slot, placed, how, mcall, scall, dropped, wish, unasked, word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab>>

\* All sessions placed and over: TLC stops here.
Done == placed = NS /\ \A e \in E : st[e] = "idle" /\ q[e] = <<>>
        /\ UNCHANGED vars

\* ---- the host's notice ----
Bump(f, g) == [f EXCEPT ![g] = IF @ < 2 THEN @ + 1 ELSE 2]
InSession(e) == st[e] \in {"calling", "conn", "ending", "reply"}
\* The FSM's end of e's session says DISCONNECTED (notify_session_ended):
\* it leaves for idle -- after its reply, if it owed one -- or takes a new
\* session's CALL mid-teardown.  Not for an ABORTed session (g_host_told, htold).
\* Not modelled: a CONNECT queued behind the teardown, whose end says
\* nothing (call_queued); telling more here only makes ToldOnce harder.
Ends(e) == InSession(e) /\ (st'[e] \in {"idle", "linger"} \/ (st'[e] = "conn" /\ gen'[e] # gen[e]))
FSMNotice == told' = [e \in E |->
                IF Ends(e) /\ ~(htold[e] = gen[e] /\ Mutant # "aborttwice")
                THEN Bump(told[e], gen[e]) ELSE told[e]]
\* The FSM owes the host a notice (arq_fsm_notice_owed): in a session, or
\* ended on the peer's DISCONNECT with the reply still to go.
Owed(e) == IF Mutant = "activeonly" THEN st[e] \in {"calling", "conn", "ending"}
           ELSE InSession(e)
\* e's host hangs up with no notice owed: DISCONNECTED at once, the
\* DISCONNECT still queued for the FSM.  Idle, that notice is no session's.
\* In "reply" (the "activeonly" mutant) it is the ended session's.  M's
\* only matters there: idle, its queued DISCONNECT precedes any CALL.
HostDisc(e) == /\ "race" \in HOST /\ ~Owed(e) /\ ~hq[e] /\ (e = "S" \/ st[e] = "reply")
               /\ hq' = [hq EXCEPT ![e] = TRUE]
               /\ told' = IF st[e] = "reply" THEN [told EXCEPT ![e] = Bump(@, gen[e])] ELSE told
               /\ UNCHANGED <<st, gen, sid, sent, tries, slot, q, placed, mcall, scall, how, dropped, wish, unasked,
                              word, lostword, mw, sw, mdrain, asked, forced, mend, cut, wordgone, sab, htold, raced, held>>
\* The FSM takes it.  S, in the session a CALL opened meanwhile (the race):
\* its application has hung up (SAppDisc, or SWish owing the ack).  Anywhere
\* else it ends nothing (M places no call before it: one queue, in order).
HostDiscTaken(e) ==
    /\ hq[e] /\ hq' = [hq EXCEPT ![e] = FALSE]
    /\ IF e = "S" /\ st["S"] = "conn" /\ wish = 0
       THEN /\ raced' = TRUE
            /\ IF mw # "owed" /\ sw \notin {"owed", "acked"}
               THEN st' = [st EXCEPT !["S"] = "ending"] /\ sent' = [sent EXCEPT !["S"] = FALSE] /\ UNCHANGED <<wish, word>>
               ELSE wish' = gen["S"] /\ word' = "none" /\ UNCHANGED <<st, sent>>
       ELSE UNCHANGED <<raced, st, sent, wish, word>>
    /\ UNCHANGED <<gen, sid, tries, slot, q, placed, mcall, scall, how, dropped, unasked, lostword, mw, sw, mdrain,
                   asked, forced, mend, cut, wordgone, sab, told, htold, held>>
\* ---- the ABORT hold (arq.c abort_hold) ----
\* Owed while the host was told at its ABORT and the session's teardown is on
\* with its DISCONNECT not out: DISCONNECTING ("ending"; a reply to the
\* peer's DISCONNECT is DISCONNECTED in arq_fsm.c, "reply" here), not
\* ARQ_TD_SENT.  Derived from these, as abort_hold derives it.
\* With LINGER, the ABORTed callee's hold carries on through its linger, with
\* no CANCELPENDING between (arq.c abort_hold_to_linger, linger_hold).
HoldOwed(e) == gen[e] # 0 /\ htold[e] = gen[e] /\
               ((st[e] \in {"conn", "ending"} /\ ~sent[e]) \/ (LINGER /\ st[e] = "linger"))
\* At the ABORT, after its DISCONNECTED: PENDING if a hold is owed.
HoldAtAbort(e) == held' = [held EXCEPT ![e] = IF HoldOwed(e)' THEN gen[e] ELSE 0]
\* On a step of the FSM: CANCELPENDING as the hold stops being owed, in the
\* same step -- before the PENDING of a CALL the same step takes (the
\* session's end, cb_notify_disconnected; or the DISCONNECT gone out).
\* "holdlate": not here, but in HoldEnd, the next step.
HoldAir == held' = IF Mutant = "holdlate" THEN held
                   ELSE [e \in E |-> IF held[e] # 0 /\ ~HoldOwed(e)' THEN 0 ELSE held[e]]
\* "holdlate": the CANCELPENDING after the pass, before any other event.
HoldDue == \E e \in E : held[e] # 0 /\ ~HoldOwed(e)
HoldEnd == /\ Mutant = "holdlate"
           /\ \E e \in E : held[e] # 0 /\ ~HoldOwed(e) /\ held' = [held EXCEPT ![e] = 0]
           /\ UNCHANGED <<avars, told, HostVars>>

\* e's host ABORTs (with a notice owed): DISCONNECTED at once, the session's
\* only one -- its end then says nothing more (g_host_told).  One ABORT per
\* session: the host is done with it.
Told(e) == /\ htold' = [htold EXCEPT ![e] = gen[e]]
           /\ told' = [told EXCEPT ![e] = Bump(@, gen[e])]
           /\ UNCHANGED <<hq, raced>>
MAbort == /\ ABORT /\ st["M"] \in {"conn", "ending", "reply"} /\ htold["M"] # gen["M"]
          /\ MAbortAir /\ Told("M") /\ HoldAtAbort("M")
SAbort == /\ ABORT /\ st["S"] \in {"conn", "ending"} /\ sab = "no" /\ htold["S"] # gen["S"]
          /\ SAbortAir /\ Told("S") /\ HoldAtAbort("S")
\* The old rule: M's host is told when it hangs up, its session still up.
MEarly == /\ Mutant = "toldearly" /\ st["M"] = "conn" /\ told["M"][gen["M"]] = 0
          /\ told' = [told EXCEPT !["M"] = Bump(@, gen["M"])]
          /\ UNCHANGED <<avars, htold, hq, raced, held>>

Air == \/ CallFails \/ Poll \/ MAppDisc \/ MDisc \/ MRetry \/ MGiveUp
       \/ MHold \/ MDrained \/ MDrainEnd \/ MAgain \/ MRedial \/ MEndSilent
       \/ MWord \/ SWord \/ MAck \/ SAppDisc \/ SWish \/ SDeliver \/ SAck \/ SEndPoll \/ SDrained \/ SSlotDisc \/ SAbortKey \/ SGiveUp \/ SQuietKey \/ SQuietDisc
       \/ LingerEnd
       \/ \E e \in E : Lost(e) \/ Reply(e) \/ SkipReply(e) \/ Receive(e) \/ Lose(e) \/ Foreign(e)

Next == \/ Done
        \/ Air /\ ~(Mutant = "holdlate" /\ HoldDue) /\ FSMNotice /\ UNCHANGED HostVars /\ HoldAir
        \/ Call /\ ~hq["M"] /\ UNCHANGED <<told, HostVars, held>>
        \/ MAbort \/ SAbort \/ MEarly \/ HoldEnd
        \/ \E e \in E : HostDisc(e) \/ HostDiscTaken(e)

\* Progress is fair; the application, the channel's losses and other
\* stations are not.
Fair == /\ WF_avars(MDisc) /\ WF_avars(MRetry) /\ WF_avars(MGiveUp) /\ WF_avars(CallFails)
        /\ WF_avars(MDrained) /\ WF_avars(MDrainEnd) /\ WF_avars(MAck)
        /\ WF_avars(SSlotDisc) /\ WF_avars(SAbortKey) /\ WF_avars(SGiveUp) /\ WF_avars(SQuietKey) /\ WF_avars(Poll)
        /\ WF_avars(SEndPoll) /\ WF_avars(SDrained) /\ WF_avars(SDeliver) /\ WF_avars(SAck)
        /\ WF_avars(LingerEnd)
        /\ \A e \in E : WF_avars(Reply(e)) /\ WF_avars(Receive(e)) /\ WF_avars(Lost(e))
        /\ \A e \in E : WF_vars(HostDiscTaken(e))
Spec == Init /\ [][Next]_vars /\ Fair

\* ---- properties ----
TypeOK == /\ st \in [E -> {"idle", "calling", "conn", "ending", "reply", "linger"}]
          /\ tries \in 0 .. R /\ placed \in 0 .. NS /\ wish \in 0 .. NS
          /\ mw \in {"none", "owed", "acked", "conf"} /\ sw \in {"none", "owed", "acked", "conf"}
          /\ mdrain \in BOOLEAN /\ asked \in BOOLEAN /\ forced \in BOOLEAN
          /\ mend \in BOOLEAN /\ cut \in BOOLEAN /\ wordgone \in BOOLEAN /\ sab \in {"no", "abort", "lost"}
          /\ told \in [E -> [1 .. NS -> 0 .. 2]] /\ htold \in [E -> 0 .. NS]
          /\ hq \in [E -> BOOLEAN] /\ raced \in BOOLEAN /\ held \in [E -> 0 .. NS]
NoKill == \A h \in how : h.why # "killed"
\* No end is back in a session it has left: the linger answers its session's
\* polls, it never takes the session up again.
NoRevive == \A h \in how : ~(gen[h.e] = h.g /\ st[h.e] \in {"calling", "conn", "ending"})
\* No end leaves on the answer to an earlier session's DISCONNECT, nor on
\* another station's pattern.
NoStale == \A h \in how : h.why # "stale"
NoForeign == \A h \in how : h.why # "foreign"
\* No end leaves a session on its watchdog alone, nor S on its application's
\* hang-up with M quiet: it keys its DISCONNECT first, for a peer that may
\* still hear it (one-way path, #648).
NoSilentEnd == \A h \in how : h.why \notin {"lost", "quiet"}
Answered == ~dropped
NoUnasked == ~unasked
\* M ending on an M_END while S held its word.  Not M ending on silence after
\* one (MEndSilent): that word is lost to the channel, as it was at the
\* lost-peer watchdog, and the ghost wordgone records it instead.
NoLostWord == ~lostword
\* M ends a session on silence (MEndSilent) only once S's application has
\* hung up in it: a fade in a live session is left to the watchdog.
NoCut == ~cut
NoInherited == wish # 0 => wish = gen["S"]
Clean == ~LOSS => \A h \in how : h.why \in {"peer", "recall", "abort"}
\* M out of the session (or replying to S's DISCONNECT) with its last word
\* of the session unacknowledged.  An ack may be lost: lossless only.
\* Not when the host had M drop it (a second DISCONNECT, a redial: forced).
Confirmed == ~LOSS /\ ~forced => ~(st["M"] \in {"idle", "reply"} /\ mw \in {"owed", "acked"})
\* S out of the session (or replying to M's DISCONNECT) with its last word
\* unacknowledged, M having hung up on it (#585): what S's "Peer ended the
\* session: N bytes of ours unconfirmed" says, every byte delivered.  Not
\* when S's own application hung up in this session (wish: S's drain), nor
\* when a host had what was owed dropped (forced).  Lossless only.
SConfirmed == ~LOSS /\ ~forced =>
                ~(st["S"] \in {"idle", "reply"} /\ gen["S"] = gen["M"] /\ wish # gen["S"]
                  /\ sw \in {"owed", "acked"})
\* Once the host has asked again, M holds its DISCONNECT no longer.
Released == ~(st["M"] = "conn" /\ mdrain /\ asked)
\* One DISCONNECTED per session for each host.  The no-session notice (a
\* host DISCONNECT with nothing owed) is no session's: in the race it comes
\* before the PENDING of the session the CALL opens, which then ends with
\* its own.
ToldOnce == \A e \in E, g \in 1 .. NS : told[e][g] <= 1
\* ...and only once e has left that session (an ABORTed one excepted).
ToldAtEnd == \A e \in E : gen[e] # 0 /\ told[e][gen[e]] > 0 =>
                 ~InSession(e) \/ htold[e] = gen[e]
\* The ABORT hold: only after the ABORT's notice, and none outlives its
\* teardown: no step leaves a hold on that is no longer owed.
HoldInTeardown == \A e \in E : held[e] # 0 => held[e] = gen[e] /\ HoldOwed(e)
\* ...in particular, no hold's CANCELPENDING is still to come once e is in a
\* later session, whose PENDING it would cancel.
HoldOwnSession == \A e \in E : held[e] # 0 => held[e] = gen[e]
\* A witness, expected to fail (Race.cfg): the race is reached.
NoRace == ~raced
In(e, g) == gen[e] = g /\ st[e] \in {"calling", "conn", "ending", "reply"}
Mutual == \A g \in 1 .. NS :
            (\E h \in how : h.g = g /\ h.why # "nocall") ~> ~(\E e \in E : In(e, g))
=============================================================================
