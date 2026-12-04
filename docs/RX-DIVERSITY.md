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
radio only, and when the main radio decodes little the extra receiver's
delay is never measured, so set `delay_ms` close to the real figure.

Mercury does **selection diversity**: every receiver has its own decoders, and
whichever decodes a frame first delivers it.  The copies are not soft-combined
(that needs the decoders to expose their LLRs, weighted by each receiver's
SNR; a later step, if the gain below proves itself on air).

## Setting it up

The extra receiver sends its demodulated audio to Mercury as raw PCM over
UDP: signed 16-bit little-endian, mono or interleaved stereo, at any common
rate.  That is what GQRX's UDP audio output sends, so an RTL-SDR on a
Raspberry Pi works as it is:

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
   Mercury assumes until it has measured it.

At start-up the log says `receive diversity ON`, then `extra receiver: audio
arriving` once packets come in, and `extra receiver: N ms behind the main
radio` once a frame was decoded by both.  A frame only the extra receiver
decoded is logged as `... frame from the extra receiver (main radio missed
it)`; every ten minutes, and when Mercury stops, a line counts them.

**Protect the SDR from your own transmitter.**  It sits near an antenna
radiating your power.  Mercury ignores the audio it hears while you transmit,
but its front end may not survive without protection (a limiter, a relay
that grounds its input during TX, or enough distance).

Linux and macOS only for now (the input is POSIX sockets); a Windows build
says so at start-up and receives on the main radio alone.  Neither does a
build whose audio belongs to a host program (`MERCURY_HOST=daemon`).

## How it works

- **The input** (`audioio/rx_extra.c`) reads the UDP stream on its own thread,
  takes the first channel, resamples it to 8 kHz with the project's rational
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
  says by that receiver's delay; Mercury adds the delay, so ARQ times its
  answers from when the frame was on the air.  A frame too late to answer
  (the carousel's decode bound: 1 s on OFDM, 4.5 s on MFSK) still delivers its
  data.
- **Our own transmissions.**  The extra receiver hears them at full strength,
  and a frame of ours decoded there would reach our ARQ as the peer's.  Its
  audio is dropped while we transmit and for its delay plus 0.5 s after,
  and its decoders are flushed, as the main path's are at the turnaround.
- **Not a link-quality source.**  Its decoders' sync and SNR do not feed ARQ's
  timing or the busy detector; each frame it delivers carries its own SNR.

What it does not do yet: soft-combine the copies, retune the extra receiver,
use it for tone patterns (ACK/NAV) or channel-busy detection, or take more
than one extra receiver.

## Whole sessions in the simulator

`MERCURY_TEST_DIVERSITY=1` on the Go harness (`tests/integration/README.md`)
gives station B an extra receiver: A's signal reaches it through its own
channel process (same settings, another fading seed), B's own transmissions
at full strength, sent over UDP as GQRX would, 250 ms late.  The main path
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
