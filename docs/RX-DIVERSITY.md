# Receive diversity (discussion #532)

A second receiver -- another radio, or an SDR on the LAN such as an RTL-SDR
under GQRX -- listening on the same frequency with its own antenna.  Two
antennas a fraction of a wavelength apart, or with different patterns or
polarisations, do not fade at the same moment, so a frame lost in a fade at
one is often whole at the other.

The same setup serves a **separate receive antenna**: HF transmit antennas
go where they fit, not where the noise is lowest, while a small receive
antenna (and the SDR on it) can sit somewhere quiet, away from the house and
the transmitter.  Even without any diversity gain, frames the quieter
antenna decodes are delivered.  Two things in this version matter there (see
"What it does not do yet"): tone ACK/NAV patterns are heard on the main
radio only, and the extra receiver's delay is measured only on frames both
receivers decode.  Until it is, its frames deliver their data but are not
answered (below, "Its frames' age"), so a link the main radio does not hear
at all cannot be run through the extra receiver alone yet.

Mercury does **selection diversity**: every receiver has its own decoders, and
whichever decodes a frame first delivers it.  The copies are not soft-combined
(that needs the decoders to expose their LLRs, weighted by each receiver's
SNR; a later step, if the gain below proves itself on air).

## Setting it up

The extra receiver sends its demodulated audio to Mercury in one of two
forms, chosen by `input`.  **RTP is highly recommended**; raw UDP is kept for
senders that speak nothing else, such as GQRX.

- **`rtp`** (recommended): RTP, signed 16-bit big-endian, as a ka9q-radio
  channel sends it (and as Mercury's own `-x rtp` transport speaks).  RTP's
  sequence numbers and timestamps let Mercury put silence where a packet was
  lost, so the audio after it keeps its timing, and the extra receiver's
  delay, which ARQ's answer timing depends on, stays where it was measured.
  `rtp_ssrc` takes one sender only, and one SDR under ka9q-radio can feed
  several programs at once over multicast.
- **`udp`** (the default, for GQRX): raw PCM over UDP, signed 16-bit
  little-endian, as GQRX's UDP audio output sends it, so an RTL-SDR on a
  Raspberry Pi works as it is.  Raw UDP carries no sequence numbers or
  timestamps: a lost or late datagram goes unnoticed, the audio after it
  arrives early by as much, and its frames are timed wrong until the delay
  estimate catches up.  Use it on a quiet local link (GQRX on the same
  computer, or a wired LAN), and prefer RTP wherever there is a choice.

Either way mono or interleaved stereo (the first channel is used), at any
common rate.

### GQRX (UDP)

1. Tune GQRX to the same dial frequency and sideband (USB) as the main radio,
   with a filter at least as wide as the modes in use (2.8 kHz covers all).
   Mercury does not retune it yet: when the main radio moves, move GQRX too.
2. In GQRX's audio panel, open the network settings, set the host to the
   computer running Mercury and the port (default 7355), and switch UDP on.
3. In `mercury.ini`:

       [diversity]
       enabled = true
       udp_port = 7355
       sample_rate = 48000
       channels = 1

   `delay_ms` (default 300) is the receiver's lag behind the main radio that
   the duplicate filter assumes until it has measured it.  Mercury never
   times an answer from it (below).

### ka9q-radio (RTP)

1. Give radiod a channel on the main radio's dial frequency and sideband,
   16-bit big-endian, at a rate the resampler takes (12000 or 48000 Hz),
   sent to a multicast group; for instance a `[mercury-div]` section with
   `mode = usb`, `freq = "7m050"`, `encoding = s16be`, `samprate = 12000`
   and `data = mercury-div.local`.
2. In `mercury.ini`:

       [diversity]
       enabled = true
       input = rtp
       rtp_group = mercury-div.local
       sample_rate = 12000
       channels = 1

   `rtp_group` is the multicast group (or a unicast address), numeric or a
   name; a `.local` name needs mDNS name resolution on Mercury's computer
   (nss-mdns, as ka9q-radio itself uses).  It is resolved once, at start.
   `rtp_iface` names the interface to join the group on (empty: the
   system's choice), `rtp_port` the data port (default 5004).  When the
   group carries several channels, `rtp_ssrc` picks one (0, the default:
   the first sender heard; Mercury follows a new one only after a second of
   silence from the old).
   `sample_rate` and `channels` must match the channel's: RTP's payload
   type is logged, not checked.

Mercury does not retune the ka9q-radio channel either.

**The UDP input listens on every interface by default** (`udp_bind` empty).
Anyone who can reach that port can feed audio, and so frames, into your
ARQ sessions.  Set `udp_bind` to the address the SDR sends to, or firewall
the port.  With GQRX on the same computer as Mercury, `udp_bind = 127.0.0.1`
is enough.
The RTP input has the same exposure: anyone who can send to the group (or
the address) and port can feed it, and `rtp_ssrc` is a selector, not a
lock.  Keep the multicast on a network only your own receivers reach (the
TTL ka9q-radio uses by default keeps it on the local segment), or firewall
the port.

At start-up the log says `receive diversity ON`, then `extra receiver: audio
arriving` once packets come in, and `extra receiver: N ms behind the main
radio` (or `ahead of`, for one that decodes first) once a frame was decoded
by both.  Every ten minutes, and when Mercury stops, a line counts the
frames only the extra receiver decoded, and those it decoded first,
answered from it or data only.  Each such frame is also logged at DEBUG
(`... frame from the extra receiver first`, then `the main radio decoded it
too` if it did).

Its frames are answered only once its delay has been measured on at least
three frames both receivers decoded, and is steady (below).  Before that,
one it decodes first goes up as data only; the main radio's copy, if it
comes, is not dropped as a duplicate but delivered too, and the frame is
answered from it.  This matters with an extra receiver that is about as
fast as the main radio (ka9q-radio on the same computer): it then often
decodes first.

**Protect the SDR from your own transmitter.**  It sits near an antenna
radiating your power.  Mercury ignores the audio it hears while you transmit,
but its front end may not survive without protection (a limiter, a relay
that grounds its input during TX, or enough distance).

Linux and macOS only for now (the input is POSIX sockets); a Windows build
says so at start-up and receives on the main radio alone.  Neither does a
build whose audio belongs to a host program (`MERCURY_HOST=daemon`).

## How it works

- **The input** (`audioio/rx_extra.c`) reads the UDP or RTP stream on its own
  thread (for RTP: one sender at a time, a lost packet replaced by as much
  silence as its timestamp says, a late or repeated one dropped), takes the
  first channel, resamples it to 8 kHz with the project's rational
  resampler and buffers it.  It is not a capture device: the main audio path
  is untouched.
- **The decoders.**  The extra receiver gets one worker per main plane --
  control, payload, and the two MFSK call listeners -- each set to whatever
  mode its main counterpart is on and fed when that one is.  It hears exactly
  what the main radio is listening for, at twice the main path's decode cost.
  Each worker has instances of its own, opened as the pool's are and given the
  session's CRC seed and HARQ rules as the pool's get them, under a lock of its
  own.
- **The duplicate filter** (below) sees every decoded frame of both receivers.
- **Its frames' age.**  An extra receiver's frame is older than its decoder
  says by that receiver's delay, and ARQ times its answer from the frame's
  age: a callee keys in the slot after the caller's keydown ended, by its
  own reckoning.  A delay estimated wrong moves that answer by the error, so
  Mercury times an answer from an extra receiver's frame only when the delay
  is known well enough (`div_frame_age` in modem.c):
  - it has at least 3 measurements (frames both receivers decoded);
  - its estimate is the lowest of them less 100 ms, so while the delay stays
    within its recent range the answer is never early, and at most the
    spread plus 100 ms late; that bound must be within 300 ms;
  - the delay is signed: an extra receiver can decode AHEAD of the main
    radio (a ka9q-radio channel on the same host, or a main path with
    latency of its own, such as the impulse blanker's 25 ms), and then the
    estimate is negative.  A frame whose age plus that estimate is below 0
    has not yet ended by the main radio's clock, so it goes up as data only
    and the main radio's copy is the one answered;
  - the frame's true age, so bounded, is within its mode's decode bound
    (1 s on OFDM, 4.5 s on MFSK), as for the main radio.

  Otherwise the frame goes up as decoded too late: its data is taken, it is
  not answered (the carousel's late frame, a CALL decoded late), which ARQ
  already handles.  How far the timing may be off was checked in the turns
  model and on the real carousel in the simulator (`specs/turns/README.md`,
  "Receive diversity"): the turn rules hold for an error up to the caller's
  700 ms guard either way in the model, while at ms resolution any early
  error puts the callee outside the slot the caller keeps for it and late
  errors up to 1.3 s (OFDM) do not.  300 ms late, never early, is well
  inside both.

  The one way the error can turn early is a delay that falls more than
  100 ms below its recent lowest (a network SDR resetting its buffer, say).
  The estimate follows at the next measurement, and that measurement is
  logged as a warning (`extra receiver: delay fell to ... ms`), so it can
  be seen on air; the exit summary counts them.
- **Our own transmissions.**  The extra receiver hears them at full strength,
  and a frame of ours decoded there would reach our ARQ as the peer's.  Two
  things keep them out:
  - Every frame we transmit is remembered for 60 s (its payload), and an
    extra receiver's frame with the same payload is dropped, whatever the
    delay.  With the audio guard below removed, the harness test still
    passes on this alone (B's frames heard back are dropped and logged
    `our own frame, heard back by the extra receiver: dropped`).
  - Its audio is dropped while we transmit and for its delay plus 0.5 s
    after, and its decoders are flushed, as the main path's are at the
    turnaround.  That also saves the decoders the work.
- **Not a link-quality source.**  Its decoders' sync and SNR do not feed ARQ's
  timing or the busy detector; each frame it delivers carries its own SNR.

What it does not do yet: soft-combine the copies, retune the extra receiver,
use it for tone patterns (ACK/NAV) or channel-busy detection, time answers
from it before its delay is measured, or take more than one extra receiver.

## CPU

The extra receiver runs a second full set of decoders (control, payload,
both MFSK call listeners) on its own audio.

On a Raspberry Pi 4 (a HERMES station with an sBitx: Pi 4 Model B, 3 cores
for user programs, core 3 kept for the radio; its own modem and radio
services running alongside; no throttling, 58 °C; 4 interleaved 45 s runs
each, 2026-12-05):

| Listening (LISTEN ON, band noise) | min | median |
|---|---:|---:|
| Before this work (95e728ef, the branch's base) | 23.7 % | 24.9 % |
| This branch, diversity off | 22.5 % | 25.6 % |
| This branch, diversity on | 37.8 % | 38.0 % |

So on a Pi 4 diversity adds about 13 % of one core while listening, half
as much again, and leaves plenty in hand.  Off, it costs what it did.

On air, between two such stations over dummy loads (one sending 4 KB
to the other, BW2300, 5 transfers each, 2026-12-05), the test binary in
place of the station's modem and its CPU over each whole session:

| Session, share of one core | receiving station | sending station |
|---|---:|---:|
| Before this work (95e728ef) | about 21 % | about 14 % |
| This branch, diversity off | about 20 % | about 13.5 % |
| This branch, diversity on | about 31 % | about 20 % |

All 16 transfers arrived intact; the data took 41-75 s with the base, 41-50 s
off and 44-86 s on, the spread of that channel (no frame of the extra
receiver was used: see below).  There was no SDR at the bench, so the extra
input carried each station's own receive audio, 250 ms late (radiod's RTP
stream relayed to the UDP input as 48 kHz S16LE).  It exercises the whole
extra path on real audio but can rescue nothing: both stations measured
the delay at 256-257 ms, the extra receiver decoded 43 and 28 copies of
frames the main radio already had, and no frame of our own came back.  A
frame from a real second receiver, answered on air, is still to be seen.

To measure it on another machine, from a build of this branch:

    utils/diversity_cpu.py ./mercury                 # diversity off
    utils/diversity_cpu.py ./mercury --diversity     # on

The script runs one station listening (LISTEN ON) on band noise, with
`--diversity` the same noise on its UDP input as GQRX would send it, and
prints its CPU as a share of one core over 60 s.  Plain Python 3: it runs
on a Pi as it is.  Run each a few times; the lowest is the least disturbed.

On an Intel i5-8350U laptop (4 cores, 1.7-3.6 GHz, other programs running,
so the figures are noisy; minimum and median of 6 interleaved 30 s runs,
2026-12-05):

| Listening (LISTEN ON, band noise) | min | median |
|---|---:|---:|
| Before this work (95e728ef, the branch's base) | 30.5 % | 36.9 % |
| This branch, diversity off | 31.3 % | 36.0 % |
| This branch, diversity on | 68.4 % | 77.5 % |

| A 4 KB transfer, clean channel (station B, 3 runs) | CPU time | share of one core |
|---|---:|---:|
| Diversity off | 7.9 s | about 24 % |
| Diversity on | 13.7 s | about 43 % |

So with `[diversity]` off the build costs what it did (the difference is
inside the noise), and on, listening costs about twice as much and a
session about 75 % more (less than twice: the extra receiver's audio is
dropped while we transmit).  The laptop's figures are higher than the
Pi's; it was busy with other programs, so compare off and on on the same
machine, not across machines.

## Whole sessions in the simulator

`MERCURY_TEST_DIVERSITY=1` on the Go harness (`tests/integration/README.md`)
gives station B an extra receiver: A's signal reaches it through its own
channel process (same settings, another fading seed), B's own transmissions
at full strength, sent over UDP as GQRX would (`=rtp`: over RTP as a
ka9q-radio channel would), 250 ms late.  The main path
is untouched, so a seed with and without it compares like with like (the
session's own timing still drifts between runs).

- Clean channel: every frame is decoded by both receivers, the filter drops
  the extra copies and measures the delay (244 ms for the 250 ms added).
  The test fails if a frame of B's own gets in: it does with the TX guard
  removed, and does not with it.
- CCIR Poor, No = -16.8 dBHz, 1 KB random payload, 8 seeds, one run at a
  time: every transfer completed both ways, in 36.2 s on average with one
  receiver and 36.5 s with two.  At this level the main radio seldom loses
  a frame; in two sessions (seeds 12 and 18) a frame it lost arrived through
  the extra receiver alone and ARQ took it -- once the transfer's last
  DATAC17 frame, which would otherwise have been sent again.

- The same 3 dB harder (No = -13.8 dBHz), where the main radio loses frames
  often:

  | Seed | One receiver | Two | Frames only the extra receiver decoded |
  |---|---|---|---|
  | 11 | 92.6 s | 76.6 s | 1 |
  | 12 | 90.2 s | 82.9 s | 2 |
  | 13 | 59.8 s | 73.8 s | 1 |
  | 14 | 107.6 s | 73.2 s | 3 |
  | 15 | 126.1 s | 185.4 s | 2 |
  | 16 | 145.2 s | 58.9 s | 1 |
  | 17 | 97.1 s | 42.0 s | 2 |
  | 18 | 121.6 s | 80.4 s | 2 |
  | mean / median | 105.0 / 102.4 s | 84.2 / 75.2 s | 14 |

  Every session had at least one frame rescued; six of eight finished
  sooner, the median about 25 % sooner.  The two that were slower (13, 15)
  rescued frames too: a session's timing drifts between runs, so the fading
  does not meet the same frames twice, and eight seeds are a small sample.

- The same 3 dB harder channel with the timing rule of "Its frames' age"
  (2026-12-05, two receivers only): mean 84.4 s, median 75.6 s, against
  84.2 s and 75.2 s before the rule and 105.0 s and 102.4 s with one
  receiver.  Of 9 frames only the extra receiver decoded, 7 were answered
  on its delay and 2 went up as data only (one before the delay was
  measured, one when its spread was over 300 ms): in these runs the rule
  cost none of the gain.

So on the simulator diversity costs nothing where it is not needed, and at
the edge of the modes in use the frames it rescues shorten the session.
The real test is on air, with real antennas.

## How much it buys: the bench

`utils/diversity_sweep` sends every burst through two Watterson channels
(`utils/chanutil.c`, the project's own model) that differ only in their seed,
decodes each copy with its own FreeDV receiver, and counts the bursts receiver
A delivered, receiver B delivered, and either did:

    make -C utils diversity_sweep
    utils/diversity_sweep <mode> <trials> <lo> <hi> <step> [channel] [seed] [same]

The axis is `rung_sweep`'s: S/N in 3 kHz of a steady carrier at the
transmitter's peak, the same at both receivers.  `same` gives receiver B the
same seed as A -- a bit-identical copy, fading and noise alike -- as a check
that the bench invents no gain.

Carrier S/N needed for **90 % delivery**, 200 bursts a point (seed
1357911131517), one receiver (mean of A and B) against either of two:

| Mode | Channel | One receiver | Either of two | Gain |
|---|---|---|---|---|
| DATAC16 (control) | CCIR Poor | +1.5 dB | -3.2 dB | ~4.7 dB |
| DATAC15 | CCIR Poor | +0.9 dB | -3.2 dB | ~4 dB |
| DATAC3 | ITU-R mid-latitude moderate | +6.5 dB | +3.6 dB | ~2.9 dB |
| DATAC3 | CCIR Poor | +5.0 dB | +3.5 dB | ~1.5 dB |
| DATAC1 | CCIR Poor | +9.7 dB | +8.5 dB | ~1.2 dB |
| DATAC17 | CCIR Poor | +10.4 dB | +9.4 dB | ~1 dB |
| DATAC3 | AWGN (independent noise, no fading) | +0.1 dB | -0.1 dB | ~0.25 dB |
| DATAC3 | `same` (identical copy) | | | 0 |

At a fixed level: DATAC16 at -6 dB delivers 45 % alone and 70 % with two
receivers; DATAC15 at -4 dB 59 % and 80 %; DATAC3 on the moderate channel at
+2 dB 41 % and 67 %.

Reading it:

- The gain comes from the fading.  With independent noise alone it is a
  quarter of a dB: the cliff is too steep for a second noise realisation to
  matter.
- It is largest on the robust modes at the bottom of the ladder and on the
  control mode, which is where links are lost today.  Each mode's LDPC
  already rides out a fade shorter than its frame; a second antenna helps
  with the fades that outlast one -- slow fading, short frames.
- It is a best case: both receivers equally strong, fading fully
  independently.  A weaker SDR, or antennas close enough to fade together,
  gives less.  MFSK is not benched yet, nor a whole ARQ session.

## The duplicate filter

A frame both receivers decode would reach the ARQ layer twice.  A repeated
data piece costs nothing, but a repeated poll would be answered twice.
`modem/rx_diversity.c` decides per frame whether it is the first copy or the
other receiver's copy of one already delivered:

- Branch 0 is the main radio.  Frames from the same branch are never
  compared, so the main path behaves exactly as it does without diversity.
- A frame is a duplicate when an unmatched frame with the same bytes and mode
  came from another branch, at the time the other branch's copy is expected.
  The match consumes the earlier frame, so a genuine repeat later on is still
  delivered.
- An extra receiver hears each frame later than the main radio (SDR
  buffering, the network).  Every matched pair measures that delay; the
  median of the last nine is the branch's delay, and the caller adds it to
  the frame's age so ARQ times its answers from when the frame was on the
  air.  The carousel already treats a frame decoded too late (1 s on OFDM,
  4.5 s on MFSK) as data only, so a slow receiver still contributes its data.

Pinned by `tests/modem/test_rx_diversity.c`.
