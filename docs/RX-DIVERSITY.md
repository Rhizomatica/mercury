# Receive diversity (discussion #532)

A second receiver -- another radio, or an SDR on the LAN such as an RTL-SDR
under GQRX -- listening on the same frequency with its own antenna.  Two
antennas a fraction of a wavelength apart, or with different patterns or
polarisations, do not fade at the same moment, so a frame lost in a fade at
one is often whole at the other.

Mercury does **selection diversity**: every receiver has its own decoders, and
whichever decodes a frame first delivers it.  The copies are not soft-combined
(that needs the decoders to expose their LLRs, weighted by each receiver's
SNR; a later step, if the gain below proves itself on air).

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
