----------------------------- MODULE LingerAccept -----------------------------
\* fsm_listening: one session id, up to two matching late ACCEPTs,
\* one with a different called CRC, and at most two linger replies.
\* A poll passed car_linger_slot. A caller's answer can wait in the queue.
EXTENDS Naturals
CONSTANT Mutant
VARIABLES role, sentCall, live, timer, keyed, queued, stale, wrong, polls, replies
vars == <<role, sentCall, live, timer, keyed, queued, stale, wrong, polls, replies>>

Init ==
    /\ role \in {"caller", "callee"} /\ live = TRUE
    /\ sentCall = (role = "caller")
    /\ timer = (IF role = "callee" THEN "end" ELSE "none")
    /\ keyed = FALSE /\ queued = FALSE /\ stale = 0 /\ wrong = FALSE /\ polls = 0 /\ replies = 0

\* After taking an incoming call and leaving its fallback, the id can be
\* the same and the timer free. It is not the outgoing attempt any more.
TakeCall ==
    /\ live /\ role = "caller" /\ stale = 0 /\ ~wrong
    /\ role' = "retired" /\ sentCall' = (Mutant = "retain")
    /\ UNCHANGED <<live, timer, keyed, queued, stale, wrong, polls, replies>>

LateAccept(matches) ==
    /\ live /\ IF matches THEN stale < 2 ELSE ~wrong
    /\ stale' = IF matches THEN stale + 1 ELSE stale
    /\ wrong' = (wrong \/ ~matches)
    /\ LET ours == sentCall /\ (matches \/ Mutant = "peer")
           free == ~keyed /\ (timer = "none" \/ (timer = "air" /\ Mutant = "queue"))
           arm == (ours /\ free /\ Mutant # "drop") \/
                  (Mutant = "rearm" /\ role = "callee" /\ keyed /\ timer = "none")
           send == timer # "none" /\ (Mutant = "immediate" \/
                                      (Mutant = "twice" /\ ours /\ timer = "guard"))
       IN /\ timer' = IF Mutant = "cancel" /\ timer = "guard" THEN "end"
                      ELSE IF arm THEN "guard" ELSE timer
          /\ replies' = IF send THEN replies + 1 ELSE replies
    /\ UNCHANGED <<role, sentCall, live, keyed, queued, polls>>

Poll ==
    /\ live /\ role = "callee" /\ timer = "end" /\ ~keyed /\ polls < 2
    /\ polls' = polls + 1 /\ timer' = "guard"
    /\ UNCHANGED <<role, sentCall, live, keyed, queued, stale, wrong, replies>>

Guard ==
    /\ live /\ timer = "guard"
    /\ replies' = replies + 1
    /\ queued' = (role = "caller") /\ keyed' = (role = "callee")
    /\ timer' = IF role = "callee" THEN "end" ELSE "air"
    /\ UNCHANGED <<role, sentCall, live, stale, wrong, polls>>

Expire ==
    /\ live /\ timer = "end"
    /\ live' = keyed /\ timer' = "none"
    /\ UNCHANGED <<role, sentCall, keyed, queued, stale, wrong, polls, replies>>

\* LISTEN OFF and ON can change the connection state but cannot
\* withdraw a frame already given to the TX queue.
ListenToggle ==
    /\ live /\ role = "caller" /\ queued
    /\ queued' = (Mutant # "forget")
    /\ timer' = IF Mutant \in {"forget", "free"} THEN "none" ELSE timer
    /\ UNCHANGED <<role, sentCall, live, keyed, stale, wrong, polls, replies>>

TxStarted ==
    /\ live /\ queued /\ keyed' = TRUE /\ queued' = FALSE
    /\ timer' = "none"
    /\ UNCHANGED <<role, sentCall, live, stale, wrong, polls, replies>>

\* TX_COMPLETE (also without TX_STARTED), or the queue backstop
\* if the send never keys. A later ACCEPT may need another answer.
CallerDone ==
    /\ live /\ role = "caller" /\ (keyed \/ queued)
    /\ queued' = FALSE /\ keyed' = FALSE
    /\ replies' = 0 /\ stale' = 0 /\ wrong' = FALSE
    /\ timer' = "none"
    /\ UNCHANGED <<role, sentCall, live, polls>>

TxComplete ==
    /\ live /\ role = "callee" /\ keyed /\ keyed' = FALSE
    /\ live' = (timer = "end" /\ replies < 2)
    /\ timer' = IF live' THEN "end" ELSE "none"
    /\ UNCHANGED <<role, sentCall, queued, stale, wrong, polls, replies>>

Next == TakeCall \/ LateAccept(TRUE) \/ LateAccept(FALSE)
        \/ Poll \/ Guard \/ Expire \/ ListenToggle \/ TxStarted \/ CallerDone \/ TxComplete
        \/ ((~live \/ role = "retired") /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

Due == IF timer = "guard" THEN 1 ELSE 0
OnlyInSlot == role # "caller" => replies + Due <= polls
NoRearm == (keyed \/ queued) => timer # "guard"
KeepSlot == role = "callee" /\ polls > replies => live /\ timer = "guard"
CallerReply == role = "caller" /\ stale > 0 => timer = "guard" \/ replies = 1
OneReply == role = "caller" => replies + Due <= 1
KeepQueued == role = "caller" /\ replies = 1 => queued \/ keyed
\* queued describes reality at the TX worker, not a second FSM timer.
KeepTimer == (timer = "air") = queued
RightPeer == role = "caller" /\ stale = 0 => replies + Due = 0
=============================================================================
