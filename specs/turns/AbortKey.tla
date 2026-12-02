------------------------------ MODULE AbortKey --------------------------------
(***************************************************************************)
(* The callee's out-of-turn DISCONNECT (ABORT, abort_must_key in          *)
(* arq_fsm.c): no slot of the caller's came by the host's key-by time, so *)
(* S keys it on a clear channel -- not over a keydown of the caller's,    *)
(* which a half-duplex caller cannot hear it through, and it is not       *)
(* retried.  S keys when the channel is *provably* clear                  *)
(* (channel_provably_clear): no decoder holds a sync                      *)
(* (peer_is_transmitting), the openings nothing senses are past           *)
(* (channel_clear_at), and one whole keydown of M's has gone by since the *)
(* last activity -- S's keydown's end, or the unsync of the round S heard *)
(* (last_rx_unsync_ms, arq.c's 1->0 edge of the modem's sync reports).    *)
(*                                                                         *)
(* Time 0 is the end of S's last keydown, which asked M for a round on a  *)
(* rung ("ofdm", any waveform a decoder syncs on, MFSK included; "psk",   *)
(* none: the PSK decoder finds a frame once it has ended, modem_psk.c) or *)
(* for nothing.  M answers it, if it heard it, within the reply window,   *)
(* Tg..Tg+W (the turn rules: specs/turns/CarouselTurns.tla), with that    *)
(* round or with control (sensed); or keys nothing.  A sensed keydown is  *)
(* seen Acq after it starts, and S's decoder drops it at its end: the     *)
(* unsync (arq.c).  A round lasts at most R (s_round_ms of the rung and   *)
(* size asked for).  S hears nothing of M's further keydowns: this is the *)
(* floor, where M keys on its own timer, unasked, and nothing senses it   *)
(* -- #662's case, MFSK2K included.                                       *)
(*                                                                         *)
(* M's keydown may open with the short control frame (ctl_mode: M hears  *)
(* S well, by the reading S reports), unsensed too, and C long with the   *)
(* gap after it; then the round, or nothing more ("ctl": the short frame  *)
(* alone).  S knows whether M may (hears: S's reading of M, within a      *)
(* margin of the gate, car_unsensed_round_ms); M opens so only then.      *)
(*                                                                         *)
(* M's idle-timer keydown (m2), after the one its answer window owed: it  *)
(* comes one exchange of M's past its last activity -- the end of its     *)
(* keydown, or the reply window it owed S if it keyed nothing -- and the  *)
(* exchange is at least the round it may invite (Rm), S's decode of it    *)
(* (Acq), a control frame of S's (C), and the guards (2*Tg): the slot     *)
(* period, slot_period in datalink_arq/carousel.c, without its decode of  *)
(* S's frame.  The turn rules are what space M's keydowns; this model     *)
(* takes that spacing as given (CarouselTurns derives it).                *)
(*                                                                         *)
(* channel_clear_at: the reply window and the acquisition (Tg+W+Acq),     *)
(* for a round asked for on a PSK rung that round's length too, and the   *)
(* short frame's C where M may open with it and the session is not idle   *)
(* (car_unsensed_round_ms).                                               *)
(*                                                                         *)
(* S's release: the blind bound -- one keydown of M's (Rm) plus the guard *)
(* past S's own keydown's end (time 0), had M keyed within that silence a *)
(* decoder would have locked it and the unsync would say so -- or the     *)
(* moment the turn rules give: one guard past the unsync of the round S   *)
(* heard, M then listening for S's reply before it may key again.  The    *)
(* DISCONNECT keys there when it fits that window: Ld = 2 against W = 2,  *)
(* one copy; two copies (Ld = 2*C) do not fit and take the blind bound    *)
(* -- the code drops to one copy past the key-by.  That the release       *)
(* clears M's idle-timer keydown too rests on M's spacing: its next       *)
(* keydown waits out the exchange, and the exchange is at least the       *)
(* release bound past the same activity -- what the model checks.         *)
(*                                                                        *)
(* Safety: S's DISCONNECT never meets a keydown of M's (NoOverlap).       *)
(* Mutant "pskblind": no PSK term (#628 before review; the sim keyed 2.8 s *)
(* into a PSK3 round at -1 dB).  Mutant "pskcblind": no short-frame term  *)
(* (#629 before review; the sim keyed over the caller in 4-12 of 60       *)
(* ABORT moments at 3-12 dB).  Mutant "pskcpoll": the short-frame term   *)
(* only after a poll for a round (poll_n > 0), as the PSK term is: M's    *)
(* answer to a round of S's, or to a poll for nothing while S still has   *)
(* data, can open with the short frame too.  With the silence rule the    *)
(* short-frame term no longer decides here (the silence bound is longer), *)
(* so the mutant no longer violates -- the sim carries it.                *)
(* Mutant "stalesync": no silence rule -- S keys on ClearAt alone, the    *)
(* rule before #662, whose lock was the previous round's.  Violates       *)
(* NoOverlap: M's idle-timer keydown begins inside S's DISCONNECT.        *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Tg, W, Acq, R, C, Ld, H, Mutant

Asks  == {"ofdm", "psk", "nothing"}

VARIABLES t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, unsync, sKey
vars == <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, unsync, sKey>>

None == H + 1                       \* not keyed (yet)

Rm == R + C                         \* the longest keydown M can make
Exch == Rm + Acq + C + 2 * Tg       \* M's exchange: the round it may invite,
                                    \* S's decode of it, a control frame of
                                    \* S's, and the guards

TypeOK == /\ t \in 0..H
          /\ asked \in Asks
          /\ idle \in BOOLEAN
          /\ hears \in BOOLEAN
          /\ front \in {0, C}
          /\ mKind \in {"ofdm", "psk", "ctl", "none"}
          /\ mLen \in 1..R
          /\ mStart \in 0..H \cup {None}
          /\ m2Kind \in {"ofdm", "psk", "ctl", "none"}
          /\ m2Len \in 1..R
          /\ m2Start \in 0..H \cup {None}
          /\ unsync \in 0..H \cup {None}
          /\ sKey \in 0..H \cup {None}

\* What M answers with: the round asked for, control, or nothing (it lost
\* the poll, or has nothing to say in time); behind the short frame, or the
\* short frame alone.
Answers(a, f) == (IF a = "psk" THEN {"psk", "ofdm", "none"} ELSE {"ofdm", "none"})
                 \cup (IF f > 0 THEN {"ctl"} ELSE {})

Init == /\ t = 0
        /\ asked \in Asks
        /\ idle \in (IF asked = "nothing" THEN BOOLEAN ELSE {FALSE})
        /\ hears \in BOOLEAN
        /\ front \in (IF hears THEN {0, C} ELSE {0})
        /\ mKind \in (IF idle THEN {"none"} ELSE Answers(asked, front))
        /\ mLen \in 1..R
        /\ mStart = None
        /\ m2Kind \in {"ofdm", "psk", "ctl", "none"}
        /\ m2Len \in 1..R
        /\ m2Start = None
        /\ unsync = None
        /\ sKey = None

\* M's keydown ends at MEnd: the short frame, then the round.
MEnd == mStart + front + (IF mKind = "ctl" THEN 0 ELSE mLen)
M2End == m2Start + front + (IF m2Kind = "ctl" THEN 0 ELSE m2Len)

\* The unsync S's decoder stamps for a keydown it held: at the keydown's
\* end.  A keydown M opens unsensed ("psk", "ctl", or the plain control
\* frame) raises nothing -- at the floor nothing is sensed at all.
M1Unsync == IF mStart # None /\ mKind = "ofdm" THEN MEnd ELSE None

ClearAt == Tg + W + Acq + (IF asked = "psk" /\ Mutant # "pskblind" THEN R ELSE 0)
                        + (IF hears /\ ~idle /\ Mutant # "pskcblind"
                              /\ ~(Mutant = "pskcpoll" /\ asked = "nothing") THEN C ELSE 0)

\* S's silence rule: one whole keydown of M's (Rm) plus the guard, past the
\* last activity -- time 0 (S's keydown's end) or the unsync of the round S
\* heard, whichever is later.  Mutant "stalesync" is the rule this
\* replaces: S keys on ClearAt alone, whose lock was the previous round's.
\* S's release: the blind bound past a keydown of M's since S's own (time
\* 0), or -- the moment the turn rules give -- one guard past the unsync
\* of the round S heard: M then listens for S's reply before it may key
\* again, and the DISCONNECT keys there when it fits (see the header).
\* Mutant "stalesync" is the rule this replaces: S keys on ClearAt alone,
\* whose lock was the previous round's.
Silence == (IF unsync = None THEN Rm ELSE unsync) + Tg
Bound  == IF ClearAt > Silence THEN ClearAt ELSE Silence

\* S's decoder held sync at tt: the FSM's Sensed, at an arbitrary time.
SensedAt(tt) == mStart # None /\ mKind = "ofdm"
              /\ mStart + front + Acq <= tt /\ tt < MEnd

\* S keys at its first opportunity, as the FSM's defer loop does: at the
\* bound, unless a decoder holds sync there, then at the first tick after a
\* held sync ends.  Mutant "stalesync" is the rule this replaces, whose
\* defer loop keyed at any tick its (wrong) clear time had passed.
SKey == /\ sKey = None
        /\ ~SensedAt(t)
        /\ IF Mutant = "stalesync"
           THEN t >= ClearAt
           ELSE (\/ t = Bound
                 \/ /\ t > Bound
                    /\ t - 1 >= Bound
                    /\ SensedAt(t - 1))
        /\ sKey' = t
        /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, unsync>>

MKey == /\ mStart = None /\ mKind # "none" /\ t >= Tg /\ t <= Tg + W
        /\ mStart' = t
        /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, m2Kind, m2Len, m2Start, unsync, sKey>>

\* M's idle-timer keydown: one exchange past its last activity -- the end
\* of the keydown its answer window owed, or that window's end if it keyed
\* nothing.
M2Anchor == IF mKind # "none" THEN MEnd ELSE Tg + W
M2Key == /\ m2Start = None /\ m2Kind # "none"
         /\ t >= M2Anchor + Exch
         /\ m2Start' = t
         /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, unsync, sKey>>

\* Time passes; the unsync of M's keydown is stamped at its end.
Tick == /\ t < H
        /\ ~(mStart = None /\ mKind # "none" /\ t = Tg + W)
        /\ t' = t + 1
        /\ unsync' = IF M1Unsync # None /\ t = M1Unsync THEN M1Unsync ELSE unsync
        /\ UNCHANGED <<asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, sKey>>

Next == MKey \/ SKey \/ M2Key \/ Tick
Spec == Init /\ [][Next]_vars

Meet(a, b, c, d) == a < d /\ c < b
NoOverlap == sKey = None
           \/ ( (mStart = None \/ ~Meet(sKey, sKey + Ld, mStart, MEnd))
              /\ (m2Start = None \/ ~Meet(sKey, sKey + Ld, m2Start, M2End)) )
=============================================================================
