# Early termination of LDPC decodes that are going nowhere

A frame that fails spends the LDPC decoder's whole iteration limit finding
that out (100 iterations, 50 on the 16-QAM modes), against a handful for a
frame that decodes. This switch stops such a decode early. It makes the
receiver cheaper on a slow machine. It does not make it better, and it is
not free of loss.

## The switch

`[audio] rx_early_stop = true`, or `MERCURY_RX_EARLY_STOP=1` in the
environment, which wins when set. Off by default; with it off every decode
runs as it always has. Receiver only: nothing changes on the air, and the
peer needs nothing.

## The rule

A decode is abandoned once 15 iterations have run, its best count of
satisfied parity checks has not improved for 10 iterations, and that best is
under 80 % of the checks. Only codes with at least 2048 parity checks: those
of DATAC1 (4096) and of DATAC17 and QAM16C2 (6480). The four values are
constants in `modem/freedv/mpdecode_core.c`.

## What was measured

All figures come from the bench tool `utils/rx_bench` of the fork this
change was developed in (https://github.com/ericflores/mercury). The tool is
not part of this change. One x86 core, one seed. Nothing here has been on
the air and no Raspberry Pi has been timed.

On 1.9.26, with the current geometry of DATAC17 and QAM16C2, 40 trials a
point, CPU seconds per trial of the receiver where every frame fails:

| mode | off | on |
|---|---|---|
| DATAC17 at +1 dB | 0.34 | 0.14 |
| QAM16C2 at +7 dB | 0.19 | 0.11 |

Where frames do decode, it lost none: DATAC17 at +2 and +3 dB 40 of 40,
QAM16C2 at +8 dB 36 of 40 and at +9 dB 40 of 40, the same with and without
it (these four points with the fork's other receiver switches on, which make
those levels decodable).

Measured 2026-11-14, before the 1.9.25 geometry change (DATAC1 did not
change), 200 trials a point: DATAC1 on white noise, frames delivered
off / on: 0 / 0 at 0 dB, 4 / 3 at +0.5 dB, 172 / 171 at +1 dB, 198 / 198 at
+1.5 dB, for 0.19 / 0.11 s of CPU per trial at 0 dB. On CCIR Poor from +6 to
−0.1 dB: 188, 140, 34 and 0 delivered either way. Over all the long-code
points of that sweep the switch lost 2 frames in about 950 delivered.

## Why 80 %, and why not the short codes

- At DATAC1's cliff a decode that ends up converging can sit between 80 and
  97 % of the checks for more than ten iterations. With the threshold at
  97 % the rule lost 3 frames of 37 (40 trials at +1 dB); at 90 %, 3 of 30;
  at 80 %, none there, for the same time saved.
- On the short codes the count is too noisy at any threshold tried. Per 200,
  off → on: DATAC3 at −4 dB 127 → 116, DATAC15 at −11 dB 93 → 82, DATAC4 at
  −9 dB 139 → 132. Their decodes are the cheap ones, so the rule skips them.

## Limits

- Bench only, one seed, timings taken on a machine under other load: they
  compare columns and are not absolute.
- On white noise the 2026-11-14 sweep did not reach the cliffs of DATAC17
  and QAM16C2 (old geometry); their evidence there was the fading rows, and
  on 1.9.26 the two points above.
- DATAC17W and QAM16C2W use the same code, so the rule applies to them. They
  were not measured.
- The PSK rungs keep their own LDPC state, where the flag stays off, and
  MFSK has its own decoder. Neither is affected.

## Tests

`tests/modem/test_ldpc_early_stop.c`: off in every code of the table and in
every instance opened; the ini setting and the environment variable reach
the instances; off, a decode of noise runs to the limit; on, it stops within
30 iterations on the long codes and runs to the limit on a short one; a
decode that converges gives the same bits in the same number of iterations
either way.
