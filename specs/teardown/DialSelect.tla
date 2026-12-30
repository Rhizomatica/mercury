---------------------------- MODULE DialSelect -----------------------------
\* Up to four CONNECT attempts, alternating another station and this
\* one. The host sees the link come up after 'limit' attempts. Earlier
\* dials got OK, but 1 and 3 lose at dispatch (local refusal or the
\* wrong peer won the race). Later commands get WRONG, with no new ID.
\* Model one bus slot, one held piece, one writer and one ring slot.
\* An optional end after the last dial invalidates any remaining work.
EXTENDS Naturals, Sequences, FiniteSets
CONSTANT Mutant
VARIABLES tries, limit, reply, incoming, refused, sent, handled, floor, n, bus, held, writer,
          ready, ring, refs, lost, leaked
host == <<tries, limit, reply>>
vars == <<host, incoming, refused, sent, handled, floor, n, bus, held, writer,
          ready, ring, refs, lost, leaked>>

\* The write at position i follows After[i] CONNECT attempts.
\* An attempt after CONNECTED leaves the same ID on the data port.
After == <<0,1,1,2,2,3,4>>
Tag(i) == IF After[i] > limit THEN limit ELSE After[i]
Refused == {1,3}
IDs == 0..4
Full == n = Len(After)
Ended == floor = 5
Live(i) == ~Ended /\ Tag(i) \notin Refused /\ (~incoming \/ Tag(i) >= 2)
Add(r,id) == [r EXCEPT ![id] = @ + 1]
Free(r,id) == [r EXCEPT ![id] = IF @ > 0 THEN @ - 1 ELSE 0]
Retired(id) ==
    \/ id < floor
    \/ id = handled /\ refused
    \/ id < handled /\ refs[id] > 0 /\ Mutant # "forget"

Init ==
    /\ tries = 0 /\ limit \in IDs /\ reply = "none"
    /\ incoming = FALSE /\ refused = FALSE
    /\ sent = 0 /\ handled = 0 /\ floor = 0 /\ n = 0
    /\ bus = 0 /\ held = 0 /\ writer = 0 /\ ready = FALSE /\ ring = 0
    /\ refs = [i \in IDs |-> 0] /\ lost = FALSE /\ leaked = FALSE

Connect ==
    /\ tries < 4 /\ IF Full THEN TRUE ELSE After[n+1] > tries
    /\ tries' = tries + 1
    /\ reply' = IF tries < limit \/ Mutant = "ok" THEN "OK" ELSE "WRONG"
    /\ sent' = IF tries < limit THEN sent + 1 ELSE sent
    /\ UNCHANGED <<limit, incoming, refused, handled, floor, n, bus, held, writer,
                   ready, ring, refs, lost, leaked>>

Dispatch ==
    /\ handled < sent
    /\ Mutant # "block" \/ writer = 0
    /\ LET id == handled + 1
       IN /\ handled' = id
          /\ refused' = (id \in Refused)
          /\ refs' = IF id \in Refused THEN refs
                     ELSE IF Mutant = "one" THEN Free(refs,id)
                     ELSE [refs EXCEPT ![id] = 0]
          /\ floor' = IF Mutant = "advance" /\ handled \in Refused
                      THEN id ELSE floor
    /\ UNCHANGED <<host, incoming, sent, n, bus, held, writer, ready, ring, lost,
                   leaked>>

\* The second ID belongs to an incoming call unless a CONNECT
\* for that peer is already queued. Do not decide a queued dial here.
Incoming ==
    /\ ~incoming /\ handled = 1 /\ sent \in {1,2} /\ n >= 3
    /\ tries = sent /\ limit >= 2
    /\ tries' = 2 /\ limit' = 2 /\ UNCHANGED reply
    /\ incoming' = TRUE /\ floor' = 2 /\ ring' = 0
    /\ sent' = 2 /\ handled' = IF sent = 1 THEN 2 ELSE handled
    /\ refused' = (Mutant = "sticky" /\ sent = 1)
    /\ UNCHANGED <<n, bus, held, writer, ready, refs, lost, leaked>>

Read ==
    /\ ~Full /\ After[n+1] = tries /\ held = 0
    /\ n' = n + 1
    /\ LET ok == ~Retired(sent)
       IN /\ refs' = IF ok /\ sent > handled THEN Add(refs,sent) ELSE refs
          /\ bus' = IF ok /\ bus = 0 THEN n+1 ELSE bus
          /\ held' = IF ok /\ bus # 0 THEN n+1 ELSE 0
          /\ lost' = (lost \/ (~ok /\ Live(n+1)))
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, writer, ready,
                   ring, leaked>>

Retry ==
    /\ held # 0
    /\ LET id == Tag(held)
           drop == Retired(id)
       IN /\ bus = 0 \/ drop
          /\ bus' = IF drop THEN bus ELSE held
          /\ refs' = IF drop THEN Free(refs,id) ELSE refs
          /\ lost' = (lost \/ (drop /\ Live(held)))
    /\ held' = 0
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, writer, ready,
                   ring, leaked>>

\* Explicitly abandoned writes are not delivery obligations.
Abandon ==
    /\ held # 0 /\ held' = 0
    /\ refs' = IF Mutant = "abandon" THEN refs ELSE Free(refs,Tag(held))
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, bus, writer,
                   ready, ring, lost, leaked>>

Take ==
    /\ bus # 0 /\ writer = 0 /\ writer' = bus /\ bus' = 0
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, held, ready,
                   ring, refs, lost, leaked>>

Decide ==
    /\ writer # 0 /\ ~ready
    /\ LET id == Tag(writer)
           drop == Retired(id)
       IN /\ id <= handled \/ Mutant = "early"
          /\ refs' = Free(refs,id)
          /\ ready' = ~drop
          /\ writer' = IF drop THEN 0 ELSE writer
          /\ lost' = (lost \/ (drop /\ Live(writer)))
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, bus, held,
                   ring, leaked>>

\* Space can arrive well after the verdict. Recheck the session.
Commit ==
    /\ ready /\ ring = 0
    /\ LET put == Tag(writer) >= floor \/ Mutant = "stale"
       IN /\ ring' = IF put THEN writer ELSE 0
          /\ lost' = (lost \/ (~put /\ Live(writer)))
          /\ leaked' = (leaked \/ (put /\ (~Live(writer) \/ Tag(writer) > handled)))
    /\ writer' = 0 /\ ready' = FALSE
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, bus, held,
                   refs>>

Drain ==
    /\ ring # 0 /\ ring' = 0
    /\ UNCHANGED <<host, incoming, refused, sent, handled, floor, n, bus, held,
                   writer, ready, refs, lost, leaked>>

End ==
    /\ ~Ended /\ Full /\ handled = sent /\ floor' = 5 /\ ring' = 0
    /\ UNCHANGED <<host, incoming, refused, sent, handled, n, bus, held, writer,
                   ready, refs, lost, leaked>>

Done == Ended /\ bus = 0 /\ held = 0 /\ writer = 0
Step == Connect \/ Dispatch \/ Read \/ Retry \/ Abandon \/ Take \/ Decide
        \/ Commit \/ Drain \/ End \/ Incoming
Next == Step \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

LiveReply == (tries > limit => reply = "WRONG") /\
             sent = (IF tries > limit THEN limit ELSE tries)
KeepLive == ~lost
OnlyLive == ~leaked
Pending == {bus, held, IF ready THEN 0 ELSE writer} \ {0}
Accounted ==
    \A id \in IDs :
       refs[id] = IF id > handled \/ id \in Refused
                  THEN Cardinality({i \in Pending : Tag(i) = id}) ELSE 0
Ready == Done \/ ENABLED Step
=============================================================================
