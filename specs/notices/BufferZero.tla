------------------------------ MODULE BufferZero -----------------------------
(***************************************************************************)
(* BUFFER 0 tells the host that the peer has acknowledged every byte it   *)
(* wrote (docs/TNC.md), and hosts give up their copy on it.  Here: it is  *)
(* never said, before the session's DISCONNECTED, while a byte is not     *)
(* acknowledged (#834).                                                    *)
(*                                                                         *)
(* Two threads.  The TCP reactor reports the count (tnc_send_buffer, once *)
(* a second and at the host's writes) without the session lock: it reads  *)
(* the queue, then the FSM's published count (arq_buffer_bytes_nowait),   *)
(* and anything may happen between the two.  The FSM's thread moves bytes *)
(* from the queue to the carousel, retires them, and ends the session, in *)
(* the steps the reactor can see:                                          *)
(*   a read    buffer_not_zero; the bytes leave the queue; the exact      *)
(*             count, at the end of the dispatch (set_tx_inflight)        *)
(*   an ack    the carousel's count falls (car_io_tx_confirmed)           *)
(*   the peer's DISCONNECT: the carousel's bytes are dropped, our reply   *)
(*             goes, and only then is the host told (ARQ_TD_REPLYING)     *)
(*   the notice  buffer_not_zero; arq.c drops the queue; DISCONNECTED;    *)
(*             the count to 0 as the station goes idle                    *)
(*   a failure   an encrypted session fails (arq.c, crypto_abort): the     *)
(*             count is held above 0 (arq_fsm_tx_lost), the queue is      *)
(*             dropped, and what the host writes from then on is neither  *)
(*             counted in the queue nor sent.  The teardown follows: the  *)
(*             carousel may still be acknowledged, then the notice        *)
(* The other ends (the peer lost, LISTEN OFF, our own DISCONNECT) go      *)
(* straight to the notice, from "up".                                      *)
(*                                                                         *)
(* The reactor thread also takes the host's writes, so none comes between *)
(* its two reads.  Written bytes are in the queue at once: a BUFFER 0 on  *)
(* its way as the host writes more speaks of what it wrote before, here   *)
(* as with any TNC of this kind.                                           *)
(*                                                                         *)
(* Mutants:                                                                *)
(*   "zeroed"   the published count is 0 from the peer's DISCONNECT on    *)
(*              (up to 1.9.28)                                             *)
(*   "bare"     the bytes leave the queue with no buffer_not_zero (up to  *)
(*              1.9.28)                                                    *)
(*   "ifqueued" the notice raises the count only if bytes are queued: the *)
(*              host writes one more, and it is dropped                   *)
(*   "order"    the reactor reads the published count first               *)
(*   "failed"   an encrypted session fails and the count is not held      *)
(*   "unheld"   ...it is raised, but the next exact count undoes it       *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Mutant, MaxWrite

VARIABLES
    st,       \* "up", "replying" (our answer to the peer's DISCONNECT), "idle"
    step,     \* the FSM thread inside a dispatch: "none", "read1", "read2",
              \*   "tell1", "tell2", "tell3"
    queue,    \* bytes in the application's queue
    car,      \* bytes in the carousel, unacknowledged
    pub,      \* g_tx_inflight_pub
    failed,   \* the encrypted session failed (tx_lost, ARQ_XS_FAILED)
    lost,     \* a byte of this session was dropped, unacknowledged
    told,     \* the host has this session's DISCONNECTED
    rd,       \* the reactor's first read, None when it is not reading
    false0,   \* it has said BUFFER 0 falsely
    written   \* bytes the host has written (bounds the model)

vars == <<st, step, queue, car, pub, failed, lost, told, rd, false0, written>>

None == 99

TypeOK ==
    /\ st \in {"up", "replying", "idle"}
    /\ step \in {"none", "read1", "read2", "tell1", "tell2", "tell3"}
    /\ queue \in 0..MaxWrite /\ car \in 0..MaxWrite /\ pub \in 0..MaxWrite
    /\ failed \in BOOLEAN /\ lost \in BOOLEAN /\ told \in BOOLEAN /\ false0 \in BOOLEAN
    /\ rd \in 0..MaxWrite \cup {None}
    /\ written \in 0..MaxWrite

Init ==
    /\ st = "up" /\ step = "none"
    /\ queue = 0 /\ car = 0 /\ pub = 0
    /\ failed = FALSE /\ lost = FALSE /\ told = FALSE /\ rd = None /\ false0 = FALSE
    /\ written = 0

(* The exact count, never 0 once the session failed (car_inflight_shown). *)
Shown(n) == IF n = 0 /\ failed /\ Mutant \notin {"failed", "unheld"} THEN 1 ELSE n
(* What the reactor reads as queued: a failed layer counts none. *)
Queued == IF failed THEN 0 ELSE queue

NotZero == pub' = IF Mutant # "bare" /\ pub = 0 THEN 1 ELSE pub

----------------------------------------------------------------------------
(* The reactor thread. *)

HostWrites ==
    /\ rd = None /\ ~told /\ written < MaxWrite
    /\ queue' = queue + 1 /\ written' = written + 1
    /\ UNCHANGED <<st, step, car, pub, lost, told, rd, false0, failed>>

ReadFirst ==
    /\ rd = None
    /\ rd' = IF Mutant = "order" THEN pub ELSE Queued
    /\ UNCHANGED <<st, step, queue, car, pub, lost, told, false0, written, failed>>

ReadSecond ==
    /\ rd # None
    /\ LET n == rd + (IF Mutant = "order" THEN Queued ELSE pub) IN
       false0' = (false0 \/ (n = 0 /\ ~told /\ (queue + car > 0 \/ lost)))
    /\ rd' = None
    /\ UNCHANGED <<st, step, queue, car, pub, lost, told, written, failed>>

----------------------------------------------------------------------------
(* The FSM's thread. *)

ReadStarts ==       \* session_tx_read
    /\ st = "up" /\ step = "none" /\ queue > 0 /\ ~failed
    /\ NotZero
    /\ step' = "read1"
    /\ UNCHANGED <<st, queue, car, lost, told, rd, false0, written, failed>>

BytesMove ==        \* cb_tx_read: all that is queued, or a block's worth
    /\ step = "read1"
    /\ \E n \in 1..queue : queue' = queue - n /\ car' = car + n
    /\ step' = "read2"
    /\ UNCHANGED <<st, pub, lost, told, rd, false0, written, failed>>

ReadPublished ==    \* the end of the dispatch: set_tx_inflight
    /\ step = "read2"
    /\ pub' = Shown(car)
    /\ step' = "none"
    /\ UNCHANGED <<st, queue, car, lost, told, rd, false0, written, failed>>

Acked ==            \* car_io_tx_confirmed
    /\ st = "up" /\ step = "none" /\ car > 0
    /\ \E n \in 1..car : car' = car - n /\ pub' = Shown(car - n)
    /\ UNCHANGED <<st, step, queue, lost, told, rd, false0, written, failed>>

PeerHangsUp ==      \* RX_DISCONNECT: sess_enter_td(ARQ_TD_REPLYING)
    /\ st = "up" /\ step = "none"
    /\ st' = "replying"
    /\ lost' = (lost \/ car > 0)
    /\ car' = 0
    /\ pub' = IF Mutant = "zeroed" THEN 0 ELSE pub
    /\ UNCHANGED <<step, queue, told, rd, false0, written, failed>>

SessionFails ==     \* crypto_abort, all under g_app_tx_mtx, which the queue's
                    \*   reader takes too: one step to the reactor
    /\ st = "up" /\ step = "none" /\ ~failed
    /\ failed' = TRUE
    /\ IF Mutant = "failed" THEN UNCHANGED pub ELSE NotZero
    /\ lost' = (lost \/ queue > 0)
    /\ queue' = 0
    /\ UNCHANGED <<st, step, car, told, rd, false0, written>>

NoticeStarts ==     \* notify_session_ended
    /\ st \in {"up", "replying"} /\ step = "none"
    /\ IF Mutant = "ifqueued" /\ queue = 0 THEN UNCHANGED pub ELSE NotZero
    /\ step' = "tell1"
    /\ UNCHANGED <<st, queue, car, lost, told, rd, false0, written, failed>>

QueueDropped ==     \* cb_notify_disconnected: clear_buffer
    /\ step = "tell1"
    /\ lost' = (lost \/ queue > 0)
    /\ queue' = 0
    /\ step' = "tell2"
    /\ UNCHANGED <<st, car, pub, told, rd, false0, written, failed>>

Told ==             \* arq_tnc_send_disconnected
    /\ step = "tell2"
    /\ told' = TRUE
    /\ step' = "tell3"
    /\ UNCHANGED <<st, queue, car, pub, lost, rd, false0, written, failed>>

GoesIdle ==         \* enter_idle_after_call: set_tx_inflight(NULL)
    /\ step = "tell3"
    /\ st' = "idle" /\ step' = "none"
    /\ car' = 0 /\ pub' = 0 /\ failed' = FALSE
    /\ UNCHANGED <<queue, lost, told, rd, false0, written>>

Next ==
    \/ HostWrites \/ ReadFirst \/ ReadSecond
    \/ ReadStarts \/ BytesMove \/ ReadPublished \/ Acked
    \/ PeerHangsUp \/ SessionFails \/ NoticeStarts \/ QueueDropped \/ Told \/ GoesIdle

Spec == Init /\ [][Next]_vars

----------------------------------------------------------------------------
NoFalseZero == ~false0
(* The next session starts with a count of 0. *)
CleanEnd == (st = "idle") => (pub = 0 /\ car = 0)
=============================================================================
