# Automatic notch for steady carriers in the received audio

A steady carrier inside the passband (a broadcast heterodyne, a birdie,
someone tuning up) costs OFDM frames at levels well below the signal. On a
carrier's centre it pulls the frequency tracker, which sums the pilots of
all carriers. A few dB over the signal, no frame is acquired at all. Soft
bit weights cannot repair this, because it happens before the soft bits
exist. This switch removes such carriers from the audio before every
decoder.

## The switch

`[audio] rx_notch = true`, or `MERCURY_NOTCH=1` in the environment, which
wins when set. Off by default. With it off nothing is allocated and the
notch is never called. It is read once, when the receive thread starts.
Receiver only: nothing changes on the air, and the peer needs nothing.

## How it works

`modem/rx_notch.c`. A Hann-windowed 1024-point spectrum every 64 ms. A bin
is a line when its minimum power over the last second stands 10 dB over the
mean of its neighbourhood and 6 dB over the median power of the 400-2400 Hz
bins: noise and modulated signals fluctuate from spectrum to spectrum, a
carrier does not. Only 150-2900 Hz is searched. 2900 Hz is the upper edge of
the widest signal Mercury receives, DATAC17W and QAM16C2W (44 carriers,
125 to 2812.5 Hz, `ofdm_mode.c`), plus half a carrier spacing and 50 Hz of
radio offset; the MFSK geometries end at 2469 Hz and PSK at about 2250 Hz.
The frequency comes from the bin's phase advance between spectra, to a few
hundredths of a hertz.

Removal is a canceller, not a filter with coefficients. Per line, an
oscillator at the line's frequency demodulates the audio, a one-pole average
gives the line's complex envelope (6 Hz wide at -3 dB, as the second-order
notch it replaced), and the rebuilt line is subtracted. Following a drifting
line changes only the oscillator's phase step, so there is no transient. A
small frequency-lock loop on the envelope's rotation keeps the oscillator on
a line that drifts; the FFT estimate seeds it. The first version of this
change used a re-coefficiented second-order notch and failed on a drifting
carrier (see below). Up to four lines at a time; each is released 2 s after
it stops. With no notch engaged the audio passes bit for bit. It runs in
`rx_thread()` after the optional `MERCURY_RX_DUMP` recording and before the
audio goes to the decoders. All its state is in one struct owned by the
receive thread.

Steady, the canceller matches the old notch's response to 0.1 dB at 1 to
100 Hz off the line, and is more than 40 dB deep on it
(`test_canceller_matches_the_biquad_steady`). On a noise-free carrier
drifting 0 / 0.1 / 0.5 / 1 / 2 Hz/s the residual over the last 3 s was, re
the carrier, -57 / -34 / -20 / -15 / -9 dB for the old notch and
-54 / -54 / -53 / -53 / -51 dB for the canceller.

## What was measured

Every figure here was made with Mercury's own stock tools and no other
instrument: `freedv_data_raw_tx` (40 bursts of one frame, 500 ms apart),
`ch --No N --seed 1` (white noise), `freedv_data_raw_rx --testframes`
(the stock decoder). Between them, `docs/rx-notch-results/nt_tool.c` adds
the carrier (level in dB re the burst's RMS over its active samples) and runs
`rx_notch_process` in 160-sample chunks. The commands are
`docs/rx-notch-results/run1.sh` and `runjob.sh`; every cell is in
`docs/rx-notch-results/results.txt` and `results_raw.txt`. One seed, 40
frames a cell, so a cell is good to about +-2 frames. Nothing here has been
on the air. The first burst of a run is normally lost: the notch needs 1.1 s
of a carrier to engage, and the tables show 39 where 40 is the ceiling.

Noise levels, from `ch`'s SNR3k with no carrier: DATAC17 at `--No -44` is
3.36 dB and `-46` is 5.36 dB; DATAC1 at `-42` is 0.86 dB and `-44` is
2.86 dB. With no carrier and the notch off: DATAC17 40 and 40, DATAC1 39 and
40 frames.

Frames delivered of 40, a carrier at 1234.5 Hz drifting 0.5 Hz/s, +10 dB
(`off` = notch off, `old` = the version that was reviewed, `new` = this
change):

| mode, SNR3k | off | old | new |
|---|---|---|---|
| DATAC17 3.36 dB | 0 | 0 | 39 |
| DATAC17 5.36 dB | 0 | 13 | 39 |
| DATAC1 0.86 dB | 0 | 1 | 38 |
| DATAC1 2.86 dB | 0 | 19 | 39 |

The same at 1.0 Hz/s, +10 dB: off 0 everywhere; old 0, 0, 0, 0; new 38, 39,
37, 39. At 0 dB, 0.5 Hz/s: old 35, 39, 37, 39; new 39, 39, 37, 39. At 0 dB,
1.0 Hz/s: old 5, 39, 19, 38; new 38, 39, 38, 39. At 0.1 Hz/s the old and new
notches agree within 2 frames everywhere (old 35-39, new 35-39). So the
review's finding holds on our bench, and the old notch was worse than
the reviewer measured for DATAC17 (his 7 of 40 delivered, our 0, with
different carrier-level definitions); the canceller removes it.

Steady carriers (drift 0), carriers 1000, 1234.5, 1500 and 2010.3 Hz at 0 and
+10 dB, DATAC17 and DATAC1 at both SNRs: with the notch off every cell is 0 of
40, because a carrier even 10 dB under the burst takes every frame on this
bench (the reviewer saw frames survive lower levels, so the two benches
define the level differently; we did not try to settle it). With the new
notch the cells are 33 to 39 (most 37-39); the old notch's are 34 to 40. The
lowest cells, 33 and 36, are DATAC1 and DATAC17 with a +10 dB carrier on
1500 Hz, which sits on an OFDM carrier's centre; old and new agree there
within one frame. The full tables are in `results.txt`.

With no carrier the notch's output is byte-identical to its input, and it
never engages, at all four noise levels (`cmp`, in `results.txt`).

Stopband: a faint spur at 3500 Hz (or 2860 Hz, inside the search range but
far under the signal) over back-to-back DATAC1 bursts took a notch slot in
the review's case and engages nothing now (unit test, not the bench); a carrier 10 dB under a DATAC1 burst stands 10 to 14
dB over the in-band median, so the 6 dB floor still engages it (a 10 dB
floor still does, 14 dB does not).

Earlier figures, measured before this review with `utils/rx_bench` of the
fork, are not repeated: only the numbers above come from the stock tools.

## Limits

- Unmodulated carriers only. FSK, PSK, voice or another modem on part of
  the passband is not a line; the notch does not see it.
- It needs about 1.1 s of a carrier before it engages. A carrier that
  appears during a burst costs that burst.
- A drift of 1 Hz/s is followed (frames counted above). Drift to 2 Hz/s was
  checked on power only (-51 dB residual), not on frames; sweepers were not tried.
- The OFDM carrier under a notch loses a 6 Hz slice. No loss was measurable
  in the tables above.
- It also removes a peer's ATU tuning carrier (TUNE), which nothing decodes.
- Cost: one 1024-point FFT every 64 ms, a sort of about 250 floats per
  spectrum for the floor, and up to four cancellers per sample (a sine and a
  cosine each). Not timed separately.

## Tests

`tests/modem/test_rx_notch.c`: off, nothing is allocated and the audio is
untouched even with a carrier present; on with no carrier, bit for bit;
carriers from -9 to +20 dB found within 1.3 s, to 0.2 Hz, and more than
40 dB down afterwards; two carriers; release; a 1 Hz/s drift followed, in
power and in frames (DATAC3 bursts in noise under a +10 dB carrier drifting
1 Hz/s: 0 of 8 without the notch, 8 of 8 with it; fewer bursts under
ThreadSanitizer); the canceller against the old notch's steady response;
faint spurs outside the band or under the floor do not engage it while a
carrier 10 dB under a burst does;
back-to-back bursts of the control mode and of the OFDM rungs, and hopping
tones, never engage it. `tests/modem/test_rx_filters_ladder.c`: 40 s of back-to-back bursts of
PSK3, PSKC, the four MFSK geometries, DATAN1, QAM16N1, QAM16N2, DATAC17W
and QAM16C2W never engage it, and the audio comes out bit for bit.

## The busy detector and the waterfall (review of PR 703)

The notch now writes into its own buffer (`rx_notch_process_into()`): the
decoders, the monitor decoders and the pattern-ACK detector get the notched
audio, while the captured audio stays raw for the channel-busy detector and
the waterfall, which must keep seeing a steady carrier (someone is on the
channel). With the notch off nothing changes: the decoders get the captured
buffer itself. `test_into_leaves_the_capture_raw` checks that the input is
never written, that the output equals the in-place notch, and that off is a
plain copy. The engage/release log line is now at debug level, and the
spectrum's Hann window is computed once per instance.

A margin worth knowing: a steady carrier 10 dB under a DATAC1 burst engaged
the notch in 19 of 20 noise realisations (the 20th stayed under the
neighbourhood threshold; the in-band floor plays no part, 19 of 20 with it
off too). With our tools a carrier at that level already costs DATAC17
frames, so the detection threshold may deserve a look later.
