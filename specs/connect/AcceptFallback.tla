------------------------ MODULE AcceptFallback ---------------------------
EXTENDS Naturals
CONSTANT Mutant

\* fsm_listening, TIMER_RETRY: a keyed ACCEPT, its seed still held,
\* no intervening call or first frame. Time is ms since the last ACCEPT.
\* Only dispatches advance time. Sample both boundaries and each interval;
\* beyond EndAt all later dispatches take the same branch.
Hold == 90000
EndAt == 240000
Dispatches == {Hold, Hold+1, 95000, EndAt-1, EndAt, EndAt+1}

VARIABLES now, alarm, held, seed, cancels
vars == <<now, alarm, held, seed, cancels>>

Init == /\ now = 0 /\ alarm = Hold
        /\ held = TRUE /\ seed = TRUE /\ cancels = 0

\* The first dispatch releases the host. If both deadlines have passed
\* it also clears the seed, without waiting for a second dispatch.
Retry ==
    /\ seed
    /\ \E t \in Dispatches :
        /\ t >= alarm /\ t > now
        /\ now' = t
        /\ held' = (Mutant = "skip" /\ held /\ t >= EndAt)
        /\ cancels' = cancels + (IF (held /\ ~held') \/ Mutant = "twice" THEN 1 ELSE 0)
        /\ LET stop == IF held /\ Mutant = "relative" THEN t + (EndAt - Hold) ELSE EndAt
           IN /\ seed' = (t < stop)
              /\ alarm' = IF seed' THEN stop ELSE 0

Next == Retry \/ (~seed /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Retry)

\* Check the armed time, not punctual delivery of the callback.
Anchored == seed => alarm = (IF held THEN Hold ELSE EndAt)
ReleaseFirst == ~seed => ~held
NotifyOnce == cancels = (IF held THEN 0 ELSE 1)
Finished == <>(~seed /\ ~held /\ cancels = 1)
=============================================================================
