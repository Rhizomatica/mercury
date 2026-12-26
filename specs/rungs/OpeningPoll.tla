--------------------------- MODULE OpeningPoll --------------------------
\* First one-frame request after ACCEPT. Rungs 1..4 represent consecutive
\* rungs ending at the first QAM rung; fit includes block check and tag.
\* Only the first exchange, up to m_decide_send's REQ after silence.
\* The separate control decoder is independent of the payload rung.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES phase, accepted, tx, want, fit, lost, lostReply, offer, mRx,
          sRx, sTx, delivered, answered, next
vars == <<phase, accepted, tx, want, fit, lost, lostReply, offer, mRx,
          sRx, sTx, delivered, answered, next>>

Init ==
    /\ phase = "accept" /\ accepted \in 1..4 /\ tx \in 1..4
    /\ want \in 1..4 /\ fit \in BOOLEAN
    /\ lost \in BOOLEAN /\ lostReply \in BOOLEAN
    /\ sRx = accepted /\ mRx = 0 /\ sTx = 0
    /\ offer = FALSE /\ delivered = FALSE /\ answered = FALSE /\ next = "none"

\* M binds its decoder when it keys KD_BOTH. S learns want from the
\* embedded poll, not merely from receipt of a payload on its rung.
Request ==
    /\ phase = "accept"
    /\ offer' = (fit /\ (want < 4 \/ want <= tx + 1 \/ Mutant = "wide")
                 /\ (tx = accepted \/ Mutant = "probe"))
    /\ mRx' = IF offer' THEN want ELSE 0
    /\ phase' = IF offer' THEN "flight" ELSE "ordinary"
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, sRx, sTx,
                   delivered, answered, next>>

Receive ==
    /\ phase = "flight" /\ phase' = "slot"
    /\ delivered' = (~lost /\ tx = sRx)
    /\ sTx' = IF delivered' THEN want ELSE 0
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sRx, answered, next>>

\* S cannot offer an inline answer from a poll it did not decode.
\* Retuning to the floor while M's first frame was lost is possible.
Reply ==
    /\ phase = "slot" /\ phase' = "decision"
    /\ answered' = (sTx # 0 /\ sTx = mRx /\ ~lostReply)
    /\ sRx' \in (IF delivered THEN {tx} ELSE {0, sRx})
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sTx, delivered, next>>

\* A missing reply does not establish ok_lv. m_keyed is true even
\* after a loss: no opening exception on the next keydown.
Decide ==
    /\ phase = "decision" /\ phase' = "done"
    /\ next' = IF answered THEN "confirmed"
               ELSE IF Mutant = "reopen" THEN "inline" ELSE "REQ"
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sRx, sTx, delivered, answered>>

Next == Request \/ Receive \/ Reply \/ Decide
        \/ (phase \in {"ordinary","done"} /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

OnAccepted == offer => tx = accepted /\ fit /\ (want = 4 => want <= tx + 1)
AnswerBound == sTx # 0 => delivered /\ ~lost /\ sTx = mRx
Recover == phase = "done" /\ next # "confirmed" /\ sRx # tx => next = "REQ"
NoFalseAck == phase = "done" /\ next = "confirmed" => delivered /\ ~lostReply
=============================================================================
