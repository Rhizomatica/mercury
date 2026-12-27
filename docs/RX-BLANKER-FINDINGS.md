# Impulse noise blanker for the received audio

*Findings, 6 December 2026. A simulator experiment, now in the receive path
behind a switch that is off by default (`[audio] rx_blanker`, `MERCURY_NB=1`).
Nothing here has been on the air.*

## Why

On 80 m a tester's session with a gateway ran on DATAC3 at -2.7 to +6 dB
(median 0.4 dB, Mercury's reading) and delivered 71 of 103 frames: about
8 B/s for a whole message. The noise was a steady S3 with peaks to S5 and a
few to S7-S9. That is impulse noise (static crashes, power lines, switching
supplies) on top of the floor, and nothing in Mercury's receive path does
anything about it: every decoder gets the impulses as they come. An impulse
through a receiver's IF filter is a burst ~1-2 ms long, 20-40 dB over the
floor. An OFDM demodulator spreads that burst over every carrier and every
symbol it touches. Zeroed, the burst costs the frame only the few ms of
signal under it, which the LDPC code carries.

## The blanker

`modem/rx_blanker.c`, shaped like the carrier notch (`modem/rx_notch.c`):
one struct per audio stream, nothing allocated when off, libm only.

- **The floor.** Per 5 ms block, the median of |x|: a burst shorter than
  half a block does not move a median. The reference is the median of the
  last 32 block medians (160 ms), so it follows a fade.
- **Impulses.** A sample over 5 sigmas of the floor is an impulse. Zeroed with
  it is its ring: the samples either side whose envelope (max |x| within 3
  samples) stays over 2.5 sigmas, up to 6 ms each way. A strong impulse loses
  its whole ring, a weak one a few samples. (A fixed 1 ms guard either side,
  the first version, left the ring of a 40 dB impulse in place: DATAC3 under
  40 dB clicks went from 0 to only 31 of 80 frames, against 78 below.)
- **Level changes.** A block whose median jumps to twice the reference is a
  level change (a frame starting, a fade coming up) only if the two blocks
  after it are raised too; then the reference starts over, and nothing in it
  is blanked. One or two raised blocks are an impulse's ring, kept out of
  the reference. Two dead ends on the way: counting the samples over the
  threshold in a block cannot tell a level change from a 40 dB impulse,
  which rings over it for most of a block (that version skipped 85 blocks
  in 20 s of 40 dB clicks); and resetting on a single raised block let every
  strong ring blind the blanker for 80 ms (646 resets in 20 s).
- **Latency.** The output runs 200 samples (25 ms) behind the input: two
  blocks of lookahead, and room to follow a ring back before its peak.

`MERCURY_NB_K`, `MERCURY_NB_KLOW`, `MERCURY_NB_JUMP` and `MERCURY_NB_EXT`
override the thresholds for the bench; `RX_BLANKER_LOOKAHEAD` (blocks) is a
compile-time knob.

## How it was measured

The carrier notch's method (`docs/RX-NOTCH-FINDINGS.md`), with Mercury's own
tools:

    freedv_data_raw_tx (40 bursts of one frame, 500 ms apart)
      -> ch (white noise, optionally --mpg / --mpp fading)
      -> nb_tool impulses (impulse noise, below)
      -> nb_tool blank on|off
      -> freedv_data_raw_rx --testframes

`docs/rx-blanker-results/run1.sh` is one cell, `grid.sh` the DATAC3 grid,
`tab.py` its table; `run_own.sh` does the same for Mercury's own modes with
`utils/psk_file` (40 frames) and `utils/mfsk_burst_file` (10 frames). Two
seeds per cell. The raw lines are in `results_*_raw.txt`.

**Impulse noise** (`nb_tool impulses`): impulses through a 300-2700 Hz
band-pass (a receiver's IF filter, 65-tap windowed sinc, so each rings for
~4 ms), each one's peak PEAK dB over the floor's RMS, +-6 dB uniform, random
sign. Three kinds:

| Kind | What | Stands for |
|---|---|---|
| clicks | 20 per second, Poisson | static, ignition, switching supplies |
| crashes | 5 per second, each ~1 impulse per ms for 20 ms | lightning crashes |
| buzz | 120 per second, periodic | power-line noise |

The PEAK levels, 20/30/40 dB, bracket the report's S5-S9 peaks over an S3
floor (12-36 dB on an averaging S-meter; instantaneous peaks are higher).

**Fading.** `ch`'s fading files are not in the tree, and neither is codec2's
Octave script that made them, so `nb_tool fading` writes them: per path,
complex white noise through a Gaussian Doppler filter (spread = 2 sigma, ITU-R
F.1487), unit power. `--mpp` is 1 Hz spread and 2 ms delay. With it, DATAC3
delivers 31-36 of 40 at 0-1 dB (SNR in 3 kHz), close to the 69 % the 80 m
session got.

## Results

### DATAC3 (the rung that 80 m session ran on)

Frames delivered of 80. SNR in 3 kHz: AWGN -2 dB (the cliff is about -4),
fading 0.9 and 2.9 dB.

| Channel | Impulses | Off | On | Blanked |
|---|---|---|---|---|
| AWGN -2 dB | clicks 20 dB | 77 | **80** | 2.4 % |
| | clicks 30 dB | 0 | **78** | 5.2 % |
| | clicks 40 dB | 0 | **78** | 8.1 % |
| | crashes 20 dB | 0 | 26 | 4.4 % |
| | crashes 30 / 40 dB | 0 | 0 | 4.3 / 2.8 % |
| | buzz 20 dB | 0 | 21 | 12.0 % |
| | buzz 30 / 40 dB | 0 | 0 | 26.5 / 38.5 % |
| Fading 0.9 dB | clicks 20 dB | 56 | **71** | 2.1 % |
| | clicks 30 dB | 0 | **66** | 4.9 % |
| | clicks 40 dB | 0 | **59** | 7.7 % |
| | crashes 20 dB | 4 | 26 | 4.3 % |
| | crashes 30 / 40 dB | 0 | 0 | 4.3 / 3.7 % |
| | buzz 20 dB | 2 | 33 | 10.5 % |
| | buzz 30 / 40 dB | 0 | 11 / 0 | 25.2 / 37.3 % |
| Fading 2.9 dB | clicks 20 dB | 72 | **79** | 1.8 % |
| | clicks 30 dB | 3 | **78** | 4.6 % |
| | clicks 40 dB | 0 | **73** | 7.4 % |
| | crashes 20 dB | 22 | 56 | 4.2 % |
| | crashes 30 / 40 dB | 0 | 0 | 4.3 % |
| | buzz 20 dB | 15 | 58 | 8.8 % |
| | buzz 30 / 40 dB | 0 | 43 / 0 | 23.6 / 35.9 % |

Without the blanker, clicks 30 dB over the floor take DATAC3 from whole to
nothing. With it, the frames come back to within a few of the click-free
count (fading 0.9 dB without impulses: 109 of 120, i.e. ~73 of 80).

### Mercury's own modes

Frames delivered; `run_own.sh`, 2 seeds. PSK3 at -8 dB No (AWGN) and -12
(fading), PSKC at -6 and -8, MFSK (the 1 kHz floor) at 0 and -2: each near
its cliff.

| Mode, channel | No impulses | Clicks 20 dB | Clicks 30 dB | Clicks 40 dB | Crashes 30 dB | Buzz 30 dB |
|---|---|---|---|---|---|---|
| PSK3, AWGN (of 80) | 80 / 80 | 11 / **80** | 0 / **79** | 0 / **65** | 0 / 0 | 0 / 2 |
| PSK3, fading | 70 / 70 | 45 / 67 | 1 / **65** | 0 / **55** | 0 / 12 | 0 / 43 |
| PSKC, AWGN | 80 / 80 | 77 / 80 | 15 / **80** | 2 / **80** | 8 / 35 | 0 / **78** |
| PSKC, fading | 73 / 73 | 62 / 73 | 32 / **73** | 10 / **69** | 17 / 38 | 0 / 59 |
| MFSK, AWGN (of 20) | 19 / 19 | 4 / 18 | 0 / 18 | 0 / 17 | 0 / 5 | 0 / 0 |
| MFSK, fading | 20 / 20 | 20 / 20 | 1 / **20** | 0 / **20** | 1 / 12 | 0 / 20 |

(off / on.) The control frame (PSKC) and the floor (MFSK) gain as much as
the payload rungs: the frames that carry polls and acks survive clicks too.

### What it costs without impulses

Nothing measurable. With no impulses, blanker on against off, 3 seeds x 40
frames, DATAC3, DATAC1, DATAC16 (the control mode, short strong bursts: every
frame start is a level change) and DATAC17, AWGN and fading, from each mode's
cliff to +20 dB: the frames delivered were the same in every one of the 24
cells, and at most 0.17 % of samples were blanked
(`results_no_impulses_raw.txt`).

### Lookahead: what crashes would need

Crashes 30-40 dB over the floor are not blanked: 20 ms of them raises four
blocks in a row, which the two-block lookahead takes for a level change.
More lookahead blanks them, at a price (`results_lookahead_raw.txt`):

| Lookahead | Latency | DATAC3, crashes 30 dB: AWGN / fading 2.9 dB (of 80) | DATAC16, no impulses, fading 11 dB (of 120) |
|---|---|---|---|
| 2 blocks (as built) | 25 ms | 0 / 0 | 119 |
| 3 | 30 ms | 0 / 4 | 115 |
| 4 | 35 ms | 28 / 37 | 115 |
| 5 | 40 ms | 51 / 53 | 115 |
| 12 | 75 ms | 75 / 68 | 89 |

A frame that starts in a fade dip looks, for a few blocks, like a crash, and
with more lookahead its start is blanked: DATAC16 loses frames from three
blocks on, and DATAC3 under fading at 11 and 20 dB from four and five blocks (102 and 109
of 120 at twelve, against 120). Duration alone cannot tell a crash from a frame start; something
else has to (its spectrum: a crash is flat across the passband, a frame is
not). Until then, two blocks.

## Limits

- **Crashes and dense buzz.** Above. Buzz at 120 per second, 30-40 dB, needs
  a quarter to a third of the audio zeroed, and no frame survives that; a
  periodic canceller (subtracting the repeating waveform) would be the tool,
  not a blanker.
- **The radio comes first.** An impulse at S9 also pumps the radio's AGC,
  which then holds the signal down for its decay time, and a strong one can
  clip the sound card. Neither can be undone in software: the radio's own
  noise blanker and a slow or off AGC still matter.
- **Latency.** 25 ms more between the air and the decoders. The two-station
  ARQ simulator works on frames, not audio, so it cannot run the blanker, but
  its delivery guard is that latency: `ab_bench` bidir, 32 seeds, guard 150
  against 175 ms (`AB_GUARD_MS`, `AB_CONNECT_MS=120000`). Clean and AWGN 25 %:
  all 64 runs complete, median time equal (ratio 1.000 and 1.003); cliff -5
  dB: bytes delivered 0.999; NVIS 1.089 and fading 0.955, opposite ways and
  within the bench's seed-to-seed spread. Integrity OK on all 320 runs. (The
  bench's 30 s connect window first read as three NOCONNECTs at 175 ms: a
  seed that loses its first CALL connects just past 30 s there.) The fuzz in
  `test_arq_sim` already sweeps guards of 100-900 ms.
- **A model.** Impulses here are band-passed deltas; real ones have other
  shapes, real IF filters other rings (a minimum-phase filter rings after,
  not both sides). The thresholds have not been tuned beyond the first that
  worked.

## Next

1. Done: in `rx_thread()` after the notch, on a copy (the busy detector and
   the waterfall keep the raw audio), behind `[audio] rx_blanker` /
   `MERCURY_NB=1`, off by default. Once a minute the log says how many
   impulses it found and how much audio it blanked.  It is flushed with the
   rest of the receive path, at PTT drop and at the backlog flush: the
   25 ms still in its delay line come out as zeros (`rx_blanker_flush`).
2. On the air, A/B on a noisy band: a tester on 80 m with the switch on and
   off, same path, same hour.  Two things to watch there:
   - **Frames that start at 4-7 dB.** A frame whose start raises the block
     median by less than `jump` (2x) does not reset the reference, so for
     about 80 ms (until the 32-block median catches up) the frame's own
     peaks over 5 sigmas of the noise are blanked: 4-9 % of its first
     ~100 ms at 4-6 dB, under 1.5 % at 0-2 dB and at 9 dB and up (Gaussian
     noise, a Gaussian-like OFDM frame; Rafael, #749 review).  The bench's
     no-impulse cells lose no frame to it, but the control modes often sit
     there on air: compare first-frame decodes at those SNRs, on and off.
   - **CPU on a Pi 4.** 0.14 % of an x86 core with 20 clicks/s; measure it on
     a Pi 4 before any default-on.
3. Crashes: a spectral test for a level change, then the longer lookahead.
