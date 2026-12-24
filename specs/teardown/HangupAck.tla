----------------------------- MODULE HangupAck -----------------------------
(* What an end acknowledges once its application has hung up, as           *)
(* datalink_arq/carousel.c runs it (take_pieces, fill_poll, apply_need,    *)
(* peer_direction_unread).                                                 *)
(*                                                                         *)
(* One direction: the sender's blocks 1..N, all open.  They reach the      *)
(* receiver whole, in any order, and may be lost.  It hands them to its    *)
(* application in order.  A report (a poll) names the blocks held; the     *)
(* sender retires those and takes them off BUFFER.  Reports may be lost,   *)
(* and one keyed before the hang-up may arrive after it.                   *)
(*                                                                         *)
(* The application hangs up at any moment.  The session goes on until the  *)
(* DISCONNECT, for the receiver's own data to drain.  Nothing handed over  *)
(* after the hang-up reaches anyone.  A report keyed after it says so      *)
(* (M_END); hearing one, the sender stops (has_data).  Until then it       *)
(* repeats what is not acknowledged.                                       *)
(*                                                                         *)
(*   BufferZero -- BUFFER 0 in a live session only with every block read   *)
(*                 by the peer's application (docs/TNC.md).                *)
(*   NoLateAck  -- a report keyed after the hang-up retires no block the   *)
(*                 application did not get.                                *)
(*   OldAcked   -- it still names every block the application got: the    *)
(*                 owed ack of car_owes_ack, not lost by the rule.         *)
(*   StopSafe   -- a sender that stopped on it knows of every block the    *)
(*                 application got: stopping leaves none in doubt.         *)
(*   Ends       -- the session ends whatever the sender still holds: the   *)
(*                 DISCONNECT does not wait for it (#795).                 *)
(* A block held out of order may have been acknowledged before the hang-up *)
(* and then never read.  The one missing below it keeps BUFFER above 0.    *)
EXTENDS Naturals, FiniteSets
CONSTANTS N, Mutant  \* "none", or one rule broken:
                     \*   "take": blocks are taken in and reported after the
                     \*           hang-up too (up to 1.9.29)
                     \*   "held": no block is taken in, but one held out of
                     \*           order at the hang-up is still reported
                     \*   "mute": nothing at all is reported after it
                     \*   "wait": the DISCONNECT waits for the sender's data
VARIABLES have,   \* blocks the receiver holds whole
          read,   \* blocks 1..read reached the application
          hung, ended,
          rep,    \* the report on the air: [on, late, blks]
          conf,   \* blocks the sender has retired
          stop,   \* the sender heard that the application is gone
          bad     \* ghost: a late report retired a block nobody read
vars == <<have, read, hung, ended, rep, conf, stop, bad>>
B == 1 .. N
None == [on |-> FALSE, late |-> FALSE, blks |-> {}]
Run(h) == CHOOSE k \in 0 .. N : (1 .. k) \subseteq h /\ (k = N \/ k + 1 \notin h)

Init == have = {} /\ read = 0 /\ hung = FALSE /\ ended = FALSE
        /\ rep = None /\ conf = {} /\ stop = FALSE /\ bad = FALSE

\* A block arrives whole.  A lost one is this step not taken.
Block(b) == /\ ~ended /\ ~stop /\ b \notin conf /\ b \notin have
            /\ ~hung \/ Mutant \in {"take", "wait"}
            /\ have' = have \cup {b}
            /\ read' = IF hung THEN read ELSE Run(have')
            /\ UNCHANGED <<hung, ended, rep, conf, stop, bad>>
HangUp == ~hung /\ hung' = TRUE /\ UNCHANGED <<have, read, ended, rep, conf, stop, bad>>
Named == IF ~hung \/ Mutant \in {"take", "held", "wait"} THEN have
         ELSE IF Mutant = "mute" THEN {} ELSE 1 .. read
Report == /\ ~ended /\ ~rep.on
          /\ rep' = [on |-> TRUE, late |-> hung, blks |-> Named]
          /\ UNCHANGED <<have, read, hung, ended, conf, stop, bad>>
Lose == rep.on /\ rep' = None /\ UNCHANGED <<have, read, hung, ended, conf, stop, bad>>
Hear == /\ rep.on /\ rep' = None
        /\ conf' = conf \cup rep.blks /\ stop' = (stop \/ rep.late)
        /\ bad' = (bad \/ (rep.late /\ \E b \in rep.blks \ conf : b > read))
        /\ UNCHANGED <<have, read, hung, ended>>
End == /\ hung /\ ~ended /\ (Mutant = "wait" => have = B)
       /\ ended' = TRUE /\ UNCHANGED <<have, read, hung, rep, conf, stop, bad>>
Next == (\E b \in B : Block(b)) \/ HangUp \/ Report \/ Lose \/ Hear \/ End
Spec == Init /\ [][Next]_vars /\ WF_vars(End)

BufferZero == conf = B => read = N
NoLateAck == ~bad
OldAcked == rep.on /\ rep.late => (1 .. read) \subseteq rep.blks
StopSafe == stop => (1 .. read) \subseteq conf
Ends == hung ~> ended
=============================================================================
