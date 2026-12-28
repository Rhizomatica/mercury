----------------------------- MODULE LingerAccept -----------------------------
\* fsm_listening: one matching stale ACCEPT and up to two lingering
\* replies. A poll stands for a frame that passed car_linger_slot.
\* Collapse the TX queue and TX_STARTED into the send action.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES role, live, timer, keyed, stale, polls, replies
vars == <<role, live, timer, keyed, stale, polls, replies>>

Init ==
    /\ role \in {"caller", "callee"} /\ live = TRUE
    /\ timer = (IF role = "callee" THEN "end" ELSE "none")
    /\ keyed = FALSE /\ stale = FALSE /\ polls = 0 /\ replies = 0

\* A caller gave up and returned to plain LISTENING. Its ACCEPT
\* still needs a DISCONNECT after the reply guard. A lingering
\* callee owns no such CALL, even when the session id matches.
LateAccept ==
    /\ live /\ ~stale /\ stale' = TRUE
    /\ LET answer == IF role = "caller" THEN Mutant # "drop"
                     ELSE IF timer = "none" THEN Mutant = "rearm"
                     ELSE Mutant = "immediate"
       IN /\ timer' = IF Mutant = "cancel" /\ timer = "guard" THEN "end"
                      ELSE IF answer /\ timer = "none" THEN "guard" ELSE timer
          /\ replies' = IF answer /\ timer # "none" THEN replies + 1 ELSE replies
    /\ UNCHANGED <<role, live, keyed, polls>>

Poll ==
    /\ live /\ role = "callee" /\ timer = "end" /\ ~keyed /\ polls < 2
    /\ polls' = polls + 1 /\ timer' = "guard"
    /\ UNCHANGED <<role, live, keyed, stale, replies>>

Guard ==
    /\ live /\ timer = "guard"
    /\ replies' = replies + 1 /\ keyed' = TRUE
    /\ timer' = IF role = "callee" THEN "end" ELSE "none"
    /\ UNCHANGED <<role, live, stale, polls>>

Expire ==
    /\ live /\ timer = "end"
    /\ live' = keyed /\ timer' = "none"
    /\ UNCHANGED <<role, keyed, stale, polls, replies>>

TxComplete ==
    /\ live /\ keyed /\ keyed' = FALSE
    /\ live' = (timer = "end" /\ replies < 2)
    /\ timer' = IF live' THEN "end" ELSE "none"
    /\ UNCHANGED <<role, stale, polls, replies>>

Next == LateAccept \/ Poll \/ Guard \/ Expire \/ TxComplete \/ (~live /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

OnlyInSlot == role = "callee" =>
                 replies + (IF timer = "guard" THEN 1 ELSE 0) <= polls
NoRearm == keyed => timer # "guard"
KeepSlot == role = "callee" /\ polls > replies => live /\ timer = "guard"
CallerReply == role = "caller" /\ stale => timer = "guard" \/ replies = 1
=============================================================================
