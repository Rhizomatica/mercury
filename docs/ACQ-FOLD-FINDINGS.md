# Folding the OFDM acquisition search

An idle receiver spends most of its CPU in the OFDM burst acquisition search.
The `rx_acq_fold` switch adds a second coarse search; it is off by default.
With it off, the stock code runs. On a Raspberry Pi 3 Model B Plus, idle CPU
falls from 59.0 % to 34.7 % of one core (means 58.95 and 34.72), and the
acquisition probe uses about 0.49 of its former CPU (0.485 on DATAC16 over
three pairs; five-mode ratios 0.4534 to 0.4905), at a cost of 70664 bytes of
heap per OFDM receiver instance (1059960 bytes for the 15 instances of this
tree; the Raspberry Pi figures were measured on the development version,
which had 13 instances, 918632 bytes of heap for the fold).
In this tree, 1,010,642 paired windows produced one near tie and no real
differences; the coarse metric agreed with the stock one to a relative error
of at most 4.686e-06 on every checked window.

## The switch

In the ini file, set `rx_acq_fold = true` in the `[audio]` section. The
environment alternative is `MERCURY_RX_ACQ_FOLD`. A non-empty value wins
whenever it is set; only a value starting with `1` means on. Any other
non-empty value means off, so `MERCURY_RX_ACQ_FOLD=0` overrides an ini file
that enables the fold. The setting is read when an instance is opened or the
modem starts, never while receiving.

It applies to the OFDM burst modes only; MFSK, PSK and FSK_LDPC have no OFDM
acquisition search. There is no group switch in this tree, and the fold would
not belong to one anyway: its decisions equal the stock ones only up to
floating-point rounding.

Library users enable it with
`freedv_set_acq_fold_enable(struct freedv *, int on)`. It returns 1 when the
instance took the fold and 0 when it declined or on disable. The getters are
`freedv_get_acq_fold_enable`, `freedv_get_acq_fold_declined` and
`freedv_get_acq_fold_bytes`. They report the setting, the number of searches
that ran the stock code although the switch was on, and the heap added to the
instance.

When enabled, the modem logs one line at start:

```text
acquisition fold on: enabled on 15 of 15 OFDM receiver instances in the pool, 0 declined, 1059960 bytes of heap for it
```

If any instance declined, the line is a warning, not an info message. The fold
costs 70664 bytes of heap per OFDM receiver instance: 15 * 70664 = 1059960
bytes for the measured pool of 15 instances. With the switch off, nothing is
logged and nothing is allocated for the fold; the stock search runs. A unit
test checks both.

## What it touches

Transmit path: no. Nothing in the transmit chain changed. The only functions
of `modem/freedv/ofdm.c` touched are in the receive burst-acquisition search,
the transform allocator it uses, `ofdm_create`/`ofdm_destroy` (field
initialisation and freeing), and `ofdm_set_acq_fft_enable`. The preamble and
postamble samples are generated once in `ofdm_create` exactly as before and
are only read by the fold, which caches their spectra.

Stock search: when the switch is off, or an instance declines, the stock code
runs. The stock search was refactored only to share two helpers with the fold
(the timing metric and the fine stage), and its output is bit-identical. The
unit test `test_ofdm_acq_fold` compares the records of 7201 windows against
reference hashes recorded on the unmodified library (x86-64 with SSE
arithmetic; other platforms print the reason for skipping that comparison).

Per-instance state: `struct OFDM` gains 15 members: a switch, two cumulative
diagnostic counters, a test seam counter, three small diagnostic arrays of the
last folded search, the fold's inverse transform and buffer pointers with
their transform length, coarse step and byte counts, and two template-cache
records. Each cache record contains a source pointer, a sample count, a
transform length and a valid flag. `sizeof(struct OFDM)` goes from 1080 to
1216 bytes (136 bytes more, measured on x86-64) per instance, whether the
switch is on or not.

Heap: with the switch on, an OFDM receiver instance holds 70664 bytes more:
the fold's inverse transform and its work buffer, 6664 + 64000 for the
3200-point stock transform and coarse step 4. With it off, none. Template
spectra are kept inside that buffer, so there is no further allocation.

Shared between threads: nothing new. The fold's buffers, caches and counters
belong to the instance and are touched only by the search of that instance,
under the same per-instance serialisation as the stock transform buffers.
There is no new static or global mutable state in `modem/freedv`, and no
environment read there. The modem layer has one new atomic integer holding
the ini value, written before the instances are opened and read when an
instance is opened or at start-up; the environment variable is read there too,
never while receiving. The log line is produced by asking the instances (the
pool and the control backend's inner instance); there are no global counters.

When memory is allocated: the fold's own inverse transform and buffer are
allocated when the switch is set on an instance (at open). The stock search's
own transforms stay lazy, allocated by the first search exactly when they were
before. The fold reallocates its two blocks only if the search grid is changed
later; only bench tools do that. An allocation failure at any of these points
makes the switch refuse or the search decline to the stock code. Unit tests
inject a failure at each allocation.

Instances that cannot use it: the switch stays off on them,
`freedv_set_acq_fold_enable` returns 0, they keep the stock search unchanged
and allocate nothing for the fold; the start-up line counts them as declined.
A search that cannot be served later (grid changed, transform search switched
off, allocation failure) runs the stock code and increments the instance's
decline counter.

## Where the CPU went

The stock coarse cross-correlation runs once for the preamble and once for
the postamble. Each pass does 2 forward transforms and 21 inverse transforms
of 3200 points. That is 46 transforms in all, and the stock code transforms
the same receive window once in each pass.

The transmit preamble and postamble do not change after `ofdm_create`, and
both passes transform the same receive window. The fold caches the spectra
of the known samples and shares one forward transform of 3200 points between
the two passes. With postamble detection on, it then runs 42 inverse
transforms of 800 points.

The coarse timing step is 4. The product of the two spectra is folded by
that step before the inverse transform. By the DFT decimation identity, the
shorter inverse transform of the folded spectrum gives exactly the lags that
the coarse stage reads; it does not need to evaluate the other lags. The fine
stage is the existing `acq_fine_stage()` code, shared by both searches.

This is not bit-identical arithmetic. Folding changes the order of the
floating-point sums, so a different rounding can matter when two coarse
candidates are nearly tied. The stock path remains unchanged when the
switch is off or the fold declines a search.

## When the fold declines

A search the fold cannot serve runs the stock search and is counted. The
decline cases are:

- The stock transform-based search is switched off for the instance
  (`acq_fft_en`); the fold is built on it.
- The preamble template is missing, or, with postamble detection on, the
  postamble template is missing.
- The search grid is too small for the transforms to repay their overhead.
- No transform length gives the frequency step exactly, or the length is not
  a multiple of the coarse timing step.
- The frequency grid does not sit on the transform's bins.
- An allocation failed.

The same conditions are checked when the switch is enabled on an instance
and again at every search. If they fail when the switch is set, the switch is
refused and stays off on that instance; `ofdm_set_acq_fold_enable` returns
false, and the modem's log line counts the instance as declined. If they fail
at a search, that search runs the stock code and the instance's counter of
declined searches goes up.

Every frequency hypothesis must land on an integer transform bin. Otherwise
rounding can map two hypotheses onto one bin, where they tie exactly. This
case was found under x87 arithmetic: two hypotheses fell on one bin and tied
exactly at every lag, so the winner depended on the compiler's
floating-point evaluation. The fold now declines such a grid. Only the bench
tools can ask for one.

## How it was verified

Items (a) and (c) were run on this tree. Items (d), (e) and (f) were run on the
tree before the one-decoder merge (`mercuryv2` at 7ded87bc); the files of the
acquisition search (`ofdm.c`, `ofdm_internal.h`, `codec2_ofdm.h`,
`ofdm_mode.c`) are unchanged in `mercuryv2` between the two.

(a) On x86-64 with gcc 13.3, the unit suite ran 76 test programs with 0
failures (1140 tests); the tree before had 74. `tests/modem/test_acq_fold_switch.c` has 15
tests covering default off, environment rules, the backend reaching the
instances, the log line, lazy transforms, allocation failure, the template
cache, grid and size changes, transform search off, postamble off and the
per-mode table. `tests/modem/test_ofdm_acq_fold.c` has 2 tests: a
window-by-window comparison against the stock search and a double-precision
reference, and an end-to-end decode. The config key is in the cfg round-trip
test.

(b) Both new tests are clean with AddressSanitizer and
UndefinedBehaviorSanitizer, built as the project's sanitizer job builds them.
They also pass under x87 arithmetic (`-mfpmath=387`); the reference-hash
comparison prints its skip reason.

(c) With the real binary (`./mercury -x null`), the line is absent with the
switch off, present with the ini key, present with `MERCURY_RX_ACQ_FOLD=1`
over an ini that says off, and absent with `MERCURY_RX_ACQ_FOLD=0` over an
ini that says on. The idle process had VmData 315808 kB off and 316836 kB on,
1028 kB more; the line says 1059960 bytes, or 1035 kB.

(d) Fault injection built 34 deliberate faults into the fold and its switch,
in throw-away copies. The unit tests catch 30. Two are redundant guards: the
cache is not invalidated on a resize in one of two places; either alone is
masked by the other guard and by the cache key, and all three together are
caught by `test_nfft_change`. The other 2 are only visible with the real
binary: the control backend's instance is not counted in the pool line, and
the ini key is not passed to the modem layer. The check in (c) catches them.

(e) The paired comparison of switch on against off ran the full 9 cases,
every OFDM data mode of the table with its seeds, and 1010642 windows. Its
aggregate `TOTAL` line was:

```text
TOTAL cases=9 windows=1010642 differing=1 near_tie=1 real_diff=0 coarse_chk=126335 coarse_diff=0 coarse_max_rel=4.686e-06 failed_cases=0
```

The one differing window is DATAC15, seed 303, window 121557. The fold and
stock search pick different coarse positions that score within rounding of
each other, and the fine stage's bounded search classifies it `NEAR_TIE`; the
number of real differences is 0. The fold's coarse metric agrees with the
stock one on all 126335 checked windows to a relative 4.686e-06 at most. The
full run took 37 min 41 s wall with `--jobs 4` on the 4-core machine (140 min
57 s of user time).

(f) The Go integration suite (`make integration-test`) ran with
`MERCURY_RX_ACQ_FOLD=1` exported to the modem processes, alone on the
machine: 58 tests passed, 9 skipped and 0 failed in 1844 s. The child modem
logs show the exact start-up line above, including 15 of 15 instances and
1059960 bytes of heap, so the fold really was on. The 9 skips are not caused
by the switch: 4 are benches that run only on request and 5 need `rigctld`.

## Measurements

The numbers in the first two subsections (x86-64 and Raspberry Pi 3 Model B
Plus) were measured on the development version of this code, before it was
cut for this tree.

### x86-64

`idle_cpu_probe` fed each mode 1200 s of noise while other jobs were running on
the machine. The table gives CPU seconds, not percentages. DATAC16 had three
alternating runs; all three are shown.

| Mode | Off, CPU seconds | On, CPU seconds |
|---|---:|---:|
| DATAC16, three alternating runs | 28.2 / 26.8 / 26.1 | 12.0 / 12.0 / 11.7 |
| DATAC15 | 26.6 | 11.1 |
| DATAC1 | 25.8 | 10.1 |
| DATAC17 | 19.2 | 8.6 |
| DATAC4 | 26.6 | 11.7 |

There was no false sync in any run. The whole idle process (`./mercury -x null`)
over 60 s used 9.5 % of one core with the fold off and 6.4 to 6.6 % with it on.
For the real binary, VmData was 306944 kB off and 307840 kB on, 896 kB more;
the log line says 918632 bytes. Resident memory was equal.

### Raspberry Pi 3 Model B Plus

These runs used aarch64 and gcc 14.2. Each probe run fed 600 s of noise; the
figures are percent of one core. The DATAC16 off and on columns list its three
alternating pairs in run order. Its means are 20.01 off and 9.71 on. The
ratios are the report's `ratio_on_off` values.

| Mode | Off | On | Ratio on/off |
|---|---:|---:|---:|
| DATAC16, three pairs | 20.17 / 19.92 / 19.95 | 9.70 / 9.68 / 9.75 | 0.4852 |
| DATAC15 | 20.00 | 9.77 | 0.4885 |
| DATAC1 | 18.57 | 8.42 | 0.4534 |
| DATAC17 | 13.57 | 6.48 | 0.4775 |
| DATAC4 | 19.98 | 9.80 | 0.4905 |

There was no false sync in any probe run. The idle program (`./mercury -x null`)
was measured in 120 s windows over three alternating pairs:

| Pair | Off, percent of one core | On, percent of one core |
|---|---:|---:|
| 1 | 59.13 | 35.07 |
| 2 | 58.72 | 34.58 |
| 3 | 59.01 | 34.51 |
| Mean | 58.95 | 34.72 |

The ratio of the means is 0.59. The two receive workers go from 31.2 and
25.5 to 19.2 and 13.0 percent of one core. VmData is 315616 kB off and
316512 kB on, 896 kB more, as on x86-64; resident memory is equal at 27.2 MB.

At the four readings taken before the build, before the tests, before the
probe and before the idle runs, the board was at 60.1 to 66.6 C with the
firmware's soft temperature limit active (`throttled=0xd0008`), which caps
the clock at 1.2 GHz instead of 1.4 GHz. At the reading after the last run,
it was at 59.6 C and the limit had lifted (`throttled=0xd0000`). The
driver's own two readings, before the measurement started and after it
ended, both show 60.1 C, the limit active and the clock at 1.2 GHz.
Off and on alternate and repeat within 1 %, so the comparison holds; the
absolute figures are those of a warm board at the capped clock. The same
flags say an under-voltage happened at some time since boot, not at any of
these readings.

### Re-measured on this tree (x86-64)

`utils/idle_cpu_probe` fed 600 s of noise, alternating the fold off and on.
The table gives CPU seconds. There was no false sync in any run.

| Mode | Off, CPU seconds | On, CPU seconds |
|---|---:|---:|
| DATAC16, three alternating pairs | 11.8 / 12.4 / 13.1 | 5.0 / 4.6 / 5.0 |
| DATAC15 (threshold 0.40) | 12.2 | 5.2 |
| DATAC1 (threshold 0.10) | 11.5 | 4.4 |

For DATAC16, CPU was 2.0 / 2.1 / 2.2 % of one core off and 0.8 % on.
The machine had 4 virtual cores, an Intel Xeon at 2.10 GHz and gcc 13.3;
nothing else was running. The Pi figures were not re-measured on this tree.

### With FFTW and with kiss_fft

The tree can do the acquisition transforms with FFTW or with kiss_fft
(`FREEDV_FFTW=0` at build time forces kiss_fft). The fold shares the FFTW
forward plans; its 800-point inverse transform is kiss_fft in both builds.
Both builds were measured with the fold off and on. In both, the paired
comparison of the folded search against the stock one gave 25243 windows
and none differing.

x86-64 (4 virtual cores, Intel Xeon at 2.30 GHz, gcc 13.3), `idle_cpu_probe`,
DATAC16, 600 s of noise, CPU seconds, three runs each, no false sync:

| Transforms | Off, CPU seconds | On, CPU seconds |
|---|---:|---:|
| kiss_fft | 9.4 / 9.3 / 9.3 | 4.1 / 4.0 / 3.9 |
| FFTW | 4.8 / 4.7 / 4.8 | 4.1 / 3.8 / 3.8 |

Raspberry Pi 3 Model B Plus (aarch64, gcc 14.2, FFTW 3.3.10), percent of one
core. The probe fed 300 s of noise a run, three alternating pairs for
DATAC16 and one pair for the others; the idle program (`./mercury -x null`)
had three alternating pairs of 90 s windows.

| Measure | kiss_fft off | kiss_fft on | FFTW off | FFTW on |
|---|---:|---:|---:|---:|
| Idle program | 57.82 | 33.54 | 43.23 | 33.99 |
| Probe, DATAC16 | 19.20 | 8.93 | 12.10 | 8.71 |
| Probe, DATAC15 | 19.20 | 8.97 | 12.13 | 8.80 |
| Probe, DATAC1 | 18.07 | 7.80 | 10.83 | 7.53 |
| Probe, DATAC17 | 13.03 | 6.10 | 8.20 | 5.90 |
| Probe, DATAC4 | 19.63 | 9.10 | 12.43 | 8.77 |

The two gains do not add. With the fold off, FFTW takes the probe to about
half on x86-64 and to about 0.63 on the Pi, and the idle program on the Pi
to 0.75. With the fold on, FFTW changes the Pi's idle program by less than
the spread between runs (33.54 and 33.99) and the x86-64 probe by a few
percent. With FFTW on, the fold still takes about 18 % off the x86-64 probe
and 21 % off the Pi's idle program. About 34 % of one core remains on the
Pi with both, of which the search is under 9; the rest was not profiled.

On the Pi the two builds ran one after the other, kiss_fft first, so the
comparison between them is weaker than off against on, which alternate
inside each build. The board read 50.5 C before the first build, 53.7 C
after the kiss_fft half and 53.2 C at the end, with `throttled=0xd0000` at
all three (no limit active at a reading). The clock read 1.4 GHz at the
first and last readings and 900 MHz at the one between the two halves. An
earlier run of the kiss_fft half alone gave 57.55 and 34.60 for the idle
program.

### Raspberry Pi 4 Model B (measured by the reviewer)

The pull request's reviewer measured a Raspberry Pi 4 Model B (arm64) with
`idle_cpu_probe DATAC16 60 0.40`: three alternating fold-off and fold-on
pairs for each backend, each run 60 s of noise, mean acquisition CPU as a
percentage of one core. All 12 runs reported zero false syncs. These are the
reviewer's figures, not a run of this branch's tools; the commands and the
tree used are in the pull request discussion.

| Transforms | Off | On | On, relative to off |
|---|---:|---:|---:|
| FFTW | 3.7 % | 2.4 % | 0.65 |
| kiss_fft | 6.3 % | 2.5 % | 0.40 |

The picture matches the Pi 3B+ above: the fold takes the acquisition search
down by about a third with FFTW and by about 60 % with kiss_fft, and with it
on the two backends land within 0.1 point of each other (2.4 and 2.5). The
reviewer also rebuilt the library and the paired tool for each backend on
x86-64: 71 targeted tests passed per backend, and over the nine cases and
25243 windows per backend the stock and folded searches made identical
decisions with both FFTW and kiss_fft.

## Limits

ThreadSanitizer was not run; the fold adds no thread. The Raspberry Pi 4
figures are the reviewer's; any other board remains unmeasured, and so does
where the rest of the idle CPU goes once the search is folded.

## How to reproduce

Build the modem library and the two new tests, then run them. Look for zero
failures in both test summaries. `make -C tests test` builds and runs the
whole unit suite in the same way.

```sh
make -C modem/freedv libfreedvdata.a -j8
make -C tests test_acq_fold_switch test_ofdm_acq_fold
(cd tests && ./test_acq_fold_switch && ./test_ofdm_acq_fold)
```

Build the CPU probe and run DATAC16 with the fold off and on. Its first
output line after the header says `acquisition fold: off` or
`acquisition fold: on`; compare the CPU figures and check the false syncs.

```sh
make -C utils idle_cpu_probe
utils/idle_cpu_probe DATAC16 600 0.40
MERCURY_RX_ACQ_FOLD=1 utils/idle_cpu_probe DATAC16 600 0.40
```

The Pi runs used each mode's stock threshold (0.40 for DATAC16 and DATAC15,
0.10 for DATAC1 and DATAC17, 0.50 for DATAC4) and 600 s of noise per run;
the first x86-64 runs used 1200 s of noise.

For the paired comparison, run:

```sh
utils/acq_fold_paired.sh --quick --jobs 4
utils/acq_fold_paired.sh --jobs 4
```

The quick run with --jobs 4 took 54 s wall and covers 25243 windows with 0
differing.
Without `--quick`, the full run took 37 min 41 s wall with 4 jobs on 4 cores.
With one job it takes about 2 h 21 min.
A `PAIRED` line reports the comparison for one case. The `TOTAL` line
aggregates the cases and windows and reports `differing`, `near_tie`,
`real_diff`, `coarse_chk`, `coarse_diff`, `coarse_max_rel` and
`failed_cases`; the full run's line is quoted above.

Run `utils/acq_fold_measure.sh` from the repository root on the Linux board
to be measured, without root. It is local only: it builds, runs the
acquisition tests, alternates the probe and idle program with the fold off
and on, and writes `acq-fold-report.txt`. Inspect the `TEST`, `PROBE`,
`IDLE` and `SUMMARY` lines and the temperature and throttling checkpoints.
`ACQ_FOLD_AUDIO_S` and `ACQ_FOLD_IDLE_S` set the probe audio and idle window
lengths.

```sh
bash utils/acq_fold_measure.sh
```
