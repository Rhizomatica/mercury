--------------------------- MODULE OpeningPoll --------------------------
\* First one-frame request after ACCEPT. Rungs 1..4 represent consecutive
\* rungs ending at the first QAM rung; fit includes block check and tag.
\* The first exchange through the decision to continue a floor answer
\* on a pattern, or m_decide_send's REQ after silence.
\* The separate control decoder is independent of the payload rung.
EXTENDS Integers
CONSTANT Mutant
NoReply == -1  \* Level 0 is an explicit one-frame MFSK invitation.
VARIABLES phase, accepted, tx, want, fit, lost, lostReply, offer, mRx,
          sRx, sTx, delivered, answered, next, listening, pattern, resume
vars == <<phase, accepted, tx, want, fit, lost, lostReply, offer, mRx,
          sRx, sTx, delivered, answered, next, listening, pattern, resume>>

Init ==
    /\ phase = "accept" /\ accepted \in 1..4 /\ tx \in 1..4
    /\ want \in 0..4 /\ fit \in BOOLEAN
    /\ lost \in BOOLEAN /\ lostReply \in BOOLEAN
    /\ sRx = accepted /\ mRx = NoReply /\ sTx = NoReply
    /\ offer = FALSE /\ delivered = FALSE /\ answered = FALSE /\ next = "none"
    /\ listening = FALSE /\ pattern = FALSE /\ resume = FALSE

\* M binds its decoder when it keys KD_BOTH. S learns want from the
\* embedded poll, not merely from receipt of a payload on its rung.
Request ==
    /\ phase = "accept"
    /\ offer' = (fit /\ (want < 4 \/ want <= tx + 1 \/ Mutant = "wide")
                 /\ (tx = accepted \/ Mutant = "probe"))
    /\ mRx' = IF offer' THEN want ELSE NoReply
    /\ phase' = IF offer' THEN "flight" ELSE "ordinary"
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, sRx, sTx,
                   delivered, answered, next, listening, pattern, resume>>

Receive ==
    /\ phase = "flight" /\ phase' = "slot"
    /\ delivered' = (~lost /\ tx = sRx)
    \* A local transmit cap is not an invitation to answer on the floor.
    /\ sTx' = IF ~delivered' THEN NoReply
              ELSE IF Mutant = "floor" THEN 0 ELSE want
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sRx, answered, next, listening, pattern, resume>>

\* S cannot offer an inline answer from a poll it did not decode.
\* Retuning to the floor while M's first frame was lost is possible.
Reply ==
    /\ phase = "slot" /\ phase' = "decision"
    /\ answered' = (sTx # NoReply /\ sTx = mRx /\ ~lostReply)
    \* S arms its detector when keying, before it knows whether M heard.
    /\ listening' = (sTx = 0 /\ Mutant # "deaf")
    /\ sRx' \in (IF delivered THEN {tx} ELSE {0, sRx})
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sTx, delivered, next, pattern, resume>>

\* A missing reply does not establish ok_lv. m_keyed is true even
\* after a loss: no opening exception on the next keydown.
Decide ==
    /\ phase = "decision" /\ phase' = "done"
    /\ next' = IF answered THEN "confirmed"
               ELSE IF Mutant = "reopen" THEN "inline" ELSE "REQ"
    \* TRUE: the reply spans rounds and M's next pattern arrives in time.
    \* FALSE includes a lost pattern or no further round needed.
    /\ pattern' \in (IF answered /\ mRx = 0 THEN BOOLEAN ELSE {FALSE})
    /\ resume' = (pattern' /\ listening)
    /\ UNCHANGED <<accepted, tx, want, fit, lost, lostReply, offer, mRx,
                   sRx, sTx, delivered, answered, listening>>

Next == Request \/ Receive \/ Reply \/ Decide
        \/ (phase \in {"ordinary","done"} /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

OnAccepted == offer => tx = accepted /\ fit /\ (want = 4 => want <= tx + 1)
AnswerBound == sTx # NoReply => delivered /\ ~lost /\ sTx = mRx
Recover == phase = "done" /\ next # "confirmed" /\ sRx # tx => next = "REQ"
NoFalseAck == phase = "done" /\ next = "confirmed" => delivered /\ ~lostReply
FloorResume == resume = pattern
=============================================================================
