# Several receivers: a design proposal (MIMO, receive side)

Status: **proposal, for discussion.**  Nothing here is implemented.  It
follows Rafael's review of PR #731 (receive diversity), which was put on hold
so that a second receiver is designed as one case of several antennas and
receivers rather than fixing the design by itself.  It asks for decisions at
the end; the parts of #731 it reuses are listed in "What carries over".

## Scope

N receive streams of the same channel feed one station:
- **Branch 0:** the station's own radio, on whichever audio backend it uses today.
- **Branches 1..N-1:** extra receivers, such as a second antenna on another
  SDR, a remote receiver, or a WebSDR bridged in.

The station has one transmitter.  Strictly that is SIMO (one transmitter,
several receivers); several transmitters are out of scope, and nothing here
stands in their way.  Frequency diversity (the same signal on two
frequencies) is out of scope too.

The questions to settle once for all N:
1. **Carriage and alignment:** how the streams are carried and put on one timeline.
2. **Combining:** how their copies are combined, selection first and soft combining later.
3. **What ARQ sees:** what the ARQ layer sees, and how the protocol specs cover a station that
   hears more (or other) frames than its own radio does.

## 1. Transport: RTP for every extra branch

Every extra branch is an RTP stream as Mercury's `-x rtp` backend already
speaks it, ka9q-radio style (`audioio/rtp_wire.h`): sequence numbers, sample
timestamps, and status packets on port 5006 of the same group.  The raw UDP
input of #731 (`audioio/rx_extra.c`) goes.

**Addressing.** A branch is `group[,iface][,ssrc]`, the same form as
`input_device` for `-x rtp`, plus an optional SSRC, because ka9q-radio puts
several channels on one group, told apart by SSRC.  Multicast on `lo` is the
default; on a LAN the operator names the interface.  That settles the open
port of #731: nothing listens on every interface.

**Per-stream reader.**  The RX half of the `-x rtp` backend is refactored
into a reader that runs once per stream, with its own SSRC lock, timestamp
continuity and gap fill (up to 1 s of silence, beyond that a resync, as
`RTP_MAX_GAP_SAMPLES` does today).  The main radio's `-x rtp` path then uses
the same reader.  A lost or reordered datagram costs that stretch of audio,
never the timeline after it.

**Formats.**  `-x rtp` takes PT 125 only (8 kHz mono S16BE).  For extra
branches the reader should also take what a ka9q-radio status packet
declares (`OUTPUT_SAMPRATE`, `OUTPUT_ENCODING`, `OUTPUT_CHANNELS`) and
resample to 8 kHz, as #731 does for 48 kHz.  A stream with no status falls
back to the PT table.

**GQRX and other UDP-only sources.**  GQRX does not send RTP, so a small
bridge (`utils/udp2rtp`) runs next to it: it reads GQRX's UDP audio and sends
PT-125 RTP with timestamps counted from the samples it received, plus status
packets stamped with its host's clock.  The bridge cannot recover datagrams
lost before it, so a GQRX branch keeps the estimated timing of section 2.

What we have on hand today: HERMES's radiod already sends its RX stream as
PT-125 RTP with status packets carrying `GPS_TIME` and `RTP_TIMESNAP` (seen
on a station, 239.255.72.1:5006, about two a second), and those stations
run gpsd and ntpsec.

## 2. Alignment: one timeline, from clocks where there are clocks

ARQ times its answers from a frame's age: when the peer's keydown ended, by
our reckoning.  For branch 0 that is the decode time less what the decoder
reports.  An extra branch is late by its transport delay, so its frames are
older than its decoder says.  An error in that delay moves our answer: the
turn models in #731 show that any early error breaks the slot rule, and late
errors are safe up to the caller's guard (700 ms in the model; 1.3 s on OFDM
at ms resolution).  So the error has to be bounded, and late, never early.

There are two ways to know a branch's delay.  A branch uses the clocked one
when it can and the estimated one otherwise.

**Clocked.**  A status packet pairs an RTP timestamp with the sender's
realtime clock (`GPS_TIME`; Mercury's own status packets use
`CLOCK_REALTIME` the same way).  With that, every sample of the stream has a
time, and so does the moment it reached us.  The branch's lateness is then
measured on every packet, not only on frames both receivers decoded, and a
frame's age is `now - time of its last sample`, in that common clock.  This
needs:
- Mercury to read status packets (it only sends them today);
- the sender's clock and ours to agree within a declared bound: the same
  host; GPS-disciplined hosts; or NTP on a LAN.  The bound is configuration
  (`clock_error_ms`), not a guess, and it is added to the error in the late
  direction, as the margin is now;
- branch 0 mapped to the same clock.  For radiod's RTP stream that comes from
  its status packets.  For a sound card it is the capture clock at each
  period, which is less exact, and the bound has to cover that.

A clocked branch is still checked against frames both receivers decode.  If
the two disagree by more than the bound, the branch drops to estimated, with
a warning, until they agree again.  This keeps a mis-set clock from timing
answers early.

**Estimated.**  Without a usable clock (a GQRX bridge on an unsynced host, a
sender without status packets), the delay is measured on frames both
receivers decode, and the timing rule of #731 holds:
- at least 3 measurements;
- the estimate is the lowest of them less 100 ms;
- a bound of 300 ms;
- otherwise data only, not answered;
- a warning when a measurement falls below the estimate.

This is the fallback.  It costs the gain while the delay is unknown, which
is the remote-antenna case the main radio cannot hear.

Our own transmissions are aligned the same way.  With a clocked branch, the
window to ignore on that branch is our keydown shifted by the branch's
lateness, instead of "its delay plus 0.5 s".  The content filter of #731
(every frame we send is remembered for 60 s by payload) stays whatever the
timing, since it does not depend on it.

## 3. Combining, in stages

The ARQ layer gets one stream of frames, whatever the number of branches.
Each frame carries:
- its bytes;
- its SNR;
- its age, which is either known within the bound (late, never early) or
  marked too late to answer;
- for the log only, the branch that delivered it.

Branches never reach ARQ as such.

**Stage 1, selection (now).**  Frame level: the first CRC-valid copy wins,
and later copies from any branch are dropped (the duplicate filter of #731,
`modem/rx_diversity.c`, which already takes up to 4 branches).  It needs no
alignment beyond the coarse one the filter uses to pair copies.

**Stage 2, soft combining (later, its own design).**  Audio can't simply be
added: independent receivers' SSB audio differs in LO phase and frequency
offset, so a sum is not coherent.  Combining has to happen after
demodulation, by adding each codeword's LLRs across branches before LDPC
decoding.  That needs:
- sample alignment to within a fraction of a symbol, which the clocked
  timeline gives, and for which the estimated one is not good enough;
- the decoders to expose LLRs per codeword;
- a branch's LLRs scaled by its SNR.

The stage-1 interface is shaped so that stage 2 replaces the combiner, not
ARQ: the combiner takes candidates per branch and gives out frames.

**Not from branches, for now:**
- tone patterns (ACK/NAV);
- channel-busy detection;
- link-quality feedback to ARQ: a branch does not move the mode ladder.

Each could be argued for, and each is a decision of its own.

## 4. What ARQ sees, and the specs

The contract above, an age known within a late-only bound or marked too
late, is what the turns model of #731 checks: `SDecodeX` in
`specs/turns/CarouselTurns.tla`, with an anchor error in `-EE..EL`.  N
branches add nothing to it.  The station may hear a keydown through any of
them, and the bound is the largest of theirs.  A branch that appears or
fails mid-session amounts to more decodes, or fewer, and loss is modelled
already.  So the turns model needs no change for N; one generic extra branch
stands for all.

What has not been checked is the other protocol models.  Each place where
the protocol acts on a frame's timing should get the same treatment as the
turns model: a decode through a branch, with an error in `-EE..EL` (and
`EE = EL = 0` keeping every existing configuration's results).  The
families to look at:
- `connect`: a CALL or accept heard only through a branch, which gives
  `call_too_late`;
- `teardown`;
- `ctldeaf`: a station deaf on its radio but hearing through a branch, which
  is exactly what a branch makes possible;
- `carousel`, `notices` and `rungs`: whether timing enters at all.

The result decides which frames a branch may have answered.  If a family
breaks, its frames go up as data only, as the estimated path already does.

## 5. CPU

Each branch runs a full set of decoders (control, payload, both MFSK call
listeners).  Measured on a Raspberry Pi 4 (#731):

| | listening | in a session, receiving | in a session, sending |
|---|---:|---:|---:|
| without a branch | ~25 % of a core | ~20 % | ~13.5 % |
| with one branch | ~38 % | ~31 % | ~20 % |

So one branch costs about 13 % of a core.  Two would put a listening station
at about half a core; a Pi 4 has three for user programs on a HERMES station.

Two ways to bound the cost, for the decision below:
- **A cap:** a cap on branches (`max_branches`, and refuse more).
- **On demand:** a branch keeps its audio in a ring (a few seconds) but
  decodes only when the main radio missed a frame ARQ expected: a carousel
  slot that should have held one, or a CALL listen window.  It is cheap
  while the main radio copes, but the decode comes later, and the timing rule
  then makes that frame data only more often.  It also needs ARQ to say what
  it expects, which is a new interface.

## What carries over from #731

Whatever the transport, these are kept:
- `modem/rx_diversity.c/.h`: the duplicate filter (N branches), the delay
  estimate, its range and the drop warning, and the own-frame payload memory.
  16 unit tests.
- `div_frame_age` (modem.c): the estimated-timing rule.
- The extra decoder planes with their own instance pools (modem.c), which
  run unchanged per branch.
- `specs/turns`: `EE`/`EL`, `SDecodeX`, the four configurations, and
  `tests/sim` `CAR_DIV` with the ms-resolution explorer runs.
- `utils/diversity_sweep` (the gain per mode against SNR) and the
  two-receiver harness test (`MERCURY_TEST_DIVERSITY`).  For RTP, the
  harness sends branches as RTP instead of UDP.
- `utils/diversity_cpu.py`, re-pointed at an RTP input.

These go: `audioio/rx_extra.c` (raw UDP), the `[diversity]` UDP keys, and
the open-port warning in the docs.

## A plan, in steps

Each step stands on its own and could be merged by itself:

1. **RTP branches, selection, estimated timing.**
   - Refactor the RTP reader per stream.
   - Add extra branches as RTP.
   - Port the #731 parts onto them.
   - Write `utils/udp2rtp` for GQRX.
   - Harness: branches as RTP, with injected loss and reordering.
   This is #731's function on the transport Rafael asked for.
2. **Clocks.**
   - Read status packets and map each stream to the realtime clock.
   - Add the clocked timing class with its cross-check.
   - Add `clock_error_ms`.
   - Tests: injected clock offsets, which must fall back to estimated, and a
     drift.
3. **The other specs**, as in section 4, before branch frames are answered
   in those exchanges.
4. **N > 2 and the CPU policy** of section 5.
5. **Soft combining**, a separate design once 1 and 2 are in.

## Decisions wanted

1. **Main radio.**  Branch 0 on any backend, with extras on RTP?  (The
   proposal assumes yes; requiring RTP everywhere would exclude sound-card
   stations.)
2. **Clock trust.**  A branch is clocked only when the operator declares a
   `clock_error_ms`.  Or, also automatically on the same host?
3. **Accepted formats.**  PT 125 only, or anything a status packet declares,
   resampled to 8 kHz?
4. **Tones, busy, link quality** from branches: no, for now?
5. **Soft combining:** in the plan as step 5, or out?
6. **CPU policy:** a cap, decoding on demand, or both?  And the cost Rafael
   accepts per branch on a Pi 4.
7. **Order:** steps 1 and 2 together, or step 1 alone first?  Step 1 alone
   keeps the estimated timing's limits: no answers from a branch until its
   delay is measured.
