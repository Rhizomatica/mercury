# Early termination of LDPC decodes that are going nowhere

A frame that fails spends the LDPC decoder's whole iteration limit (100 on
DATAC1) finding that out. This switch stops such a decode early, on DATAC1
only. It makes the receiver cheaper on a slow machine. It does not make it
better.

## The switch and the rule

`[audio] rx_early_stop = true`, or `MERCURY_RX_EARLY_STOP=1`, which wins when
set. Off by default; with it off every decode runs as it always has. Receiver
only. On DATAC1's code (H_4096_8192_3d) a decode is abandoned once 15
iterations have run, its best count of satisfied parity checks has not
improved for 10 iterations, and that best is under 70 % of the checks. Every
other code ignores the flag: DATAC17, DATAC17W, QAM16C2 and QAM16C2W included.

## Method

Measured by the reviewer of #702 (rafael2k) with `freedv_data_raw_tx`, `ch`
(AWGN) and `freedv_data_raw_rx` reading `MERCURY_RX_EARLY_STOP`: 100 identical
test frames a file, each noisy file decoded off and on, with and without
`--harq`. He found the first version losing frames at the cliffs of DATAC17
(22 of 294 without HARQ, 12 of 415 with it) and QAM16C2 (8.8 dB: 55 → 53,
69 → 68), and none on DATAC1 at 0.4-1.4 dB. The no-loss points of this
document's first version had used the fork's other receiver switches.

All figures below repeat his method (`--testframes 100 --bursts 100`,
`ch --No --seed`, SNR as `ch` reports it), x86, CPU = user time of the
receiver. This bench's SNR axis sits about 0.1 dB (DATAC17) and 0.25 dB
(QAM16C2) above his, cause not found; at equal delivery the losses are of the
same size (DATAC17 with HARQ: his 166 → 163 at 2.9 dB, here 166 → 163 at
3.03 dB).

## Results

The first version (10 iterations, 80 %, every code with ≥ 2048 checks) and
this one, frames delivered off → on:

| point | files | no HARQ | HARQ |
|---|---|---|---|
| DATAC17 3.03 / 3.13 / 3.23 dB | 3 each | 383 → 347 | 585 → 563 |
| QAM16C2 8.98 / 9.08 / 9.28 dB | 3 each | 558 → 552 | 665 → 662 |
| DATAC1 0.4-1.4 dB | 39 | 2715 → 2702 | 3133 → 3128 |
| DATAC1 0.4-1.4 dB, 70 % (this rule) | 39 | 2715 → 2715 | 3133 → 3133 |

On DATAC17's code a decode that converges can creep at about 60 % of the
checks for 40 iterations and converge after iteration 90. Every rule tried
lost DATAC17 frames at the cliff, and the one that lost fewest saves least
(frames lost; all start at iteration 15, a later start changed little; no
HARQ counted from the decode traces of the off runs, which match the real
on-runs where both exist):

| window, threshold | DATAC17, no HARQ (≈1440, 33 files) | DATAC17, HARQ (585, 9 files) | QAM16C2, no HARQ (≈580, 21 files) | DATAC1, no HARQ (2715, 39 files) | CPU per 100 frames, DATAC17 2.53 dB (off 26.9 s) |
|---|---|---|---|---|---|
| 10, 80 % (first version) | 100 | 22 | 8 | 13 | 6.5 s |
| 20, 80 % | 26 | | 1 | 2 | 9.7 s |
| 30, 80 % | 7 | 2 | 0 | 0 | 12.4 s |
| 40, 80 % | 1 | 0 | 0 | 0 | 15.4 s |
| 10, 60 % | 34 | | 2 | 0 | 6.5 s |
| 30, 60 % | 1 | 1 | 0 | 0 | 12.8 s |
| 10, 70 % (this rule; used on DATAC1 only) | 100 | | 8 | 0 | 6.3 s |

On DATAC1 the frames lost at 80 % had sat at 75-80 % for ten iterations; of
the DATAC1 decodes that delivered, none stayed under 70 % for more than 5.
CPU per 100 DATAC1 frames where every frame fails, off → on, 3 files: 0 dB
13.7 → 5.2 s (80 %: 4.5), −0.5 dB 13.2 → 3.8 s; with HARQ 14.6 → 5.9 s at
0 dB.

## Limits

- AWGN on the bench only; nothing on the air, no fading, no Raspberry Pi.
- A 100-frame file cannot show a loss under 1 %; the totals can.
- Short codes: too noisy (first version: DATAC3 at −4 dB lost 11 of 127,
  DATAC15 at −11 dB 11 of 93), and their decodes are cheap.

## Tests

`tests/modem/test_ldpc_early_stop.c`: off by default everywhere; the ini key
and the environment reach the instances; on, noise stops early on DATAC1's
code and runs to the limit on the others; a frame at the cliff of DATAC17's
code that converges at iteration 53 after a stall gives the same bits (the
first version abandoned it at 18), and so does a DATAC1 frame converging at
67.
