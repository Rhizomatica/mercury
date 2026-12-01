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
mean of its neighbourhood: noise and modulated signals fluctuate from
spectrum to spectrum, a carrier does not. The frequency comes from the
bin's phase advance between spectra, to a few hundredths of a hertz. A
second-order notch 6 Hz wide removes it. Up to four at a time; each follows
its line while it drifts and is released 2 s after it stops. With no notch
engaged the audio passes bit for bit. It runs in `rx_thread()` after the
optional `MERCURY_RX_DUMP` recording and before the audio goes to the
decoders. All its state is in one struct owned by the receive thread.

## What was measured

All figures come from the bench tool `utils/rx_bench` of the fork this
change was developed in (https://github.com/ericflores/mercury). The tool is
not part of this change. One seed. Nothing here has been on the air.

On 1.9.26 (the fork after merging it), DATAC17 at +8 dB SNR3k, white noise, an unmodulated carrier on
1500 Hz 10 dB over the burst's power: **0 of 40 frames without the notch,
40 of 40 with it.**

Earlier, on 1.9.23, DATAC1 at +5 dB, carrier level relative to the
signal, frames delivered of 60, off / on:

| carrier | off | on |
|---|---|---|
| 1650 Hz (between two OFDM carriers), +3 dB | 0 | 60 |
| 1625 Hz (on an OFDM carrier's centre), +3 dB | 0 | 60 |
| 1650 Hz, +10 dB (none acquired without it) | 0 | 60 |
| 1650 Hz, +20 dB | 0 | 60 |

On the same version it also took DATAC16, DATAC15, DATAC3, DATAC17, QAM16C2
and the MFSK floor from 0 to every frame with a carrier 10 dB over the
signal. With no carrier, every count was the same with and without it
(DATAC1, DATAC16 and QAM16C2 on white noise, DATAC1 on CCIR Poor and
disturbed NVIS, 60 to 100 trials a point).

## Limits

- Unmodulated carriers only. FSK, PSK, voice or another modem on part of
  the passband is not a line; the notch does not see it.
- It needs about 1.1 s of a carrier before it engages. A carrier that
  appears during a burst costs that burst.
- A drift of 1 Hz/s is followed. Faster drift and sweepers were not tried.
- The OFDM carrier under a notch loses a 6 Hz slice. No loss was measurable
  in the tables above.
- It also removes a peer's ATU tuning carrier (TUNE), which nothing decodes.
- Cost: one 1024-point FFT every 64 ms, and up to four second-order filters
  per sample. Not timed separately.

## Tests

`tests/modem/test_rx_notch.c`: off, nothing is allocated and the audio is
untouched even with a carrier present; on with no carrier, bit for bit;
carriers from -9 to +20 dB found within 1.3 s, to 0.2 Hz, and more than
40 dB down afterwards; two carriers; release; a 1 Hz/s drift followed;
back-to-back bursts of the control mode and of the OFDM rungs, and hopping
tones, never engage it. `tests/modem/test_rx_filters_ladder.c`: 40 s of back-to-back bursts of
PSK3, PSKC, the four MFSK geometries, DATAN1, QAM16N1, QAM16N2, DATAC17W
and QAM16C2W never engage it, and the audio comes out bit for bit.
