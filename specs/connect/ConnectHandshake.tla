--------------------------- MODULE ConnectHandshake ----------------------------
(***************************************************************************)
(* The connect handshake, CALL / ACCEPT / first carousel frame, as         *)
(* datalink_arq/arq_fsm.c runs it (fsm_disconnected, fsm_listening,        *)
(* fsm_calling, fsm_accepting, car_connect_callee):                        *)
(*                                                                         *)
(*   C, the caller, on CONNECT picks a session id and CALLs, R times at    *)
(*   most, then gives up.  It takes an ACCEPT only for its session (id     *)
(*   and both callsign CRCs) and then is connected: it holds the ACCEPT's  *)
(*   nonce (in the session seed, car_seed) and start rung (and with it the *)
(*   piece size, car_piece_for_start), and sends its first round there.   *)
(*                                                                         *)
(*   E, the callee, hearing a CALL while listening, picks a nonce and      *)
(*   measures the start rung, and ACCEPTs.  Every repeat of that session's *)
(*   CALL gets the same ACCEPT (spec R25).  C's CALL of another session   *)
(*   (it CONNECTed again: an id per CONNECT) means C has left the one E   *)
(*   answers: E answers the new one, fresh (fsm_accepting) -- except      *)
(*   while E's ACCEPT of the one it answers could still be answered, and  *)
(*   never one decoded too late: a stale frame is not a redial.  Out of   *)
(*   ACCEPT retries it listens again, keeping the seed                    *)
(*   (accept_fallback): a later CALL of the same session gets the same     *)
(*   ACCEPT, another session's a fresh one.  It is connected when it       *)
(*   decodes C's first frame: on the rung it named, and only with the     *)
(*   nonce it named (the frame's CRC is seeded).                          *)
(*                                                                         *)
(*   C, out of CALLs, may hear an ACCEPT of its session: it sends a       *)
(*   DISCONNECT, and E listens again.  Connected, C gives up on an E that *)
(*   never answers (PeerLost). E's seed lapses 240 s after its last      *)
(*   ACCEPT. C may give up first and redial into the fallback, or wait   *)
(*   longer for floor recovery or an answer (#623). In that case the     *)
(*   seed is gone: only PeerLost can end C's wait.                        *)
(*                                                                         *)
(*   Both connected, C's lost-peer watchdog may fire first (it last heard *)
(*   E earlier than E heard it): C is idle, E still connected until its   *)
(*   own fires.  E connected, hearing C CALL another session, ends its    *)
(*   own -- C has left it -- and answers (fsm_connected, RX_CALL).        *)
(*                                                                         *)
(*   A CALL C keyed for a session it has left may surface at E late       *)
(*   (a decoder backlog; on air, KG9NI <- K7EK, 2026-11-17 21:19).  E,   *)
(*   answering, ignores it (StaleCall): too old, and C is not calling     *)
(*   that session.                                                         *)
(*                                                                         *)
(* An exchange (a keydown and the answer to it) is one step; the turn     *)
(* rules keep keydowns apart (specs/turns).  Any frame may be lost.  Not  *)
(* modelled: the carrier (DATAC16 or MFSK: a CALL or ACCEPT is lost or   *)
(* not; ConnectCarrier models it), other stations (their CALLs are        *)
(* ignored like another session's), the disconnect of a session once up.  *)
(*                                                                         *)
(* Encryption (arq_crypto.h, crypto_negotiate): each CONNECT's CALLs     *)
(* offer it or not (a key for E, the client's ENCRYPT ON/OFF), in the     *)
(* session id's low bit (Offers: odd ids offer); E, taking                *)
(* a CALL, answers the offer once for the session (it holds a key for C,  *)
(* its client has not said OFF) and every ACCEPT of the session carries   *)
(* that answer; C takes an ACCEPT's bit only with an offer of its own.    *)
(* A required end never goes clear: C does not call without offering, E  *)
(* does not answer a CALL it does not take, and C hangs up on an ACCEPT   *)
(* that did not take its offer.                                            *)
(*                                                                         *)
(* Compression (car_comp.h, compression_negotiate, #506): the same shape,  *)
(* the offer being a bit of the CALL of its own (byte 13), not of the id:  *)
(* each CONNECT offers or not (cZoffer: the client's COMPRESSION, which may *)
(* change between two CONNECTs of one id), and the answer is the ACCEPT's  *)
(* byte 8 bit 5.  E compares ids alone, so a CALL of the id it answers gets *)
(* the first answer whatever it offers.  A session compresses only if both *)
(* ends took it, encrypted or not: an encrypted one in its records, before *)
(* they are sealed, so both ends must agree there too.                     *)
(* Mutant "zanyaccept": C takes an ACCEPT that took                        *)
(* a compression offer it did not make.                                    *)
(*                                                                         *)
(* Properties:                                                            *)
(*   NoDoom         C never holds an ACCEPT E no longer stands by (its   *)
(*                  frames would fail E's CRC or land on the wrong rung, *)
(*                  or the two would cap rungs and pick floors apart);   *)
(*   NoHalfConnect  E connected means C connected, same session, nonce   *)
(*                  -- or C left that session (its watchdog);             *)
(*   NoDeafRedial   no CALL of C's heard goes unanswered for a session C *)
(*                  has left (E connected in it, or answering it);       *)
(*   NoDeadAnswer   E never answers a session other than the one its    *)
(*                  connected caller is in (a stale CALL's: answering   *)
(*                  it drops the live session's frames);                 *)
(*   Settles        it ends with both connected, or both idle;           *)
(*   Agree          E connected: both ends took the session to be         *)
(*                  encrypted, or both clear (else one waits for a        *)
(*                  handshake the other never sends, and the session      *)
(*                  fails closed);                                        *)
(*   AgreeZ         E connected: both ends took the session to be         *)
(*                  compressed, or both not;                               *)
(*   ReqGate        a required end connected is encrypted;                *)
(*   SameLadder     C connected: both ends map the ladder's levels to the *)
(*                  same modes (1.9.20-1.9.24 share a ladder; 1.9.25-     *)
(*                  1.9.26, 1.9.27 and 2.0 each have their own).  The     *)
(*                  wire carries a rung's level, not its mode.  And both  *)
(*                  on the FSK ladder (arq:fsk_ladder) or neither: C      *)
(*                  offers it in its CALLs when its setting is on (byte   *)
(*                  13), E takes the offer when its own is (ACCEPT byte   *)
(*                  8), once for the session like its nonce, and C runs   *)
(*                  it on that bit.  An E that does not know the offer    *)
(*                  answers no bit.                                       *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS Sids,     \* session ids C may pick
          Nonces,   \* E's nonces
          Levels,   \* start rungs E may measure
          R,        \* C's CALLs per CONNECT
          S,        \* CONNECTs the application issues
          Bws,      \* bandwidths a CALL may advertise
          CReq,     \* C's [crypto] mode is required
          EReq,     \* E's
          CRel,     \* C's release, which fixes its minor, the lowest minor it
                    \* takes, its rule and its ladder: 20 (1.9.20), 24
                    \* (1.9.21-1.9.24), 26 (1.9.25-1.9.26), 27 (1.9.27), 200
                    \* (2.0, the minor wrapped to 0)
          ERel,     \* E's
          ENarrowOff, \* E's arq:answer_bw500 = false (1 is the 500 Hz token)
          CNarrowOff, \* C's: a wide CALL answered at 500 Hz ends the call
          ESlots,   \* E's own bandwidth when a CALL of a new session comes
                    \* (a scanning host sets it per channel)
          CFsk,     \* C's arq:fsk_ladder
          EFsk,     \* E's (FALSE: off, or a release without it)
          Mutant    \* "none", or one rule broken (to show the model can fail):
                    \*   "renonce":   a repeated CALL gets a fresh nonce
                    \*   "remeasure": a repeated CALL gets a re-measured start rung
                    \*   "bwleak":    another station's CALL sets the session
                    \*                bandwidth (arq.c before the FSM owned it)
                    \*   "fallbackbw": E's fallback loses the session bandwidth
                    \*                its ACCEPTs named (the CANCELPENDING
                    \*                cleared it before #658): a late connect
                    \*                runs E at another bandwidth
                    \*   "ignorecall": E connected ignores every CALL (the code
                    \*                before 2026-10-18): a redial waits out E's
                    \*                watchdog
                    \*   "reanswer": a repeated CALL gets a fresh answer to
                    \*                its offer (ACCEPTs of either answer in
                    \*                the air)
                    \*   "fskanyway": E takes the FSK ladder whether or not the
                    \*                CALL offered it
                    \*   "zreanswer": a repeated CALL gets a fresh answer to its
                    \*                compression offer
                    \*   "zanyaccept": C takes an ACCEPT that took a compression
                    \*                offer this CONNECT did not make
                    \*   "anyaccept": C takes an ACCEPT that took an offer this
                    \*                CONNECT did not make (one of an earlier
                    \*                CONNECT of the same id)
                    \*   "ignorenewer": E answering ignores C's CALL of another
                    \*                session (the code before 2026-11-19): C's
                    \*                redial waits out E's ACCEPTs
                    \*   "staletake": E answering answers a stale CALL, one of
                    \*                a session C keyed earlier and left (the
                    \*                switch before the age check, 2026-11-20)
                    \*   "mixed":    a station takes a CALL or ACCEPT of any
                    \*                minor (no arq_protocol_connect_compatible)
                    \*   "narrowinarq": E's answer_bw500 check in arq.c, before
                    \*                the FSM: a connected or answering E keeps
                    \*                the session C left, and the CALL is lost
                    \*   "narrowanswer": E off answers a 500 Hz CALL anyway
                    \*   "narrowtake": C off takes a 500 Hz ACCEPT to a wide CALL
                    \*                (K7EK -> KG9NI, 2026-12-19)
                    \*   "narrowcarrier": E off answers a CALL on the 500 Hz MFSK
                    \*   "nowindow": 2.0 keeps the old rule, any minor from
                    \*                its lowest up, after the wrap (minor 0,
                    \*                lowest 0): it takes every older minor

VARIABLES
    cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw,
    eSt, eSid, eNonce, eLevel, eBw,
    sent,     \* every ACCEPT E has keyed: C may decode any of them, late
              \* (one in flight while its next CALL already went out: R25)
    eLeft,    \* ghost: E is connected in a session C has left
    deaf,     \* ghost: a CALL of C's heard by such an E went unanswered
    cPast,    \* session ids C has keyed CALLs for and left
    cOffer,   \* this CONNECT's CALLs offer encryption
    cEnc,     \* C connected: the session is encrypted (offer and its ACCEPT's bit)
    eOffer,   \* the offer of the CALL E took for its session
    eTake,    \* E's answer to it, in every ACCEPT of the session
    cAsk,     \* the bandwidth this CONNECT's CALLs advertise
    eNarrowTx, \* ghost: E off has answered on the 500 Hz MFSK
    cZoffer,  \* this CONNECT's CALLs offer compression (byte 13)
    cZ,       \* C connected: the session is compressed (offer, ACCEPT's bit)
    eZOffer,  \* the compression offer of the CALL E took for its session
    eZTake,   \* E's answer to it, in every ACCEPT of the session
    cFsk,     \* C connected: on the FSK ladder
    eFsk      \* E's session is, in every ACCEPT of it

vars == <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent, eLeft, deaf,
          cPast, cOffer, cEnc, eOffer, eTake, cAsk, eNarrowTx, cZoffer, cZ, eZOffer, eZTake, cFsk, eFsk>>
cryptoVars == <<cAsk, eNarrowTx, cOffer, cEnc, eOffer, eTake, cZoffer, cZ, eZOffer, eZTake, cFsk, eFsk>>
cVars == <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw>>

Init ==
    /\ cSt = "idle" /\ cSid = 0 /\ cCalls = 0 /\ cNonce = 0 /\ cLevel = 0 /\ cSessions = 0 /\ cBw = 0
    /\ eSt = "listening" /\ eSid = 0 /\ eNonce = 0 /\ eLevel = 0 /\ eBw = 0
    /\ sent = {} /\ eLeft = FALSE /\ deaf = FALSE
    /\ cPast = {} /\ cAsk = 0 /\ eNarrowTx = FALSE
    /\ cOffer = FALSE /\ cEnc = FALSE /\ eOffer = FALSE /\ eTake = FALSE
    /\ cZoffer = FALSE /\ cZ = FALSE /\ eZOffer = FALSE /\ eZTake = FALSE
    /\ cFsk = FALSE /\ eFsk = FALSE

\* A release's minor on the wire, and the lowest it takes.  The two bits ran
\* out at 3 (1.9.27): 2.0 wraps to 0, which 1.9.20 sent too.
Minor(r) == CASE r = 20 -> 0 [] r = 24 -> 1 [] r = 26 -> 2 [] r = 27 -> 3 [] r = 200 -> 0
MinOf(r) == CASE r = 20 -> 0 [] r = 24 -> 0 [] r = 26 -> 2 [] r = 27 -> 3 [] r = 200 -> 0
\* Does a station of release `r` take a CALL or ACCEPT of minor `peer`?
\* 1.9.x: from its lowest minor up (arq_protocol_connect_compatible then);
\* 1.9.20-1.9.24 read any minor (lowest 0).  2.0: the window from its lowest
\* minor to its own, counted round the wrap (mod 4): with both 0, minor 0
\* only.  A station cannot tell 1.9.20's minor 0 from 2.0's: the one pair
\* the wrap cannot keep apart (ConnectHandshake_old20.cfg).
Takes(r, peer) ==
    \/ Mutant = "mixed"
    \/ IF r = 200 /\ Mutant # "nowindow"
       THEN (peer - MinOf(r)) % 4 <= (Minor(r) - MinOf(r)) % 4
       ELSE peer >= MinOf(r)
\* The ladder a release maps levels with: 1.9.20-1.9.24 share one, 1.9.25-
\* 1.9.26 (the per-bandwidth ladders), 1.9.27 (PSK3 at rung 2) and 2.0 each
\* have their own.
Ladder(r) == IF r <= 24 THEN 1 ELSE r

\* The offer is the session id's low bit (ARQ_CALL_CRYPTO_OFFER): an ACCEPT,
\* echoing the id, answers that id's offer.
Offers(s) == s % 2 = 1
\* E holds a session's seed: answering its CALLs, or keeping it after them.
EHolds == eSt \in {"accepting", "fallback"}

\* The application asks C to connect: a new session.
AppConnect ==
    /\ cSt = "idle" /\ cSessions < S
    /\ ~(Mutant = "blockredial" /\ cSid # 0 /\ cSid = eSid /\ eSt = "listening")
    /\ \E s \in Sids, b \in Bws : cSid' = s /\ cBw' = b /\ cAsk' = b
    /\ cSt' = "calling" /\ cCalls' = R /\ cSessions' = cSessions + 1
    /\ cNonce' = 0 /\ cLevel' = 0
    \* A required C calls only to offer (arq_crypto_may_call).
    /\ cOffer' = Offers(cSid') /\ (CReq => cOffer')
    /\ cEnc' = FALSE
    /\ cZoffer' \in BOOLEAN /\ cZ' = FALSE /\ cFsk' = FALSE
    /\ UNCHANGED <<eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf, cPast, eOffer, eTake, eZOffer, eZTake, eNarrowTx, eFsk>>

\* E's answer to a CALL of session s: the ACCEPT it would send, and its state.
\* Fresh: a new nonce and a new measurement.  The same session: the same
\* ACCEPT (unless a mutant re-picks).
EAnswer(s, zoffer, nonce, level, take, ztake) ==
    /\ eSt' = "accepting" /\ eSid' = s
    /\ IF EHolds /\ eSid = s
       THEN /\ eNonce' = (IF Mutant = "renonce" THEN nonce ELSE eNonce)
            /\ eLevel' = (IF Mutant = "remeasure" THEN level ELSE eLevel)
            /\ eBw' = eBw            \* a repeat keeps the session's bandwidth
            \* ...and its answer to the offer (its nonce's companion)
            /\ eOffer' = (IF Mutant = "reanswer" THEN cOffer ELSE eOffer)
            /\ eTake' = (IF Mutant = "reanswer" THEN cOffer /\ take ELSE eTake)
            /\ eZOffer' = (IF Mutant = "zreanswer" THEN zoffer ELSE eZOffer)
            /\ eZTake' = (IF Mutant = "zreanswer" THEN zoffer /\ ztake ELSE eZTake)
            /\ eFsk' = eFsk          \* ...and its ladder
       ELSE /\ eNonce' = nonce /\ eLevel' = level
            /\ eBw' \in {IF b < cBw THEN b ELSE cBw : b \in ESlots}   \* the lower one
            /\ eOffer' = cOffer /\ eTake' = (cOffer /\ take)
            /\ eZOffer' = zoffer /\ eZTake' = (zoffer /\ ztake)
            /\ eFsk' = (EFsk /\ (CFsk \/ Mutant = "fskanyway"))

\* C keys a CALL; E may hear it and ACCEPT.
Call ==
    /\ cSt = "calling" /\ cCalls > 0
    /\ cCalls' = cCalls - 1
    /\ UNCHANGED <<cSt, cSid, cNonce, cLevel, cSessions, cBw, cOffer, cEnc, cZoffer, cZ, cAsk, cFsk>>
    \* take: E holds C's key and its client has not said ENCRYPT OFF; ztake: E's
    \* [compression] is on
    /\ \E heard \in BOOLEAN, nonce \in Nonces, level \in Levels, take \in BOOLEAN, ztake \in BOOLEAN,
          \* on the 500 Hz MFSK (matters to an E off only)
          n500 \in (IF ENarrowOff THEN BOOLEAN ELSE {FALSE}) :
        \* E connected hears C calling: C has left E's session (it stops
        \* calling before its first frame, the one that connects E), so E
        \* ends it and answers
        \* E answering, hearing C CALL another session: C has left E's (it
        \* CONNECTed again), so E answers the new one (fsm_accepting)
        LET busy == \/ eSt = "connected" /\ Mutant = "ignorecall"
                    \/ eSt = "accepting" /\ eSid # cSid /\ Mutant = "ignorenewer"
            \* a required E answers only a CALL it takes; silence is the
            \* refusal (arq_handle_incoming_connect_frame)
            refused == (EReq /\ ~(cOffer /\ take) /\ ~(EHolds /\ eSid = cSid))
                       \/ ~Takes(ERel, Minor(CRel))
            \* E off, a 500 Hz CALL of a session it does not hold: not
            \* answered (refuses_narrow), after fsm_connected / fsm_accepting
            \* end the session C left
            off500 == n500 /\ Mutant # "narrowcarrier"
            narrow == /\ ENarrowOff /\ ~(EHolds /\ eSid = cSid)
                      /\ (cBw = 1 /\ Mutant # "narrowanswer") \/ off500
            \* a repeat of the session it holds, on that carrier: no ACCEPT,
            \* and nothing changes
            repeat500 == off500 /\ EHolds /\ eSid = cSid
        IN
        IF ~heard \/ busy \/ refused \/ repeat500 \/ (narrow /\ Mutant = "narrowinarq")
        THEN \* lost, or E is busy with another session: no ACCEPT
             /\ UNCHANGED <<eSt, eSid, eNonce, eLevel, eBw, sent, eLeft, eOffer, eTake, eZOffer, eZTake, eNarrowTx, eFsk>>
             /\ cPast' = cPast
             /\ deaf' = (deaf \/ (heard /\ (eLeft \/ (eSt = "accepting" /\ eSid # cSid)) /\ ~refused))
        ELSE IF narrow
        THEN \* fsm_listening refuses it, after fsm_connected / fsm_accepting
             \* ended the session C left; a fallback for another session stays
             /\ eSt' = (IF eSt \in {"connected", "accepting"} THEN "listening" ELSE eSt)
             /\ sent' = (IF eSt' # eSt THEN {} ELSE sent)
             /\ eLeft' = FALSE /\ deaf' = deaf /\ cPast' = cPast
             /\ UNCHANGED <<eSid, eNonce, eLevel, eBw, eOffer, eTake, eZOffer, eZTake, eNarrowTx, eFsk>>
        ELSE /\ EAnswer(cSid, cZoffer, nonce, level, take, ztake)
             /\ eNarrowTx' = (eNarrowTx \/ n500)
             \* ACCEPTs of E's current session only: an older one's left the air
             /\ sent' = (IF EHolds /\ eSid = cSid THEN sent ELSE {})
                        \cup {[sid |-> cSid, nonce |-> eNonce', level |-> eLevel', bw |-> eBw', crypto |-> eTake', comp |-> eZTake',
                            fsk |-> eFsk']}
             /\ eLeft' = FALSE /\ deaf' = deaf
             /\ cPast' = cPast

TooNarrow(a) == CNarrowOff /\ cAsk # 1 /\ a.bw = 1 /\ Mutant # "narrowtake"

\* C, still calling, decodes an ACCEPT of its session: any E keyed.
\* One that takes an offer C did not make is not for this CONNECT: ignored.
\* C required, an ACCEPT that did not take its offer: it hangs up (crypto_abort).
HearAccept ==
    /\ cSt = "calling"
    /\ \E a \in sent :
        /\ a.sid = cSid
        /\ (a.crypto => cOffer) \/ Mutant = "anyaccept"
        \* an ACCEPT taking a compression offer we did not make: ignored
        /\ (a.comp => cZoffer) \/ Mutant = "zanyaccept"
        /\ Takes(CRel, Minor(ERel))
        /\ ~TooNarrow(a)
        /\ IF CReq /\ ~a.crypto
           THEN cSt' = "idle" /\ UNCHANGED <<cNonce, cLevel, cBw, cEnc, cZ, cFsk>>
           ELSE /\ cSt' = "connected" /\ cNonce' = a.nonce /\ cLevel' = a.level /\ cBw' = a.bw
                /\ cEnc' = (cOffer /\ a.crypto)
                \* compressed: offered and taken
                /\ cZ' = (cZoffer /\ a.comp)
                /\ cFsk' = (CFsk /\ a.fsk)
    /\ UNCHANGED <<cSid, cCalls, cSessions, eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf, cPast, cOffer, eOffer, eTake, cZoffer, eZOffer, eZTake, cAsk, eNarrowTx, eFsk>>

\* C off, its CALLs wide, decodes a 500 Hz ACCEPT: it ends the call and keys
\* one DISCONNECT (fsm_calling, #843): StaleAccept if E hears it; if not, E's
\* ACCEPTs run out.
HearNarrowAccept ==
    /\ cSt = "calling"
    /\ \E a \in sent : a.sid = cSid /\ TooNarrow(a)
    /\ Takes(CRel, Minor(ERel))
    /\ cSt' = "idle"
    /\ cPast' = cPast \cup {cSid}
    /\ UNCHANGED <<cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf>> /\ UNCHANGED cryptoVars

\* C, still calling, decodes an ACCEPT of its session from a minor it does
\* not take: the station it called answers, and no CALL of C's will ever
\* connect to it.  C ends the call there, as it would out of CALLs, rather
\* than keep it answering (RX_ACCEPT_OLD; on air, KG9NI -> K7EK 2026-11-29:
\* 18 such ACCEPTs over three calls, K7EK's scanner held 4 to 7 min each).
HearOldAccept ==
    /\ cSt = "calling"
    /\ \E a \in sent : a.sid = cSid
    /\ ~Takes(CRel, Minor(ERel))
    /\ cSt' = "idle"
    /\ cPast' = cPast \cup {cSid}
    /\ UNCHANGED <<cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf>> /\ UNCHANGED cryptoVars

\* Out of CALLs: C gives up.
CallGiveUp ==
    /\ cSt = "calling" /\ cCalls = 0
    /\ cSt' = "idle"
    /\ cPast' = cPast \cup {cSid}
    /\ UNCHANGED <<cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf>> /\ UNCHANGED cryptoVars

\* Out of ACCEPT retries: E listens again, keeping the seed -- and the
\* session's bandwidth, which its ACCEPTs named and a late connect runs at
\* (Mutant "fallbackbw": cb_notify_cancelpending cleared it before #658).
EFallback ==
    /\ eSt = "accepting"
    /\ eSt' = "fallback"
    /\ \E b \in Bws : eBw' = (IF Mutant = "fallbackbw" THEN b ELSE eBw)
    /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSid, eNonce, eLevel, sent>>
    /\ UNCHANGED <<eLeft, deaf, cPast>> /\ UNCHANGED cryptoVars

\* Only E's clock controls the decoder fallback. C may still be waiting
\* for a floor poll or its answer (car_lost_at), even on this session.
EExpire ==
    /\ eSt = "fallback"
    /\ eSt' = "listening"
    /\ sent' = {} /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSid, eNonce, eLevel, eBw>>
    /\ UNCHANGED <<eLeft, deaf, cPast>> /\ UNCHANGED cryptoVars

\* An ACCEPT of C's session reaches a C that gave up: it sends a DISCONNECT.
StaleAccept ==
    /\ cSt = "idle" /\ eSt = "accepting" /\ eSid = cSid
    /\ eSt' = "listening"
    /\ sent' = {} /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSid, eNonce, eLevel, eBw>>
    /\ UNCHANGED <<eLeft, deaf, cPast>> /\ UNCHANGED cryptoVars

\* Another station's CALL for E while E answers C's: ignored -- but with the
\* bandwidth leak, it set the session bandwidth E's next ACCEPT says.
ForeignCall ==
    /\ eSt = "accepting"
    /\ \E b \in Bws : eBw' = (IF Mutant = "bwleak" THEN b ELSE eBw)
    /\ sent' = {[a EXCEPT !.bw = eBw'] : a \in sent}
    /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel>>
    /\ UNCHANGED <<eLeft, deaf, cPast>> /\ UNCHANGED cryptoVars

\* C's first round reaches E: on the rung E named, with E's nonce in its CRC.
\* (On another bandwidth the ends cap their rungs and pick their floor apart:
\* NoDoom catches it.)
FirstFrame ==
    /\ cSt = "connected" /\ eSid = cSid
    /\ EHolds \/ (Mutant = "revive" /\ eSt = "listening")
    /\ cNonce = eNonce /\ cLevel = eLevel
    /\ eSt' = "connected"
    /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf, cPast>> /\ UNCHANGED cryptoVars

\* C connected, E never: C's watchdog fires. If E still holds the seed,
\* a redial with the same id gets the same ACCEPT.
PeerLost ==
    /\ cSt = "connected" /\ eSt # "connected"
    /\ cSt' = "idle"
    /\ cPast' = cPast \cup {cSid}
    /\ UNCHANGED <<cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent>>
    /\ UNCHANGED <<eLeft, deaf>> /\ UNCHANGED cryptoVars

\* Both connected, C's watchdog fires first: E stays connected, in a session
\* C has left.
CLinkLost ==
    /\ cSt = "connected" /\ eSt = "connected" /\ eSid = cSid /\ ~eLeft
    /\ cSt' = "idle" /\ eLeft' = TRUE
    /\ cPast' = cPast \cup {cSid}
    /\ UNCHANGED <<cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSt, eSid, eNonce, eLevel, eBw, sent, deaf>>
    /\ UNCHANGED cryptoVars

\* ...and then E's.
ELinkLost ==
    /\ eSt = "connected" /\ eLeft
    /\ eSt' = "listening" /\ eLeft' = FALSE /\ sent' = {}
    /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, eSid, eNonce, eLevel, eBw, deaf, cPast>>
    /\ UNCHANGED cryptoVars

\* A CALL C keyed for a session it has since left surfaces at E (a decoder
\* backlog).  E, answering, ignores it: it is too old to answer, and C is
\* not calling that session -- answering it (Mutant "staletake": the switch
\* before the age check) leaves the session being answered, whose ACCEPT C
\* may have taken, and answers a dead one.
StaleCall ==
    /\ eSt = "accepting"
    /\ \E s \in cPast \ {cSid}, nonce \in Nonces, level \in Levels, take \in BOOLEAN, ztake \in BOOLEAN :
        IF Mutant = "staletake"
        THEN /\ EAnswer(s, cZoffer, nonce, level, take, ztake)
             /\ sent' = {[sid |-> s, nonce |-> eNonce', level |-> eLevel', bw |-> eBw', crypto |-> eTake', comp |-> eZTake',
                            fsk |-> eFsk']}
             /\ eLeft' = FALSE
        ELSE UNCHANGED <<eSt, eSid, eNonce, eLevel, eBw, sent, eLeft, eOffer, eTake, eZOffer, eZTake, eFsk>>
    /\ UNCHANGED <<cSt, cSid, cCalls, cNonce, cLevel, cSessions, cBw, deaf, cPast>>
    /\ UNCHANGED <<cOffer, cEnc, cZoffer, cZ, cAsk, eNarrowTx, cFsk>>

\* Over: both connected, or both idle with the application done connecting.
Done == /\ \/ cSt = "connected" /\ eSt = "connected"
           \/ cSt = "idle" /\ cSessions = S /\ ~EHolds
        /\ UNCHANGED vars

Next == AppConnect \/ Call \/ HearAccept \/ HearNarrowAccept \/ HearOldAccept \/ CallGiveUp \/ EFallback \/ EExpire \/ StaleAccept
        \/ ForeignCall \/ FirstFrame \/ PeerLost \/ CLinkLost \/ ELinkLost \/ StaleCall \/ Done

\* E never joined and has already forgotten the seed. No late first
\* frame, no change of session: only C giving up can make progress.
WaitingAlone == cSt = "connected" /\ eSt = "listening"
NoRevival == [][WaitingAlone => PeerLost]_vars
RecoveryEnds == WaitingAlone ~> (cSt = "idle")
RedialReady == (WaitingAlone /\ cSessions < S) ~> (cSt = "idle" /\ ENABLED AppConnect)

\* Timers run out and the channel is not an adversary for ever: C's first
\* round, possible again and again, gets through at last.
Spec == Init /\ [][Next]_vars
        /\ WF_vars(Call) /\ WF_vars(CallGiveUp) /\ WF_vars(EExpire) /\ WF_vars(EFallback)
        /\ WF_vars(PeerLost /\ ~(Mutant = "stuck" /\ WaitingAlone))
        /\ WF_vars(ELinkLost)
        /\ SF_vars(FirstFrame)

\* ---- properties ----
TypeOK ==
    /\ cSt \in {"idle", "calling", "connected"} /\ cSid \in Sids \cup {0}
    /\ cBw \in Bws \cup {0} /\ eBw \in Bws \cup {0}
    /\ cCalls \in 0 .. R /\ cSessions \in 0 .. S
    /\ cNonce \in Nonces \cup {0} /\ cLevel \in Levels \cup {0}
    /\ eSt \in {"listening", "accepting", "fallback", "connected"} /\ eSid \in Sids \cup {0}
    /\ eNonce \in Nonces \cup {0} /\ eLevel \in Levels \cup {0}
    /\ eLeft \in BOOLEAN /\ deaf \in BOOLEAN /\ cPast \subseteq Sids
    /\ cOffer \in BOOLEAN /\ cEnc \in BOOLEAN /\ eOffer \in BOOLEAN /\ eTake \in BOOLEAN
    /\ cZoffer \in BOOLEAN /\ cZ \in BOOLEAN /\ eZOffer \in BOOLEAN /\ eZTake \in BOOLEAN
    /\ cFsk \in BOOLEAN /\ eFsk \in BOOLEAN

NoDoom == (cSt = "connected" /\ (EHolds \/ eSt = "connected") /\ eSid = cSid) =>
              (cNonce = eNonce /\ cLevel = eLevel /\ cBw = eBw)
NoHalfConnect == eSt = "connected" /\ ~eLeft => (cSt = "connected" /\ cSid = eSid /\ cNonce = eNonce /\ cLevel = eLevel)
NoDeafRedial == ~deaf
\* E answering (or holding the seed of) a session its connected caller is
\* not in: the caller's frames fail the seed, and the session dies.  The
\* stale-CALL switch ("staletake") reaches this state; Settles cannot see
\* it -- a lost-peer failure still ends with both idle.
NoDeadAnswer == ~(cSt = "connected" /\ EHolds /\ eSid # cSid)
Settles == <>[]((cSt = "connected" /\ eSt = "connected") \/ (cSt = "idle" /\ ~EHolds))
Agree == eSt = "connected" /\ ~eLeft => cEnc = (eOffer /\ eTake)
\* The session is compressed at both ends or neither: E reads the same offer and
\* answer C does.
AgreeZ == eSt = "connected" /\ ~eLeft => cZ = (eZOffer /\ eZTake)
ReqGate == /\ (CReq /\ cSt = "connected") => cEnc
           /\ (EReq /\ eSt = "connected") => (eOffer /\ eTake)
SameLadder == cSt = "connected" =>
                  /\ Ladder(CRel) = Ladder(ERel)
                  /\ ((EHolds \/ eSt = "connected") /\ eSid = cSid => cFsk = eFsk)
\* E off holds no 500 Hz session, nor answers one
NarrowOff == ENarrowOff => ~((EHolds \/ eSt = "connected") /\ eBw = 1)
\* C off runs a 500 Hz session only if its own CALLs asked for one
CallerWide == CNarrowOff /\ cSt = "connected" /\ cBw = 1 => cAsk = 1
\* E off keys no ACCEPT on the 500 Hz MFSK
CarrierOff == ENarrowOff => ~eNarrowTx
=============================================================================
