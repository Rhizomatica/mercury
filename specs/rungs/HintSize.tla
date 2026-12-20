------------------------------ MODULE HintSize ------------------------------
(* The callee's backlog hint and the polls sized by it (my_backlog,        *)
(* short_rung, m_peer_expect in datalink_arq/carousel.c).  S has pieces    *)
(* 1..N.  M asks with a poll, which says what M has (S retires it) and      *)
(* how many frames it wants, by the hint it last heard; or takes its turn   *)
(* with a round that carries no poll, which S acks with a fresh hint.       *)
(* Rule "in" (#830): in that ack S leaves out the blocks its last round     *)
(* covered, if it also has pieces not yet opened.  A frame carries one      *)
(* piece; any frame may be lost, at most L exchanges in a row bring nothing.*)
EXTENDS Integers, FiniteSets
CONSTANTS N, L, T, Mutant
VARIABLES has, open, nxt, last, hint, dry, turns, honest
vars == <<has, open, nxt, last, hint, dry, turns, honest>>
Pieces == 1..N
Size(h) == IF h = 2 THEN 2 ELSE 1                  \* large: 2 frames; small or nothing said: 1
Class(k) == IF k = 0 THEN 0 ELSE IF k = 1 THEN 1 ELSE 2
Init == /\ has = {} /\ open = {} /\ nxt = 1 /\ last = {} /\ hint \in 0..2
        /\ dry = 0 /\ turns = 0 /\ honest = TRUE
Lowest(S, n) == {x \in S : Cardinality({y \in S : y < x}) < n}
\* M polls; S, if it heard, retires what M has and sends the pieces asked for.
Poll == /\ has # Pieces
        /\ \E heard \in BOOLEAN :
             LET o  == open \ has
                 rd == Lowest(o \cup {x \in Pieces : x >= nxt}, Size(hint))
             IN \E got \in SUBSET rd :
                /\ (dry >= L) => (heard /\ got = rd)
                /\ IF heard
                   THEN /\ open' = o \cup rd /\ last' = rd /\ has' = has \cup got
                        /\ nxt' = IF \E x \in rd : x >= nxt THEN 1 + CHOOSE x \in rd : \A y \in rd : y <= x ELSE nxt
                   ELSE got = {} /\ UNCHANGED <<open, last, has, nxt>>
                /\ dry' = IF got = {} THEN dry + 1 ELSE 0
        /\ turns' = 0 /\ UNCHANGED <<hint, honest>>
\* M's round without a poll, S's ack of it with its hint (or lost).
Turn == /\ has # Pieces /\ turns < T /\ turns' = turns + 1
        /\ LET new == N + 1 - nxt
               k   == IF (new > 0 \/ Mutant = "noguard") /\ Mutant # "old"
                      THEN new + Cardinality(open \ last) ELSE new + Cardinality(open)
           IN \/ /\ hint' = Class(k)
                 /\ honest' = (honest /\ (Class(k) = 0 => (open = {} /\ new = 0)))
              \/ UNCHANGED <<hint, honest>>
        /\ UNCHANGED <<has, open, nxt, last, dry>>
Done == has = Pieces /\ UNCHANGED vars
Next == Poll \/ Turn \/ Done
Spec == Init /\ [][Next]_vars /\ WF_vars(Poll)
Delivered == <>(has = Pieces)
NeverNone == honest                \* "nothing" is said only with nothing unretired
=============================================================================
