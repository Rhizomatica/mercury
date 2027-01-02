# The carousel data plane

Mercury's connected sessions move data with an erasure-coded "carousel"
driven by the receiver (`datalink_arq/carousel.[ch]`).  It is the only data
plane: the stop-and-wait data-flow sub-FSM of 1.9.x (described in
[ARQ.md](ARQ.md)) is gone.  CALL and ACCEPT open a session, the ACCEPT is the
carousel's first poll, and a DISCONNECT ends it.
[CAROUSEL-SPEC.md](CAROUSEL-SPEC.md) specifies the protocol state by state,
from the code; this page is the overview.

The connect frames of Mercury 2.0 have their own packet type (see Wire
formats).  1.9.x stations do not connect to this one in either direction:
each drops the other's CALL and ACCEPT.  A 1.9.x CALL addressed to this
station is logged ("from another protocol version") and not answered.

## How it works

**Blocks and pieces.**  The application's bytes are cut into blocks of up to
96 pieces, Reed-Solomon coded over GF(256)
(`datalink_arq/rs_erasure.c`, systematic Cauchy: pieces 0..K-1 are the data,
any K of the pieces rebuild the block).  One piece size serves the whole
session and fits every mode, so a block is never re-encoded when the mode
changes: 23 bytes when the caller's rounds start on the floor (the ACCEPT
names rung 0, or says the callee is control-deaf, so both ends know it), 24
otherwise.  An MFSK frame (98 bytes, 6 of headers) carries 4 pieces of 23
(92 bytes) where it carried 3 of 24 (72); the DATAC rungs carry 4 % less at
23, so a session that starts higher keeps 24.  Up to 8 blocks are open at
once.

**The receiver drives.**  The modem runs a control decoder (DATAC16) and one
payload decoder bound to the mode it expects; nothing on the air says which
mode a burst is in.  So the receiver chooses the mode, and it is also the
side that sees what arrives.  Per direction:

- the receiver sends a POLL in DATAC16: the window base, what each open block
  still needs, and "send me up to N frames in mode M";
- the sender answers with a round -- one keydown of up to N separate bursts,
  each its own preamble, frame and postamble -- and keys only when polled;
- every frame says how many follow, so the receiver knows when the round ends
  and polls again.  No sequence numbers, no per-frame ACKs.

**Control to a control-deaf station.**  To a station that hears it below the
control mode, the peer sends its control on the MFSK floor (`ctl_on_floor`),
which only the payload decoder reads.  While a deaf callee's decoder is on a
rung instead, as its last answer asked, the caller sends its control there,
behind the same mark byte (`s_prev_lv` on the caller, `my_ctl_mode`), until it sends a round
or a keydown of its goes unanswered.

**The short control frame.**  A control frame (POLL, HANDOVER, STATUS) goes
on the short control frame (`PSKC`, 1.42 s, the same 14 bytes) instead of
DATAC16 (3.30 s) at BW2300 or BW2750 when the peer says it hears me at
`ARQ_SNR_MIN_CTL_FAST_DB` (3 dB) or more (`ctl_mode`, as the floor's choice
in `ctl_on_floor`).  The control decoder hears both (`modem_ctl.c`), so
nothing on the air says which comes, and the peer's slots stay sized for
DATAC16.  The connect stays on DATAC16.  In the Go harness (8 kB, white
noise and CCIR Moderate at 5/10/15 dB, 3 seeds) sessions took 0.865 of the
time, 17 of 18 faster; in the sim matrix 0.952, faster from 5 dB up and on
NVIS, unchanged at the weak end, where control stays on DATAC16.

The caller can also answer the callee's M_END with a first DISCONNECT
on PSKC if it has a retry left and no outstanding data from the peer.
This needs the carousel's estimates in both directions within 30 s,
at least 6 dB, with control off the floor.  As for the data rungs
(#501), a control reading while data is recent does not update the
local estimate or its age.  A sudden fade can therefore cost a retry.
The short frame keeps the plain CRC, the reply window and the usual
guards.  If it goes unanswered the retry uses the ordinary control
mode.  ABORT and LISTEN OFF still cancel further tries: the caller's
own hang-up, without M_END from the peer, must therefore use the
ordinary mode from the start.  The callee, a lost session and a
one-shot disconnect keep their old modes.

At BW500, PSKC is too wide.  A strong data signal need not mean that
DATAC16 gets through.  If the callee is still heard but its answers are
missing, the caller can ask for MFSK control even at a high SNR.  A recent
DATAC16 control decode buys it more retries first.  Once set, the 60 s
loss hold does not end on a strong reading at BW500: the MFSK answer
itself would otherwise put control straight back on the failing mode.
See `ctl_deaf` in [CAROUSEL-SPEC.md](CAROUSEL-SPEC.md).

**Only the receiver keeps a round timer.**  It polls again when the round's
window closes, or when the sender's carrier drops if it heard the carrier.
A round that brought nothing is repeated once unscored, keeping its poll id,
on a rung that has already delivered in the session (the poll may have been
lost); otherwise the silence is scored against the mode.

**Link adaptation**, run by the receiver on what it received: the rung with
the best measured goodput (raw rate times delivered fraction); probes only of
rungs that could beat it; a rung's round is capped at one frame more than it
recently delivered; 4 frames lost in a row is a dead verdict (2 near the rung's
SNR threshold, or once two rounds in a row brought nothing of the peer at all),
re-probed after 60 s, doubling to 8 min.  A direction starts on the rung the connect's SNR
supports (`ARQ_SNR_MIN_*`), as a one-frame probe.  Each bandwidth has its own
ladder, in both directions (`car_set_bandwidth`; the rung on the wire maps to
the session's mode): rung 3 (DATAC3) is shared; BW500 has the
500 Hz MFSK floor, DATAC15, DATAC4 and 9-carrier top rungs (DATAN1, QAM16N1,
QAM16N2), BW2300 the 2 kHz MFSK (MFSK2K) as rung 1, the three-carrier
differential QPSK (PSK3) as rung 2 and DATAC1, DATAC17,
QAM16C2 and the 64-QAM QAM64C2 on 36 carriers (inside a 300-2700 Hz
transmit passband), BW2750 the same rungs 1 and 2, DATAC1 and 44-carrier
DATAC17W, QAM16C2W and QAM64C2W.  BW500 has no rung 7 ([MODES.md](MODES.md)).
A receiver asks for rung 7 only with `[arq] rung7` on (off by default); the
sender's cap is the session's top either way, so a station with it off still
sends rung 7 to a peer that asks.

**The BW500 floor.**  A BW500 session's rung 0 is the 500 Hz MFSK (`MFSK500`,
mode 103): the same 98-byte frame on 32 tones 15.6 Hz apart, 80 ms symbols,
26.2 s on the air, centred on 1500 Hz.  A station at BW500 may sit behind a
500 Hz filter, which no 1 kHz MFSK passes (sim and on air).  Per bit the two
floors reach equally far on AWGN -- the narrow one's 3 dB lower threshold
(90 % at −14.1 dB SNR3k against −11.1) is its doubled airtime -- the 1 kHz
one further on flutter, and in half the keydown, so wider sessions keep it.
Everything at the floor follows the session's floor: data rounds, control
to a control-deaf peer, the session's DISCONNECT, ACK/BREAK patterns and
NAV headers (`arq_floor_mode`, `car_set_floor_mode`,
`mfsk_pattern_set_geometry`).  A caller escalates its CALLs to the floor of
its own bandwidth, and a listening station decodes both floors, its own and
the other: stations are configured apart (on air, #442: a BW2750 caller and
a BW500 listener; its four MFSK CALLs went unheard, and the session came up
on a DATAC16 CALL 217 s in).  The callee answers on the CALL's floor, where
the caller listens, and the session then runs at the lower bandwidth, on
its floor.  A BW500 station still hears a 2300 caller's 1 kHz CALLs only
through a filter wide enough for them; the narrow CALL passes any filter.
**The deep floor.**  A caller wider than 500 Hz (BW2300, BW2750) also calls
on the 500 Hz MFSK: after its fast CALLs its rotation is the floor and then
the 500 Hz MFSK twice (`arq_call_carrier`), so at the default `RETRIES` its
fourth and fifth CALLs are the narrow ones, about 77 s and 141 s in, each
waiting that carrier's call interval (37.5 s) for the answer.  In the
connect sim (60 seeds) this connected wherever the old rotation did, as fast,
and under fading also at −13/−14/−15 dB in 59/56/49 runs, against 23/8/3;
a third control-mode CALL in the rotation added nothing.  Every listener
decodes it, and the callee answers there.  A session connected on it keeps
the 500 Hz MFSK as its floor at both ends (the caller from the ACCEPT's
carrier, the callee from its own: `session_floor_mode`), under its
bandwidth's other rungs: only rung 0 changes, so the wire, the rung modes
and the piece sizes are those of its bandwidth (`car_set_bandwidth`).  This
is the fringe the 1 kHz floor does not reach: in the Go harness (256 B) a
BW2300 session never connected at −15 dB on white noise or −13 dB under
CCIR Moderate, a BW500 one completed down to −17 and −14 dB.  The callee
answers a later repeat on the control mode on its bandwidth's floor, as
before (`accept_carrier`).  A station at 500 Hz has that floor already.  An
MFSK-only station (`arq:mfsk_tx_only`) has no control-mode CALLs: a wide
one calls on the floor and the 500 Hz MFSK twice from its first CALL (it is
the station the deep floor is for), a 500 Hz one on its floor.
A floor keydown holds one frame (`MAX_KEYDOWN_MS` 30 s).  The narrow floor's
decoder searches at 2 kHz and reads the payload at 8 kHz, so it costs less
than the 1 kHz one (0.34 % against 0.5-0.6 % of an x86 core; a listening
station runs both) and a decode about 0.25 s longer on a Pi 4 (0.4 s
against 0.16 s), inside the floor's 4.5 s decode allowance.

**The turn.**  The receiver takes it with a HANDOVER poll that announces its
own first round, sent in the same keydown; the peer's control decoder reads
the poll and rebinds its payload decoder in the 300 ms gap.  With both sides
holding data, the receiver takes the turn at the first round after 30 s that
completed a block, and after 45 s at the latest; its polls are trimmed to fit
the 45 s.
Open blocks are only suspended.

**Connect.**  The callee's ACCEPT names the rung the caller's first round
goes out on.  The callee binds its payload decoder to it and keys nothing
until it hears that round -- in ACCEPTING it still transmits only after a
CALL.  The caller treats its first round as an unconfirmed handover: if no
poll comes back, it repeats the round behind a handover poll, which names the
mode.

**Session.**  Carousel frames carry the session in their CRC16: the sender
XORs the CRC with a seed (a CRC16 of the session id, the callee's nonce from
the ACCEPT and both callsigns), and every decoder of the station checks
against it.  Another session's frames fail like any bad frame.  The control
decoder also admits plain frames (CALL, ACCEPT, DISCONNECT, broadcast).  HARQ
combining is off in a carousel session: consecutive frames are different
codewords.

**Integrity.**  A CRC16 passes about one corrupt frame in 65536, so every
block also ends in a 4-byte CRC-32 keyed by the seed, checked when the block
decodes.  A block that fails it, or fails to decode, or two frames that
disagree on a block's size, end the session: the stream runs ahead of the
check, so carrying on could deliver wrong data.  At the floor a BREAK pattern
can be another station's, or a detector false alarm, so it only stops the
sender sending a block: a poll retires it.  And the ACK and BREAK are
the session's own: their tone lists are derived from the seed, so another
station's patterns -- every station once sent the same two -- do not count.

**Last block at hangup.**  A final poll can be lost even when the
DISCONNECT that follows it gets through.  In a plain session a host's
normal hangup freezes a receipt for the last complete block delivered
in order before that hangup.  It goes in the DISCONNECT's six padding
bytes (layout in `arq_protocol.h`).  This does not replace the ordinary
ACK.  A repeated host DISCONNECT (including a control socket close)
can end the drain early but keeps that first snapshot.  ABORT clears it.
If the callee lingers, a reply in the caller's poll slot can repeat
the receipt; a reply to a stale ACCEPT cannot.

The receipt means delivery to the modem's receive path, not that an application
read the data.  A partial block, a failed session or a receive drop cannot
produce a receipt for the affected data.  Sessions using encryption do not
send or accept receipts.

The connected peer can retire its sole remaining open block if it is
the last one opened, enough pieces went out and the receipt matches the
direction, one-based block number and session-dependent block check.
Unopened bytes still count as unconfirmed.  Receipts stop after 4095
blocks per direction instead of wrapping.  Older senders leave zero
padding and older readers ignore these bytes.  The receipt does not
authenticate a DISCONNECT or change how the session itself is identified.

**Carrier sense and the NAV header.**  A station is "on the air" to its
peer when one of the peer's decoders syncs on it.  In a deep fade, or on a
rung the peer's payload decoder is not bound to, neither does, and the peer
keyed over it.  So below 0 dB (as a station hears its peer: the path is
reciprocal) every keydown opens with a NAV header: a 0.64 s pattern whose
tone list says how long the keydown lasts, in 12 classes from 2 s to 32 s.
The peer holds the channel for that long, whether or not it can decode a
frame of it; patterns are detected down to about −14 dB SNR3k on AWGN, where
DATAC16 frames stop near −10 dB (`utils/pattern_probe`).  The detector
(one FFT per 5 ms step, all lists scored by lookup) runs throughout a
session, for about 1 % of an x86 core.  `MERCURY_NAV=0` turns headers off.

A *reservation* holds the caller's planned keydown for at most one
keydown's length with its guard (`CARRIER_HOLD_MAX_MS`, 30.7 s); then it
keys.  A reservation is a caught preamble (its frame's airtime, 26.2 s on
MFSK500) or a NAV header (its keydown), and each false one renews it: on air
(N3JXB-VE4KLM, 2026-11-16) QRM that kept looking like a frame's start held
the caller 116 s, and the lost-peer watchdog ended the session.  The callee
keys only in its slots, which the caller keeps clear of without carrier
sense (`docs/CAROUSEL-TURNS.md`), so a reservation nothing live renews past
that is not the peer.  A live sign -- a decoder in sync, the busy detector --
holds the caller as long as it lasts: Mercury does not key over a signal it
senses, only into a gap of one.

## Wire formats

DATA, in a payload mode, filling the frame:

| bytes | field |
|---|---|
| 0 | frames left in the round (4 bits), data not yet cut into blocks (1), the start rung for the peer (3) |
| 1 | poll id (4), highest block opened, mod 16 (4) |
| then per block | 4 bytes: block id mod 16 (4), K-1 (7), piece count (6), first piece index (8), pad bytes in the last data piece (5); then the pieces, consecutive indices mod 256 |

A block is the application's bytes and then its 4-byte check: CRC-32 of the
seed (4 bytes), the block's id and K, and those bytes.

In a session that negotiated compression (`[compression]`, below), a block
carries a tag byte first: 1 for a payload compressed with PPMd7 (`car_comp.h`),
0 for one stored as it came (the compression did not pay for itself).  The tag
is inside the check, and the segment header has no bit to give (its last two
bits are the first header's flags).  A stored block is the application's bytes
behind the tag.  A compressed block is a run of SEGMENTS behind the tag, each a
2-byte little-endian length and then that many bytes: a 2-byte count of the
application's bytes the segment carries and the range coder's bytes, flushed.
A segment's coded bytes fill at most 192 (`CAR_SEG_ROOM`), about 8 pieces, so a
block of 96 pieces holds a dozen.  The receiver decodes and delivers a segment
as soon as all its bytes have arrived in order, as a stored block streams: on a
weak link a block is ~60 s of airtime and a repair round after it, and a block
decoded whole left the application silent past the 120 s NNCP gives a link
(#803 review; `test_carousel_comp_streams_to_the_application`).  As stored
bytes do, a segment reaches the application ahead of its block's check; a bad
segment (a length that overruns the block, a zero length, a block ending inside
one, or one that does not decode) or a failed check ends the session.  The
segment size is the knee of a cost: restarting the range coder costs about 7
bytes a segment, so at 192 a text or an executable takes 3.4-3.7 % more wire
bytes than a flush per block (8 % at 96), and the model carrying across
segments keeps the rest.

One adaptive model per direction lives for the session, and the blocks (and the
segments within them) go through it in order, which the window already guarantees.  The sender encodes
as many of the queued bytes as fill the block's room (the model stops at the
room: no trial and no ratio estimate), so the block carries more of them the
better they compress.

Whether a block compresses is measured, not guessed.  The coder spends
-log2 p(byte | the bytes before it) bits on each byte, so the encoded length is
the data's information as the model sees it, and no estimate made beforehand
beats it.  It costs no extra CPU either: the model has to take the bytes
whichever way they go.  The block goes compressed or stored, whichever carries
more of the queued bytes, and the shorter one if they carry the same
(`car_comp_wins`).  So an archive or a picture costs the tag byte a block, a
compressible stretch in it is used at once, and there is nothing to tune.  An
encrypted session's records follow the same rule (`arq_crypto.c`).

A model cannot be un-fed, so the bytes of a stored block go through both models
all the same (`car_comp_absorb`): the sender's takes those the coder did not
reach, the receiver's takes them all.  The two stay equal, and a stored block
between compressed ones is no break (`specs/carousel/BlockForm.tla`).

POLL / HANDOVER / STATUS, in DATAC16 (14 bytes):

| byte | field |
|---|---|
| 0 | type (2), has data (1), poll id (4), control-deaf (1) |
| 1 | mode rung (3), frames asked for (4), SNR bit 0 |
| 2 | loss (4), window base mod 16 (4) |
| 3-9 | pieces each block from the base still needs, 8 x 7 bits (127: none seen) |
| 10 | the first data piece missing from the base block (255: none) |
| 11 | SNR bits 5-3 (3), handover round's rung (3), SNR bits 2-1 (2) |
| 12 | handover round's frames (4), its id (4) |
| 13 | highest block opened (4), data not yet cut (1) |

The SNR is how the frame's sender hears the peer now: 6 bits, dB + 24 from
-24 to +38 dB, 63 before any reading.  The peer starts its own direction on
the rung that SNR would start a session on (in 1.9.x the field held that
rung, fixed at connect).

CALL and ACCEPT of Mercury 2.0: 14 bytes (a DATAC16 frame), padded to the
frame on MFSK.

| byte | CALL | ACCEPT |
|---|---|---|
| 0 | framer: type CALL2, 6 (3 bits); extension: bandwidth token (2), 2.x minor revision (2, = 3), the sender transmits only MFSK (1) | the same |
| 1 | 0, session id (7; its low bit the encryption offer, 6 bits random above it) | 1, session id (7) |
| 2-3 | CRC16 of the callsign it calls | CRC16 of the caller's callsign |
| 4-5 | the caller's callsign, arithmetic-coded, to byte 13; a code that ends before byte 13 (any callsign in use: 8 bytes at most) leaves its low bit for the compression offer | CRC16 of the callsign the caller called (the callee's, primary or secondary) |
| 6-7 | | the callee's session nonce |
| 8 | | the caller's start rung (3 bits, 0-6), the callee hears the caller below the control mode (1; the rung is then the floor), the answer to the encryption offer (1), the answer to the compression offer (1), 2 bits zero |
| 9 | | the SNR the callee read the CALL at, dB + 128 (0: unknown) |
| 10-13 | | zero |

- A station takes a CALL or ACCEPT only of type CALL2, of a minor from its
  lowest to its own counted round the wrap (2.0: minor 0 only;
  `ARQ_CONNECT_MINOR_MIN`, `arq_protocol_connect_compatible`); every 1.9.x
  release drops the type.  The versions do not
  connect to each other.  A 1.9.x CALL (type CALL) for this station is
  logged ("another protocol version (Mercury 1.9.x?)") and not answered.
  Checked 2026-10-18 with the Go harness (`TestMercuryARQTransfer`,
  `MERCURY_TEST_BIN_A`/`_B`), trunk fb53e38 (protocol 3) against arch-2.0:
  either way round, the caller's six CALLs went unanswered and it gave up
  at 110 s; neither end connected.  The 2.0 callee logged each v3 CALL; the
  v3 callee dropped CALL2 without a word.
- Minor 1 took the extension's top bit for "I transmit only MFSK"
  (`arq:mfsk_tx_only`, an FSK-only radio); 1.9.20 sent minor 0 in 3 bits.
  1.9.20 reads any minor, the bit as part of it, and a station of minor 1
  reads 1.9.20's frames as minor 0, flag clear: the two connect as before.
  A station that sets the bit ignores minor 0, which would put its rounds
  on rungs it cannot send.  Its peer holds the link from it deaf to the
  control mode for good (`CAR_DEAF_MFSK_TX`): its rounds and its control on
  the floor, no OFDM probe.  It answers a CALL only where its ACCEPT goes on
  the floor (`accept_keys`): silent to a first CALL on DATAC16, it answers
  the repeat, which the caller listens for on the floor
  (specs/connect/ConnectCarrier.tla, `MfskTx`).
- Minor 2 (1.9.25) gave each bandwidth its own ladder: BW2300 rung 1 is the
  2 kHz MFSK (DATAC15 before), BW500 and BW2750 have ladders of their own,
  and an MFSK-only or deep-floor session starts on the 500 Hz MFSK; the
  QAM16C2 and DATAC17 frames changed too.  The wire carries a rung's level,
  not its mode, so a pair of minors 1 and 2 would lose every round on the
  levels they map apart.  A station of minor 2 ignores the CALLs and ACCEPTs
  of minors 0 and 1 and logs them ("from Mercury 1.9.24 or older ... the
  versions do not connect").  1.9.20-1.9.24 read any minor, so one still
  answers a 1.9.25 CALL; the 1.9.25 caller ignores that ACCEPT and gives up
  as with no answer.  This drops the minor-1 TX-MFSK-only rule above (minor
  0 is no longer connected at all).  specs/connect `SameLadder`.
- Minor 3 put the three-carrier PSK (PSK3) at rung 2 of BW2300 and BW2750,
  where DATAC4 was, and added the short control frame (PSKC), which a minor-2
  station cannot decode.  A station of minor 3 ignores minors 0-2 and logs
  them ("from a station of protocol minor N (Mercury 1.9.26 or older ...)": the
  1.9.26 release is minor 2, and a `mercuryv2` build still reading 1.9.26 is
  minor 3); 1.9.25 takes minor 2 and up, so it answers a minor-3 CALL.  The
  caller does not take that ACCEPT: it ends
  the call on it (`RX_ACCEPT_OLD`), as out of CALLs, instead of calling on
  and keeping the old callee answering (a scanning gateway answering holds
  its scanner: KG9NI -> K7EK, 2026-11-29, K7EK held 4 to 7 min a call).
  specs/connect `HearOldAccept`.  3 is the last value the two bits hold.
- 2.0 wraps the minor to 0.  A station takes the minors from its lowest up
  to its own, counted round the wrap (mod 4); with both 0, minor 0 only.
  1.9.25-1.9.27 refuse minor 0 themselves.  1.9.21-1.9.24 read any minor and
  answer a 2.0 CALL; 2.0 refuses their minor-1 ACCEPT and ends the call on
  it (`RX_ACCEPT_OLD`), and does not answer their CALLs.  1.9.20 sent minor 0
  too and reads any minor: that pair cannot be told apart and would connect
  on different ladders (specs/connect `ConnectHandshake_old20.cfg` violates
  `SameLadder`).  1.9.20 was current two days, so the risk is taken rather
  than spend a field on it.  Keeping the old rule after the wrap (any minor
  from 0 up) would take every older minor: `Mut_nowindow`.
- 1.9.x carried a 2-bit protocol version in type CALL's extension: 1 was
  1.9.18 (MFSK at 1531-2500 Hz), 2 was 1.9.19 (MFSK centred on 1500 Hz), 3
  gave a BW500 session its own floor; 3 was the last value it held.
- The encryption offer (the CALL's session id, low bit) and answer (ACCEPT
  byte 8, bit 4), `[crypto]` (docs/TNC.md, off by default): the caller
  decides the offer once per CONNECT, as it picks the session id, and the
  callee answers it once per session.  A station with encryption off sends
  both 0 and ignores them, so a pair with one end off connects in the clear.
  The offer is part of the session id, which the ACCEPT echoes, so an ACCEPT
  answers the offer of the CALLs of its id; a CONNECT that offers and one
  that does not never share an id.  specs/connect `Agree`.
- The payload compression offer (the CALL's byte 13, low bit) and answer
  (ACCEPT byte 8, bit 5), PPMd7 of order 6 and 4 MB a model, two models a
  compressing session.  As in VARA the caller decides, for both directions:
  it offers unless its program said `COMPRESSION OFF` (docs/TNC.md), once per
  CONNECT, and the callee takes whatever is offered.  `[compression] mode =
  off` keeps a station out: it offers and takes nothing.  Byte 13 is the last
  of the ten the callsign's code may fill, and that code ends itself: a
  1.9.28 callee reads the callsign, never the bit, and answers without bit 5;
  a 1.9.28 caller sends a 0 there, so it is never answered with bit 5, which
  it would refuse.  A callsign whose code reaches byte 13 offers nothing.
  The offer is not part of the session id, as the encryption's is, because a
  DISCONNECT names its session by the id alone: marked by an id of its own,
  every compressed session on a frequency would share it, and one ending
  would end the others (`specs/teardown/Foreign.cfg`; the first form of #803
  did that).  Two CONNECTs may then share an id and differ in the offer, 1 in
  63: the callee repeats the first one's answer, the caller ignores an
  ACCEPT that took an offer it did not make, and both ends still agree
  (specs/connect `AgreeZ`).  An encrypted session compresses in its
  records, each before it is sealed (`arq_crypto.h`, COMPRESSION), and its
  blocks, which then carry ciphertext, go as they are, with no tag byte; the
  handshake's prologue says the session compresses, so an offer or answer
  altered on the air ends the call before any data.  A listener learns from a
  record's length how well its text compresses, besides how much there is of
  it.  The minor stays 0.
- An ACCEPT with a reserved bit set is dropped.  The caller takes an ACCEPT
  only if its session id, its own CRC and the called station's CRC all
  match: 39 bits, and every one of them full.
- The callee answers every repeat of a session's CALL with the same ACCEPT
  (rung, nonce): the caller may have decoded any of them, so they must not
  differ.  Both ends then cut the same pieces (spec R25).
- It answers on the CALL's carrier, except a repeat on the control mode:
  that one says the caller heard none of its ACCEPTs there, and gets its
  ACCEPT on the floor -- unless the last one went there already, so that the
  control mode gets a second chance.  The caller listens on the floor from
  its first repeat on, and its next CALL is due one call interval of the
  carrier the ACCEPT may come on (`call_interval_s`): after a repeat on the
  control mode, the floor's 24 s, not the control mode's 8 s, which keyed it
  over a 13.5 s floor ACCEPT no decoder had caught (on air, KG9NI calling
  K7EK, 2026-11-10: 5 of 6, 3.7-4.9 s of each; sim, half duplex, no carrier
  sense, asym:-4:-9, 20 seeds: connect 89.9 -> 28.9 s, 38 collisions -> 0;
  with both fast paths dead, cliff:-9, 51.5 -> 67.5 s).  Its next CALL also
  waits while one of its decoders is on a frame arriving (not the energy
  busy detector), and after such a wait until `ARQ_CALL_DECODE_WAIT_MS` (5 s)
  past the frame's end, so an ACCEPT decodes before a CALL goes out.  An ACCEPT
  on the floor to a control-mode CALL does not make the caller control-deaf:
  the SNR decides.  On air (2026-10-21) an sBitx's DATAC16 CALLs reached an
  IC-7100, none of its DATAC16 ACCEPTs came back, and the MFSK CALL that
  connected cost 22 s; sim, asym:-4:-9, 60 seeds: connect 51.5 -> 30.0 s,
  the dead-forward cells unchanged, nvis (random DATAC16 loss) +9.7 s on
  the 8 seeds that lose one ACCEPT and -21..-30 s on the 2 that lose two
  (specs/connect/ConnectCarrier.tla).
- The callee answers a CALL one channel guard after it decodes it, in the
  gap the caller opened by dropping PTT.  A CALL whose gap has gone is not
  answered: one decoded later than its mode's decode bound (R4 in
  CAROUSEL-TURNS.md: 1 s OFDM, 4.5 s MFSK; the modem's backlog is the
  frame's age), or one decoded while the callee is keyed (half duplex: its
  audio came before the keydown, so the ACCEPT on the air already answers
  the caller's latest gap).  It still says the caller is there: PENDING
  again, the ACCEPT retries restart, and a first CALL still takes the callee
  to ACCEPTING.  The caller's next CALL, decoded on time, is answered.  On
  air (K7EK answering N3MEL-7, BW500, 2026-11-13 14:55) an MFSK500 CALL
  decoded 3.9 s late, while K7EK's ACCEPT to the caller's newer DATAC16 CALL
  was on the air, drew a second, 26 s ACCEPT straight after the first (1 of
  86 CALLs decoded at K7EK and KG9NI on 12-13 Nov; `call_too_late`).
  If every CALL from a caller logs "decoded too late: not answered", the
  callee's decoder is behind on every frame and the callee never answers:
  look at the `age=` of its "Decoded frame" lines (the modem's backlog, for
  example a CPU too slow for the bandwidth).  The carousel's frames would
  go unanswered by the same bound.
- The callee's callsign is not on the air in full: the caller knows whom it
  called, and the CRC confirms it.

Patterns are 16 MFSK symbols, 0.64 s: 32 tones, each symbol's tone the
list's (8 tones, repeated) plus 13 per symbol, mod 32.  The detector counts
symbols whose expected tone is the peak bin, searching +/-2 bins of offset.

| pattern | tones | detected at |
|---|---|---|
| ACK, BREAK | the session's (`mfsk_session_patterns` of the CRC seed); global ones with no session | 8 of 16 |
| NAV class k | `mfsk_nav_tones[k]`, k = 0..11: the keydown ends within `mfsk_nav_class_ms(k)` of the header's start | 9 of 16 |

Each list agrees with every other in at most 3 symbols (NAV classes with each
other in at most 4) at any time shift and up to 4 bins of frequency shift.  A
strong pattern can still cross-read as another list at a lower score: of
overlapping events only the strongest is reported.  A headed keydown: head
silence, header, 60 ms, then its bursts.

Bursts of a round are 100 ms apart (QAM16C2: 200 ms).  With no gap the
payload decoder misses bursts after the first; the gaps were measured with
`utils/burst_train_probe`.

## Measurements

The sim runs the real FSM and carousel over the same channel models as the
stop-and-wait plane it replaced (`tests/sim/README.md`); these comparisons
were made while both planes were still built in.  Both stations send 8 KB,
carrier sense on, seeds 1-20 / 21-40:

| channel | stop-and-wait | carousel |
|---|---|---|
| clean | 231 / 234 s | 128 / 126 s |
| 10 % loss | 275 / 294 s | 142 / 153 s |
| 25 % loss | 416 / 450 s | 203 / 217 s |
| cliff 3 dB | 1373 / 1380 s | 1018 / 1020 s |
| cliff 10 dB | 310 / 309 s | 251 / 248 s |
| NVIS | 0/20 complete | 3872 / 4091 s |
| fade 3 dB, 0.5 Hz | 0/20 complete | 1299 / 1324 s |
| fade 8 dB, 1 Hz | 750 / 721 s (18/20) | 538 / 504 s |
| fade 15 dB, 1 Hz | 243 / 241 s | 209 / 210 s |
| fade 25 dB, 1 Hz | 179 / 182 s | 110 / 108 s |

Every carousel run completes, with no collisions and no corruption; the
stop-and-wait plane has 35-164 collisions per 20 runs.

On the real modem -- two daemons over FIFO audio through codec2's `ch`
(`tests/integration`, `TestMercuryARQTransfer`, 8 KB one way, including the
connect; one run each, so indicative):

| channel | stop-and-wait | carousel |
|---|---|---|
| clean | 88 s | 53 s |
| AWGN 10 dB | 150 s | 118 s |
| AWGN 4 dB | 220 s | 135 s |
| ITU moderate fading, 12 dB | 149 s | 126 s |

## Tests

- `tests/test_carousel`: the carousel alone, 150 sessions over 10 channels --
  every session completes, delivers exactly what was sent, never keys over
  the peer.
- `tests/test_carousel_sim`: through the real FSM on the two-FSM sim --
  connect, transfers, loss, a peer vanishing, disconnect, and a fuzz.
- `tests/test_crc_seed`: the seeded CRC in freedv.
- `tests/modem/test_pattern_ack_detection`: the streaming detector against
  the batch one (bit-identical), session lists and NAV classes (separation,
  each heard as itself and nothing else); `utils/pattern_probe` (`wcurve`,
  `nav`, `xread`, `PATTERN_KEY`) measures curves, false alarms, cross-reads.
- `tests/test_car_explore`: the carousel under every set of up to 3 lost
  frames and 3 unsensed keydowns, every single spurious BREAK and every
  single corrupt frame; `specs/carousel/` has the TLA+ model of the block
  layer and what both have shown.
- `tests/integration`: two real daemons over FIFO audio.
  `MERCURY_TEST_BIN_A` / `MERCURY_TEST_BIN_B` run one station on another
  build, to compare builds of this protocol version:
  `MERCURY_TEST_BIN_B=/path/to/mercury go test -run '^TestMercuryARQTransfer$' .`
- `tests/datalink_arq/test_arq_protocol`: `test_connect_v1_call`,
  `test_connect_v1_accept`, `test_connect_other_version_refused`.
- `utils/onair_logs.py`: one on-air run from the two stations' journals --
  how rounds were answered, the rungs used, and any overlapping keydowns.
- `tests/carousel_bench` (the carousel alone), `tests/ab_bench` (under the
  full FSM): the throughput matrix.
