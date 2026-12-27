------------------------------ MODULE AbortKey --------------------------------
(***************************************************************************)
(* The callee's out-of-turn DISCONNECT (ABORT, abort_must_key in          *)
(* arq_fsm.c): no slot of the caller's came by the host's key-by time, so *)
(* S keys it on a clear channel -- not over a keydown of the caller's,    *)
(* which a half-duplex caller cannot hear it through, and it is not       *)
(* retried.  S keys when the channel is *provably* clear                  *)
(* (channel_provably_clear): no decoder holds a sync                      *)
(* (peer_is_transmitting), the openings nothing senses are past           *)
(* (channel_clear_at), and one whole keydown of M's has gone by since     *)
(* S's own keydown's end (time 0).                                        *)
(*                                                                         *)
(* Time 0 is the end of S's last keydown, which asked M for a round on a  *)
(* rung ("ofdm", any waveform a decoder syncs on, MFSK included; "psk",   *)
(* none: the PSK decoder finds a frame once it has ended, modem_psk.c) or *)
(* for nothing.  M answers it, if it heard it, within the reply window,   *)
(* Tg..Tg+W (the turn rules: specs/turns/CarouselTurns.tla), with that    *)
(* round or with control (sensed); or keys nothing.  A sensed keydown is  *)
(* seen Acq after it starts, and S's decoder drops it at its end.  A      *)
(* round lasts at most R (s_round_ms of the rung and                      *)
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
(* past S's own keydown's end (time 0): had M keyed within that silence a *)
(* decoder would have locked it, and the round it held would have ended   *)
(* with an unsync.  M's keydowns then wait out the exchange, and the      *)
(* exchange is at least the release bound past the same activity -- what  *)
(* the model checks, and what makes the release clear M's idle-timer      *)
(* keydown too.  The rule reads no unsync, and the model carries none: an *)
(* earlier draft released one guard past the unsync of the round S heard  *)
(* -- M listening for S's reply before it may key again -- which never    *)
(* fired, because the DISCONNECT does not fit the reply window, so the    *)
(* code dropped it (#662 review).                                         *)
(*                                                                        *)
(* What the proof covers: M keys one idle-timer keydown, and the ABORT    *)
(* comes before S's bound has expired, so S keys at the bound.  In the     *)
(* code S keys at the later of the bound and the key-by time              *)
(* (abort_must_key), and an ABORT can come at any moment of the session.  *)
(* Past the bound, with M's idle cycle going on unsensed, no rule of S's  *)
(* tells where M is in it: a caller that keeps re-polling is outside this *)
(* model (#700 review).                                                   *)
(* Mutant "lateabort" records that: S keys at any tick past the bound     *)
(* where it senses nothing (an ABORT after the bound), an OFDM idle       *)
(* keydown of M's is sensed from its first tick, and M does not key over  *)
(* S's DISCONNECT.  NoOverlap is violated: M's idle keydown on PSK and    *)
(* S's DISCONNECT start together, past the bound.                         *)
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
(*                                                                         *)
(* Missed bursts (#815 review).  A decoder can miss a keydown on a rung it *)
(* syncs on whole: on air (2026-12-17) neither of two MFSK floor frames    *)
(* raised sync at the callee, the first decoded.  With Miss, M's answer    *)
(* on such a rung may go unsensed (synced = FALSE), and a reply-window     *)
(* answer can run past the silence bound (it starts as late as Tg+W), so   *)
(* S keys over it.  What holds it then: S decoded the round's first frame, *)
(* which says how much of it follows (dec, a round of more than one tick;  *)
(* left in the code), and S keys no earlier than one guard past the        *)
(* keydown's end, the opening of its slot after it -- car_peer_keydown_until *)
(* in channel_clear_at.  NoOverlapSeen: never over M's answer when S       *)
(* sensed it or decoded a frame of it.  NoOverlap, with Miss, is violated: *)
(* a keydown S neither senses nor decodes anything of, nothing of S's can  *)
(* see -- the residual, recorded.  Mutant "nodecode": no hold (#815        *)
(* before the fix): NoOverlapSeen is violated.                             *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Tg, W, Acq, R, C, Ld, H, Mutant, Miss,
          Res   \* false preambles keep a reservation up all along (#846)

Asks  == {"ofdm", "psk", "nothing"}

VARIABLES t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, sKey, synced, dec
vars == <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, sKey, synced, dec>>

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
          /\ sKey \in 0..H \cup {None}
          /\ synced \in BOOLEAN
          /\ dec \in BOOLEAN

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
        /\ sKey = None
        \* With Miss, a decoder may hold no sync on M's answer at all; S may
        \* decode the round's first frame either way.
        /\ synced \in (IF Miss THEN BOOLEAN ELSE {TRUE})
        /\ dec \in BOOLEAN

\* M's keydown ends at MEnd: the short frame, then the round.
MEnd == mStart + front + (IF mKind = "ctl" THEN 0 ELSE mLen)
M2End == m2Start + front + (IF m2Kind = "ctl" THEN 0 ELSE m2Len)

ClearAt == Tg + W + Acq + (IF asked = "psk" /\ Mutant # "pskblind" THEN R ELSE 0)
                        + (IF hears /\ ~idle /\ Mutant # "pskcblind"
                              /\ ~(Mutant = "pskcpoll" /\ asked = "nothing") THEN C ELSE 0)

\* S's silence rule, as the code has it: one whole keydown of M's (Rm) plus
\* the guard, past S's own keydown's end (time 0).  Mutant "stalesync" is
\* the rule this replaces: S keys on ClearAt alone, whose lock was the
\* previous round's.
Silence == Rm + Tg
Bound  == IF ClearAt > Silence THEN ClearAt ELSE Silence

\* S's decoder held sync at tt: the FSM's Sensed, at an arbitrary time.
\* With Res, S keys past the reservation once it has outlasted a keydown of
\* M's and the guard, counted from the blind bound's end, nothing live
\* (reservation_outlasted).  Mutant "researly": past it at the bound itself.
ResBound == IF Res /\ Mutant # "researly" /\ 2 * Silence > Bound THEN 2 * Silence ELSE Bound

SensedAt(tt) == \/ /\ mStart # None /\ mKind = "ofdm" /\ synced
                   /\ mStart + front + Acq <= tt /\ tt < MEnd
                \* lateabort: S senses M's idle keydown too when it is OFDM,
                \* from its first tick (no acquisition race), so that only
                \* an unsensed idle keydown can meet the DISCONNECT.
                \/ /\ Mutant = "lateabort"
                   /\ m2Start # None /\ m2Kind = "ofdm"
                   /\ m2Start <= tt /\ tt < M2End

\* S decoded the first frame of M's round (one tick long), and it said more
\* of the round follows: S knows the keydown's end from then on.
Known == dec /\ mKind \in {"ofdm", "psk"} /\ mLen > 1
DecAt == mStart + front + 1
\* car_peer_keydown_until: one guard past the end of a keydown S decoded a
\* frame of, the opening of S's slot after it.  Mutant "nodecode": none.
Hold(tt) == IF Mutant # "nodecode" /\ Known /\ mStart # None /\ tt >= DecAt
            THEN MEnd + Tg ELSE 0
Clear(tt) == ~SensedAt(tt) /\ tt >= Hold(tt)

\* S keys at its first opportunity, as the FSM's defer loop does: at the
\* bound, unless the channel is not clear there (a decoder holds sync, or a
\* keydown S decoded a frame of is not over), then at the first tick it is.
\* Mutant "stalesync" is the rule this replaces, whose defer loop keyed at
\* any tick its (wrong) clear time had passed.
SKey == /\ sKey = None
        /\ IF Mutant = "stalesync"
           THEN ~SensedAt(t) /\ t >= ClearAt
           \* lateabort: the ABORT (or the key-by time) comes after the
           \* bound, so S keys at any tick past it where it senses nothing.
           ELSE IF Mutant = "lateabort"
           THEN ~SensedAt(t) /\ t >= Bound
           ELSE /\ t >= ResBound
                /\ Clear(t)
                /\ (t = ResBound \/ ~Clear(t - 1))
        /\ sKey' = t
        /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, synced, dec>>

MKey == /\ mStart = None /\ mKind # "none" /\ t >= Tg /\ t <= Tg + W
        /\ mStart' = t
        /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, m2Kind, m2Len, m2Start, sKey, synced, dec>>

\* M's idle-timer keydown: one exchange past its last activity -- the end
\* of the keydown its answer window owed, or that window's end if it keyed
\* nothing.
M2Anchor == IF mKind # "none" THEN MEnd ELSE Tg + W
M2Key == /\ m2Start = None /\ m2Kind # "none"
         /\ t >= M2Anchor + Exch
         \* lateabort: M hears S's DISCONNECT and does not key over it.
         /\ ~(Mutant = "lateabort" /\ sKey # None /\ sKey <= t)
         /\ m2Start' = t
         /\ UNCHANGED <<t, asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, sKey, synced, dec>>

\* Time passes.
Tick == /\ t < H
        /\ ~(mStart = None /\ mKind # "none" /\ t = Tg + W)
        /\ t' = t + 1
        /\ UNCHANGED <<asked, idle, hears, front, mKind, mLen, mStart, m2Kind, m2Len, m2Start, sKey, synced, dec>>

Next == MKey \/ SKey \/ M2Key \/ Tick
Spec == Init /\ [][Next]_vars

Meet(a, b, c, d) == a < d /\ c < b
NoOverlap == sKey = None
           \/ ( (mStart = None \/ ~Meet(sKey, sKey + Ld, mStart, MEnd))
              /\ (m2Start = None \/ ~Meet(sKey, sKey + Ld, m2Start, M2End)) )
\* ...over M's answer alone, sensed or not: what the longer wait buys.
NoOverlapAnswer == sKey = None \/ mStart = None \/ ~Meet(sKey, sKey + Ld, mStart, MEnd)
\* ...whenever S sensed M's answer or decoded a frame of it.
NoOverlapSeen == (synced \/ Known) => NoOverlap
=============================================================================
