----------------------------- MODULE GapCursor ------------------------------
EXTENDS Naturals, FiniteSets

\* One sender block, after a poll for its first missing data piece.
\* Model the requested segment alone before the usual segment is packed.
\* The receiver may have lost any subset of the pieces sent so far.
CONSTANT Fault
K == 5
Limit == 8
VARIABLES prior, have, cursor, sent, credit, issued
vars == <<prior, have, cursor, sent, credit, issued>>
Ids == 0..(Limit-1)
Gap == CHOOSE g \in (0..(K-1) \ have) : 0..(g-1) \subseteq have
Stop == IF Gap+2 <= K THEN Gap+2 ELSE K
Run == Gap..(Stop-1)

Init ==
    /\ prior \in 0..Limit
    /\ have \in SUBSET (0..(prior-1))
    /\ Cardinality(have) < K
    /\ sent = prior
    /\ cursor \in (IF prior = Limit THEN Ids ELSE {prior})
    /\ credit = 0 /\ issued = FALSE

Emit ==
    /\ ~issued
    /\ LET advance == (cursor = sent \/ Fault = "wrap")
                       /\ Gap <= cursor /\ cursor < Stop /\ Fault # "old"
       IN /\ cursor' = IF advance THEN Stop ELSE cursor
          /\ sent' = IF advance THEN Stop ELSE sent
          /\ credit' = IF advance THEN
                         (IF Fault = "repeat" THEN Stop-Gap ELSE Stop-cursor)
                       ELSE 0
    /\ issued' = TRUE
    /\ UNCHANGED <<prior, have>>

Next == Emit \/ (issued /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars

\* Compare the implementation's counters against the set of actual IDs.
Before == 0..(prior-1)
After == IF issued THEN Before \cup Run ELSE Before
WrapSafe == prior = Limit => sent = Limit
TracksPrefix == After = 0..(sent-1) /\ (sent < Limit => cursor = sent)
FreshOnly == credit = Cardinality(After \ Before)
\* A whole round heard: a pattern can lower estimated need by this
\* credit without pretending to have received more than actually arrived.
AckBound == issued => Cardinality(have) + credit <= Cardinality(have \cup Run)
=============================================================================
