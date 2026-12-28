----------------------------- MODULE RxPosition ------------------------------
EXTENDS Integers, Sequences

\* modem.c: rx_thread and a single main rx_worker_thread. A position
\* names a quantum of audio, not a time on the host. A read may take
\* several quanta. valid = 0 means the reader must ignore the snapshot.
CONSTANTS Cap, Steps, Mutant
VARIABLES pos, queue, valid, resume, writing, flush,
          reader, held, stamp, backlog, validRead, success
vars == <<pos, queue, valid, resume, writing, flush,
          reader, held, stamp, backlog, validRead, success>>
producer == <<pos, queue, valid, resume, writing, flush>>
consumer == <<reader, held, stamp, backlog, validRead, success>>
Init == /\ pos = 0 /\ queue = <<>> /\ valid = 0 /\ resume = 0
        /\ writing = 0 /\ flush = FALSE /\ reader = "check" /\ held = 0
        /\ stamp = 0 /\ backlog = 0 /\ validRead = TRUE /\ success = FALSE

\* A single producer tees each chunk into both queues. For this consumer,
\* the other queue being full also suppresses publication; it cannot
\* change the position at the end of our queue.
Start == /\ writing = 0 /\ pos < Steps
         /\ valid' = IF Mutant = "torn" THEN valid ELSE 0
         /\ writing' = 1 /\ pos' = pos + 1
         /\ UNCHANGED <<queue, resume, flush, consumer>>
Write == /\ writing = 1
         /\ IF Len(queue) = Cap
            THEN /\ UNCHANGED queue
                 /\ resume' = pos + Cap
            ELSE /\ queue' = Append(queue,pos)
                 /\ UNCHANGED resume
         /\ writing' = 2
         /\ UNCHANGED <<pos, valid, flush, consumer>>
Publish == /\ writing = 2
           /\ valid' = IF (~flush \/ Mutant = "noFlush") /\
                           (pos > resume \/ (Mutant = "equal" /\ pos = resume))
                        THEN pos ELSE 0
           /\ writing' = 0
           /\ UNCHANGED <<pos, queue, resume, flush, consumer>>
\* A jump marks a break in capture; the worker, not the dispatcher,
\* consumes the request before clearing its queue. A second request can
\* arrive between Clear and Finish. Only the mutant acknowledges it late.
Reset == /\ writing = 0 /\ pos < Steps
         /\ pos' = pos + 1 /\ flush' = TRUE /\ valid' = 0
         /\ UNCHANGED <<queue, resume, writing, consumer>>
Check == /\ reader = "check"
         /\ reader' = IF flush THEN "clear" ELSE "pop"
         /\ flush' = IF Mutant = "lost" THEN flush ELSE FALSE
         /\ UNCHANGED <<queue, pos, valid, resume, writing,
                        held, stamp, backlog, validRead, success>>

Clear == /\ reader = "clear" /\ queue' = <<>> /\ reader' = "finish"
         /\ UNCHANGED <<pos, valid, resume, writing, flush,
                        held, stamp, backlog, validRead, success>>
Finish == /\ reader = "finish" /\ reader' = "check"
          /\ flush' = IF Mutant = "lost" THEN FALSE ELSE flush
          /\ UNCHANGED <<queue, pos, valid, resume, writing,
                         held, stamp, backlog, validRead, success>>

Pop == /\ reader = "pop"
       /\ \E k \in 1..Len(queue) :
            /\ held' = queue[k]
            /\ queue' = SubSeq(queue,k+1,Len(queue))
       /\ reader' = "before"
       /\ UNCHANGED <<stamp, backlog, validRead, success,
                      pos, valid, resume, writing, flush>>

Before == /\ reader = "before" /\ stamp' = valid /\ reader' = "measure"
          /\ UNCHANGED <<held, backlog, validRead, success, producer>>
Measure == /\ reader = "measure" /\ backlog' = Len(queue) /\ reader' = "after"
           /\ UNCHANGED <<held, stamp, validRead, success, producer>>
After == LET use == stamp > 0 /\ (stamp = valid \/ Mutant = "once")
         IN /\ reader = "after" /\ reader' = "check"
            /\ validRead' = (~use \/ stamp - backlog = held)
            /\ success' = (success \/ use)
            /\ held' = 0 /\ backlog' = 0 /\ stamp' = 0
            /\ UNCHANGED producer

Next == Start \/ Write \/ Publish \/ Reset \/ Check \/ Clear \/ Finish \/ Pop \/
        Before \/ Measure \/ After
Spec == Init /\ [][Next]_vars
Captured == validRead
Unused == ~success
=============================================================================
