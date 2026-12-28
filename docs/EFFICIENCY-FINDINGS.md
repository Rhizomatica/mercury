# Efficiency and performance: throughput, airtime, and CPU on `mercuryv2` at `237481e7`

Measured 2026-11-12/13 on `mercuryv2` at `237481e7`, bench and simulation
only, no radio. **Freshness note (2026-11-14, extended 2026-11-19): trunk
has moved 62 commits and one release since (v1.9.24), including #545, which
changes the rung estimate to prefer data frames' readings (#501's fix),
#548, and #538 -- the very machinery these rows exercise. Since then #575
(clipped QAM16C2), #599 (DATAC17 and QAM16C2 on a faster 36-carrier
geometry, a ladder per bandwidth, and the start-rung thresholds moved --
DATAC17 7.0 -> 5.5 dB), #602 (rung 1 of BW2300 and BW2750 is a 2 kHz MFSK,
so DATAC15 is a BW500-only rung) and #621 (the 16-QAM preamble threshold
0.30 -> 0.10, which moves CCIR-fading figures such as the 1400 bps on Poor)
have changed the rungs themselves: §1's low-S/N rows, §3's DATAC17, QAM16C2
and DATAC15 rows and the ~1950 bps cap describe modes that have moved. §3
lists the bare freedv bursts, where QAM16C2 was 3.30 s / 1215 B and is now
about 2.85 s / 1185 B; `arq_mode_table`'s session slot (5.90 s / 1184 B for
DATAC17, 3.30 s / 1183 B for QAM16C2) is that burst plus a ~0.45 s margin,
not the same quantity. The tables below describe `237481e7`; re-running the
grid on current trunk is a rerun of the same drivers, not a rewrite.  §1
has that rerun for 1.9.27 ("1.9.27 (2026-12-03)").  §2 has a second table,
the whole airtime grid rerun on 2026-12-19 on the `v1.9.28` tag (`c336566a`,
2026-12-09) and on `mercuryv2` at `0e0ada31`, which is after 1.9.28 (#774, #793,
#794, #795 and #809 came in between; EFFICIENCY-FOLLOWUPS lists what each did);
§2's first table is still `237481e7`'s.  §2 also has the grid at `a15858a1`
(2026-12-25), where one change, #930, moves 8 of the 18 cells, and §3 has a
re-capture on the same date.  §1's throughput grid was rerun on 2026-12-28 on
`mercuryv2` at `1b37e021`, the freeze candidate ("At `1b37e021`"), and so was
the airtime grid, with the connect bench, in §2.  #785 (short messages climb off the
MFSK floor) merged on 2026-12-15 and was reverted the same day, so it is in no
table here.**
Three instruments: the integration harness
(`TestMercuryARQTransfer`, `MERCURY_CH_ENGINE=watterson`, fixed seeds), the
carousel simulator (`carousel_bench` with `SIM_STATS=1` and a new per-station
air/keydown line), and two CPU probes (`utils/modem_cpu_probe`, new, next to
`utils/idle_cpu_probe`). Raw rows: `docs/channel-figures/throughput_1.9.23.csv`
and `docs/channel-figures/efficiency_airtime.csv`.  The accounting csv is
the sweep's second pass: the first appended 180 rows in which the script
traffic never reached the bench, so its sparse and dense rows carry
bulk-shaped values; that pass is discarded, and the committed file holds
one row per (channel, traffic, seed).

## Answer

**The stack is CPU-cheap and channel-honest; the cost of a session is the
protocol around the data, not the modem.** Concretely:

- **Throughput is ahead of VARA's 2020 published figures at the SNRs that
  matter on HF, and behind them from ~21 dB up (AWGN).** On all three
  channels the 32 KB transfer runs 1.2-2.8x VARA's bps at 5-10 dB SNR3k;
  from there up the ladder's 16-QAM rung caps Mercury near 1950 bps on AWGN
  and 1400 on Poor while VARA climbs to 2330-4990, the crossing landing
  between 17 and 21 dB on AWGN and wandering around 1 on the CCIR grids.
  This is the same shape the 2020 comparison found, on a current build.
- **A message-session's airtime is mostly not data.** At `237481e7`, an 8 KB
  bulk transfer spends 68-89 % of its on-air time on data frames; an exchange
  of short messages on the same channel spends 23-72 %, the rest going to
  control frames (23-69 %), the keying overhead (5-8 %; see the note in §2) and
  silence (17-44 %) -- message traffic only; the bulk rows sit at the bottom
  of each range (overhead 3-7 %, silence 6-44 % overall).  The rerun at
  `0e0ada31` (§2's second table) moves it: data is 77-92 % of bulk air, 54-81 %
  of dense and 35-46 % of sparse, and control 4-16 %, 13-36 % and 44-55 %, so
  "mostly not data" now holds for sparse traffic only.
- **The modem is nowhere near the CPU wall.** Listening costs 1.5-3.3 % of
  a core per mode on x86; talking (encode + in-sync decode) 1.1-4.5 % as
  captured on 2026-11-16, QAM16C2 the expensive one. These are per-mode
  components, not a whole process: a running engine sums them --
  acquisition, the pattern detector, the waterfall, audio I/O. Scaled
  conservatively to a Pi 4 core the worst talking mode is still under a
  quarter of one core, and a measured whole-process reference on three Pi
  4 stations reads 25-30 % of one core mostly listening (section 3).

## 1. Throughput (integration harness, watterson engine)

Method: `MERCURY_CH_ENGINE=watterson`, `MERCURY_CH_FADING` one of
`ccir-good`/`ccir-poor` (awgn: no fading preset), `MERCURY_CH_NO` on the
same even grid the earlier sweep used (-20 to -40, 4 dB steps), payloads
4096 and 32768 bytes, seeds 1 and 2 (`MERCURY_TEST_SEED`, the fixed-channel
mode), one run per cell except where noted. SNR3k = -No - 14.82. Wall time
is go test's own measure of the test; bps is payload over wall minus
connect (the connect phase measured 7.8-7.9 s in every run). The csv's
`bytes_per_s` column is payload over the whole wall, connect included --
not this doc's bps. Every cell passed; no timeouts.

### Against the same cells on the earlier engine comparison

`throughput_old_vs_standard.csv` recorded wall seconds per cell (host
"mac"/"marvin", older build). Where cells match, the deltas are within
noise in both directions (-48 % to +30 %, median +4 %): **the throughput
this study's cells measure is the earlier study's**, and nothing in the
1.9.x scoring and teardown work moved it systematically. One cell moved in
kind, not degree: `ccir-poor` at No=-20 -- 4096 B, the cell the earlier
sweep logged as a 6882 s **failure** -- passes in 97 s now (seeds 1 and 2,
95 and 100 s).

### Against VARA's published 2020 figures

N5TW's IONOS comparison read from the charts (+-5 %), same channel
definitions and SNR3k convention as the standard presets. Our SNR points
sit 0.2-2.8 dB off VARA's 5 dB grid; the nearest point is used, so each
ratio carries that skew plus chart-reading error. n=2 seeds per cell, so
each row is a mean of two fixed realisations, not a distribution.

| arm | No | SNR3k | size | Mercury bps | VARA bps | Mercury/VARA |
|---|---|---|---|---|---|---|
| awgn | -20 | 5.2 | 32768 | 701 | 310 (5 dB) | 2.26 |
| awgn | -20 | 5.2 | 4096 | 451 | 310 (5 dB) | 1.45 |
| awgn | -24 | 9.2 | 32768 | 976 | 710 (10 dB) | 1.37 |
| awgn | -28 | 13.2 | 32768 | 1787 | 1510 (15 dB) | 1.18 |
| awgn | -32 | 17.2 | 32768 | 1933 | 1510 (15 dB) | 1.28 |
| awgn | -36 | 21.2 | 32768 | 1983 | 3150 (20 dB) | 0.63 |
| awgn | -40 | 25.2 | 32768 | 1954 | 4990 (25 dB) | 0.39 |
| ccir-good | -20 | 5.2 | 32768 | 295 | 170 (5 dB) | 1.74 |
| ccir-good | -24 | 9.2 | 32768 | 799 | 400 (10 dB) | 2.00 |
| ccir-good | -28 | 13.2 | 32768 | 755 | 870 (15 dB) | 0.87 |
| ccir-good | -32 | 17.2 | 32768 | 1284 | 870 (15 dB) | 1.48 |
| ccir-good | -36 | 21.2 | 32768 | 1639 | 1570 (20 dB) | 1.04 |
| ccir-good | -40 | 25.2 | 32768 | 1677 | 2590 (25 dB) | 0.65 |
| ccir-poor | -20 | 5.2 | 32768 | 552 | 200 (5 dB) | 2.76 |
| ccir-poor | -24 | 9.2 | 32768 | 866 | 490 (10 dB) | 1.77 |
| ccir-poor | -28 | 13.2 | 32768 | 853 | 950 (15 dB) | 0.90 |
| ccir-poor | -32 | 17.2 | 32768 | 1070 | 950 (15 dB) | 1.13 |
| ccir-poor | -36 | 21.2 | 32768 | 1406 | 1450 (20 dB) | 0.97 |
| ccir-poor | -40 | 25.2 | 32768 | 1386 | 2330 (25 dB) | 0.59 |

What it says: ahead at and below ~10 dB everywhere, and capped above -- on
AWGN at 25 dB Mercury holds 1954 bps against VARA's 4990. The crossing is
not a single figure: on AWGN Mercury is still ahead at 13.2 dB (1.18) and
17.2 dB (1.28), and falls behind only at 21.2 (0.63); on both CCIR channels
the ratio dips below 1 at 13.2, recovers at 17.2 (1.48/1.13), and sits near
1 at 21.2 -- around the crossing from 13 dB up. Some of the wobble is the
nearest-point choice: 13.2 and 17.2 dB compare against VARA's 15 dB figure. The 4 KB rows run 40-75 % of the 32 KB rows at the same SNR: the
fixed cost of a session (connect, ladder climb, disconnect, the polls
between turns) is paid whole by a small message. That cost is the next
section's subject.

### 1.9.27 (2026-12-03)

The same driver (`docs/channel-figures/throughput_sweep_cell.sh`), grid and
seeds, on the v1.9.27 tag (2433fa0d), on one x86 host.  All 72 cells passed;
the connect took 7.8-8.0 s in every one.  Raw rows:
`docs/channel-figures/throughput_1.9.27.csv`.  bps is payload over wall
minus connect, as above; each row is the mean of seeds 1 and 2.

| arm | No | SNR3k | size | 237481e7 bps | 1.9.27 bps | 1.9.27/237481e7 | VARA bps | 237481e7/VARA | 1.9.27/VARA |
|---|---|---|---|---|---|---|---|---|---|
| awgn | -20 | 5.2 | 32768 | 701 | 1274 | 1.82 | 310 (5 dB) | 2.26 | 4.11 |
| awgn | -24 | 9.2 | 32768 | 976 | 2053 | 2.10 | 710 (10 dB) | 1.37 | 2.89 |
| awgn | -28 | 13.2 | 32768 | 1787 | 2200 | 1.23 | 1510 (15 dB) | 1.18 | 1.46 |
| awgn | -32 | 17.2 | 32768 | 1933 | 2208 | 1.14 | 1510 (15 dB) | 1.28 | 1.46 |
| awgn | -36 | 21.2 | 32768 | 1983 | 2190 | 1.10 | 3150 (20 dB) | 0.63 | 0.70 |
| awgn | -40 | 25.2 | 32768 | 1954 | 2191 | 1.12 | 4990 (25 dB) | 0.39 | 0.44 |
| ccir-good | -20 | 5.2 | 32768 | 295 | 893 | 3.03 | 170 (5 dB) | 1.74 | 5.25 |
| ccir-good | -24 | 9.2 | 32768 | 799 | 1186 | 1.48 | 400 (10 dB) | 2.00 | 2.97 |
| ccir-good | -28 | 13.2 | 32768 | 755 | 2146 | 2.84 | 870 (15 dB) | 0.87 | 2.47 |
| ccir-good | -32 | 17.2 | 32768 | 1284 | 2164 | 1.69 | 870 (15 dB) | 1.48 | 2.49 |
| ccir-good | -36 | 21.2 | 32768 | 1639 | 2190 | 1.34 | 1570 (20 dB) | 1.04 | 1.39 |
| ccir-good | -40 | 25.2 | 32768 | 1677 | 2181 | 1.30 | 2590 (25 dB) | 0.65 | 0.84 |
| ccir-poor | -20 | 5.2 | 32768 | 552 | 1129 | 2.05 | 200 (5 dB) | 2.76 | 5.64 |
| ccir-poor | -24 | 9.2 | 32768 | 866 | 1064 | 1.23 | 490 (10 dB) | 1.77 | 2.17 |
| ccir-poor | -28 | 13.2 | 32768 | 853 | 1549 | 1.82 | 950 (15 dB) | 0.90 | 1.63 |
| ccir-poor | -32 | 17.2 | 32768 | 1070 | 1410 | 1.32 | 950 (15 dB) | 1.13 | 1.48 |
| ccir-poor | -36 | 21.2 | 32768 | 1406 | 1766 | 1.26 | 1450 (20 dB) | 0.97 | 1.22 |
| ccir-poor | -40 | 25.2 | 32768 | 1386 | 1628 | 1.18 | 2330 (25 dB) | 0.59 | 0.70 |
What it says:

- **Faster in every 32 KB cell** (the 33 that both runs passed): 1.10-3.03x the bps of 237481e7.  The big
  steps are where a session used to fall back or fail rounds: 5-9 dB on
  every channel (1.23-3.03x) and 13 dB on both CCIR channels (2.84x Good,
  1.82x Poor).  4 KB transfers are faster too, in 35 of 36 cells over both
  seeds (one CCIR Good cell at 9 dB lost, 70 s against 62 s).
- **The ceiling barely moved**: from 13 dB up a 32 KB transfer stops at
  about 2.2 kbps on all three channels (1.95 before).  That is the 16-QAM
  rung, and now the whole of the gap above 20 dB: against VARA's 2020
  figures 0.44x at 25 dB on AWGN (0.39 before), 0.84x on CCIR Good, 0.70x
  on Poor.  Below 20 dB Mercury is ahead on every channel, 1.5-5.6x.
- **Short messages still pay the session's fixed cost**: 4 KB runs at
  0.41-0.61 of the 32 KB rate at the same SNR (0.40-0.75 before).

### At `1b37e021` (2026-12-28): the freeze candidate

The same driver, grid and seeds as 1.9.27 (72 cells, one x86 host, the
caller sent `COMPRESSION OFF`), on `mercuryv2` at `1b37e021` (the tip on
2026-12-28, the merge of #858).  All 72 cells
passed; the connect took 7.7-7.8 s in every one.  Raw rows:
`docs/channel-figures/throughput_1b37e021.csv`.  bps is as above (8 x payload
over wall minus connect, mean of seeds 1 and 2); the 4 KB cells are in the
csv.

**Compression has to be off for this comparison.**  Since #803 it is on by
default (the host's `COMPRESSION` command decides, and it is on until the host
says `OFF`), and the harness sends a repeating string, which compresses to a few
frames.  The same grid with the default, in
`throughput_1b37e021_compression_default.csv`, finished a 32 KB transfer in
about 24 s (an impossible 16 kbps) and says nothing about the link.  Set
`MERCURY_TEST_HOST_CMD_A="COMPRESSION OFF"` (or `MERCURY_TEST_PAYLOAD_RANDOM=1`)
for a link rate.

| arm | No | SNR3k | size | 1.9.27 bps | `1b37e021` bps | ratio | VARA bps | `1b37e021`/VARA |
|---|---|---|---|---|---|---|---|---|
| awgn | -20 | 5.2 | 32768 | 1274 | 1309 | 1.03 | 310 (5 dB) | 4.22 |
| awgn | -24 | 9.2 | 32768 | 2053 | 2120 | 1.03 | 710 (10 dB) | 2.99 |
| awgn | -28 | 13.2 | 32768 | 2200 | 2218 | 1.01 | 1510 (15 dB) | 1.47 |
| awgn | -32 | 17.2 | 32768 | 2208 | 2218 | 1.00 | 1510 (15 dB) | 1.47 |
| awgn | -36 | 21.2 | 32768 | 2190 | 2217 | 1.01 | 3150 (20 dB) | 0.70 |
| awgn | -40 | 25.2 | 32768 | 2191 | 2199 | 1.00 | 4990 (25 dB) | 0.44 |
| ccir-good | -20 | 5.2 | 32768 | 893 | 1199 | 1.34 | 170 (5 dB) | 7.05 |
| ccir-good | -24 | 9.2 | 32768 | 1186 | 1367 | 1.15 | 400 (10 dB) | 3.42 |
| ccir-good | -28 | 13.2 | 32768 | 2146 | 2155 | 1.00 | 870 (15 dB) | 2.48 |
| ccir-good | -32 | 17.2 | 32768 | 2164 | 2171 | 1.00 | 870 (15 dB) | 2.50 |
| ccir-good | -36 | 21.2 | 32768 | 2190 | 2199 | 1.00 | 1570 (20 dB) | 1.40 |
| ccir-good | -40 | 25.2 | 32768 | 2181 | 2199 | 1.01 | 2590 (25 dB) | 0.85 |
| ccir-poor | -20 | 5.2 | 32768 | 1129 | 1216 | 1.08 | 200 (5 dB) | 6.08 |
| ccir-poor | -24 | 9.2 | 32768 | 1064 | 1328 | 1.25 | 490 (10 dB) | 2.71 |
| ccir-poor | -28 | 13.2 | 32768 | 1549 | 1925 | 1.24 | 950 (15 dB) | 2.03 |
| ccir-poor | -32 | 17.2 | 32768 | 1410 | 1955 | 1.39 | 950 (15 dB) | 2.06 |
| ccir-poor | -36 | 21.2 | 32768 | 1766 | 1935 | 1.10 | 1450 (20 dB) | 1.33 |
| ccir-poor | -40 | 25.2 | 32768 | 1628 | 1883 | 1.16 | 2330 (25 dB) | 0.81 |

What it says:

- **No cell is slower than 1.9.27 at 32 KB**: 1.00-1.39x, median 1.03x.  The
  gains are on CCIR Poor from 9 to 25 dB (1.10-1.39x) and on CCIR Good at 5 and
  9 dB (1.34x, 1.15x); everywhere else (AWGN, CCIR Good from 13 dB, CCIR Poor
  at 5 dB) the two builds are within 8 %.
- **4 KB is mixed**: median 1.04x over the 18 cells, up to 1.57x (AWGN at 5 dB),
  and three cells 2-6 % slower (CCIR Poor at 9 dB 0.98x, AWGN at 13 dB 0.96x and at
  21 dB 0.94x).  Two seeds a cell: differences of a few percent are inside what
  the fixed seeds can hide.
- **The ceiling has not moved**: from 13 dB up a 32 KB transfer stops at about
  2.2 kbps on AWGN and CCIR Good, 1.9 on CCIR Poor.  `[arq] rung7` (64-QAM) is
  off by default and is not in this grid.  Against VARA's 2020 figures Mercury
  is ahead at every SNR to 17 dB (1.47-7.05x), and behind above 20 dB on AWGN
  (0.70x at 21 dB, 0.44x at 25 dB) and at 25 dB on the other two (0.85x Good,
  0.81x Poor).

## 2. Where the airtime goes (carousel simulator)

Method: `carousel_bench` with `SIM_STATS=1`, 10 seeds per cell, on six
channels; traffic is an 8 KB one-way transfer ("bulk"), an 8-message
exchange with turns every 2-4 s ("dense"), and five 30-byte writes spaced
~9 s ("sparse" -- a request/response or typed-terminal session). SIM_STATS
separates the control mode's (DATAC16) air from the data modes'; the "floor"
column is the residual against each station's total air: the MFSK floor frames,
if any, **plus the keying overhead** (110 ms head and 200 ms tail of every
keydown, the gaps between frames, the rounding of SIM_STATS).  Three of the
180 runs sent a floor frame (mode 100): `nvis` sparse seeds 1 and 5 (two frames,
27 s) and `nvis` dense seed 5 (one frame, 14 s).  That was found in #813's
review and checked by rebuilding `237481e7` with only `SIM_STAT_MODES` raised to
128, which counts them: all 180 finish times match the committed rows.  So the
column is overhead alone except in those runs, and the `nvis` sparse cell's
10.3 % is about 7.2 % overhead and 3.1 points of floor frames (the other rows
are 3.4-7.8 %).  The patterns are not in it: the sim's `air=` total leaves
pattern keydowns out. Raw rows in
`efficiency_airtime.csv`; the table is each seed's shares of both stations'
total air, mean over the 10 seeds (the csv's clean pass -- see the note at
the top).

Mean share of *on-air* time (both stations), and the silent share of the
session:

| channel | traffic | data % | control % | floor % | silent % of session | keys |
|---|---|---|---|---|---|---|
| awgn:0.02 | bulk | 68.5 | 24.3 | 7.3 | 9.1 | 7 |
| awgn:0.02 | dense | 40.0 | 52.8 | 7.2 | 29.1 | 30 |
| awgn:0.02 | sparse | 28.6 | 63.9 | 7.4 | 39.1 | 20 |
| cliff:8 | bulk | 80.1 | 16.5 | 3.4 | 6.4 | 7 |
| cliff:8 | dense | 48.2 | 46.2 | 5.6 | 25.9 | 32 |
| cliff:8 | sparse | 24.8 | 67.6 | 7.6 | 40.5 | 20 |
| cliff:3 | bulk | 89.5 | 6.7 | 3.9 | 10.3 | 28 |
| cliff:3 | dense | 72.3 | 22.9 | 4.8 | 16.7 | 60 |
| cliff:3 | sparse | 23.0 | 69.2 | 7.8 | 41.1 | 20 |
| fade:8:0.5 | bulk | 78.7 | 16.9 | 4.4 | 14.9 | 23 |
| fade:8:0.5 | dense | 57.3 | 37.0 | 5.7 | 26.0 | 55 |
| fade:8:0.5 | sparse | 26.6 | 65.6 | 7.8 | 41.1 | 22 |
| fade:3:0.5 | bulk | 87.0 | 9.2 | 3.8 | 11.3 | 44 |
| fade:3:0.5 | dense | 70.1 | 24.8 | 5.1 | 19.4 | 97 |
| fade:3:0.5 | sparse | 30.7 | 62.1 | 7.2 | 40.4 | 27 |
| nvis | bulk | 78.1 | 17.6 | 4.3 | 16.6 | 128 |
| nvis | dense | 65.2 | 29.6 | 5.2 | 24.9 | 232 |
| nvis | sparse | 32.0 | 57.7 | 10.3 | 44.1 | 49 |

What it says:

- **Message traffic pays a control tax bulk never sees.** Bulk keeps data
  at 68-89 % of air; the same channel carrying short messages spends 23-69 %
  of its air on DATAC16 control frames, the sparse session up to 69 %. The sparse session is the worst
  case by design -- each small write lands in a session whose turn
  machinery (poll, ack, handover) costs more than the payload.
- **The silent share is 6-44 %.** A session's wall time is not its air
  time: between 6 % (clean fast channel, bulk) and 44 % (quiet channel,
  sparse writes) of the session is nobody keyed. The sparse cases are
  #495's regime -- the caller holding its next keydown for a response slot
  nothing came in -- and their silent share is what the early slot release
  buys back.
- **Bytes per keydown collapse with message size**: ~1138 B/keydown for
  bulk on awgn (288 on cliff:3) against 3-7 for the sparse script's writes
  (150 B over 20-49 keydowns). The per-keydown fixed cost (lead, tail, poll, the answer
  round trip) is what that number is dividing by.
- These shares are simulator numbers; the integration runs corroborate the
  totals (their bps above is payload over the same wall) but not the split
  -- no integration log records air per mode today. A `-L` timing log
  parsed the way `onair_logs.py` does would close that; not done here.

### After 1.9.28 (2026-12-19): the whole grid again, on the release and on trunk

The same grid (`airtime_sweep.sh`, `airtime_parse.py`: six channels, bulk, dense
and sparse, seeds 1-10, 180 runs) twice, each time with #812 (the `SIM_STATS`
fix, `99067716`): on the `v1.9.28` tag (`c336566a`, 2026-12-09, with #812's
`sim_channel.c`, parser and sweep put on top of it), and on `mercuryv2` at
`0e0ada31` (2026-12-18).  The second is 1.9.28 plus what merged after it, among
others #774, #793, #794, #795 and #809; the two builds print the same version
and give different results (65 of the 180 runs differ in session time), so the
tables below name the commit.  All 360 payloads came back intact.  Before that
fix `sim_channel.c` kept counters for mode ids below 32 only, so the MFSK modes
(100-104), PSK3 (110), the short control frame PSKC (111) and QAM64C2W (32) were
never counted and their airtime fell into the residual; a run made on `mercuryv2`
then read control and data low.  The table's own rows (`237481e7`, which has
neither PSK3 nor PSKC) are not affected by that.  Raw rows:
`efficiency_airtime_v1.9.28.csv` (the tag) and `efficiency_airtime_0e0ada31.csv`,
with two columns more than the old file (`floor_air`, the floor frames alone,
and `pattern_air`).  Reproducing them needs #812 (merged 2026-12-21); its
`airtime_sweep.sh` writes to `efficiency_airtime_sweep.csv` (`OUT=...` changes
it) with the fourteen-column header.

The parser's classes: control is DATAC16 (23) and PSKC (111); the floor is the
MFSK floors (100, 102, 103); every other listed mode is data, PSK3 (110) and the
2 kHz MFSK (104, rung 1 of BW2300 and BW2750) included.  Each cell is
`237481e7` -> the `v1.9.28` tag -> `0e0ada31`; shares are of both stations'
on-air time (`air_a + air_b`), and silent is the share of the session's wall
time with nobody on the air, as before.  The `nvis` sparse "floor + overhead"
of 10 at `237481e7` includes about 3 points of floor frames (see above); no run
at the tag or at `0e0ada31` has a floor frame.

| channel | traffic | session s | data % | control % | floor + overhead % | silent % |
|---|---|---|---|---|---|---|
| awgn:0.02 | bulk | 53 -> 43 -> 43 | 68 -> 77 -> 77 | 24 -> 16 -> 16 | 7 -> 8 -> 8 | 9 -> 12 -> 12 |
| awgn:0.02 | dense | 202 -> 167 -> 167 | 40 -> 54 -> 54 | 53 -> 36 -> 36 | 7 -> 10 -> 10 | 29 -> 40 -> 40 |
| awgn:0.02 | sparse | 147 -> 122 -> 122 | 29 -> 40 -> 40 | 64 -> 49 -> 49 | 7 -> 11 -> 11 | 39 -> 52 -> 52 |
| cliff:8 | bulk | 76 -> 60 -> 60 | 80 -> 84 -> 84 | 16 -> 11 -> 11 | 3 -> 5 -> 5 | 6 -> 8 -> 8 |
| cliff:8 | dense | 232 -> 197 -> 197 | 48 -> 63 -> 63 | 46 -> 29 -> 29 | 6 -> 8 -> 8 | 26 -> 36 -> 36 |
| cliff:8 | sparse | 142 -> 120 -> 120 | 25 -> 38 -> 38 | 68 -> 51 -> 51 | 8 -> 11 -> 11 | 40 -> 53 -> 53 |
| cliff:3 | bulk | 368 -> 357 -> 361 | 89 -> 93 -> 92 | 7 -> 3 -> 4 | 4 -> 4 -> 4 | 10 -> 11 -> 10 |
| cliff:3 | dense | 572 -> 544 -> 545 | 72 -> 81 -> 81 | 23 -> 13 -> 13 | 5 -> 6 -> 6 | 17 -> 21 -> 21 |
| cliff:3 | sparse | 140 -> 118 -> 118 | 23 -> 35 -> 35 | 69 -> 53 -> 53 | 8 -> 12 -> 12 | 41 -> 54 -> 54 |
| fade:8:0.5 | bulk | 242 -> 211 -> 214 | 79 -> 86 -> 87 | 17 -> 9 -> 9 | 4 -> 5 -> 4 | 15 -> 17 -> 15 |
| fade:8:0.5 | dense | 446 -> 400 -> 415 | 57 -> 72 -> 73 | 37 -> 21 -> 20 | 6 -> 7 -> 7 | 26 -> 29 -> 28 |
| fade:8:0.5 | sparse | 160 -> 130 -> 130 | 27 -> 38 -> 38 | 66 -> 51 -> 51 | 8 -> 11 -> 11 | 41 -> 54 -> 54 |
| fade:3:0.5 | bulk | 567 -> 563 -> 481 | 87 -> 87 -> 89 | 9 -> 9 -> 8 | 4 -> 4 -> 4 | 11 -> 13 -> 10 |
| fade:3:0.5 | dense | 895 -> 808 -> 722 | 70 -> 78 -> 77 | 25 -> 17 -> 18 | 5 -> 5 -> 5 | 19 -> 21 -> 18 |
| fade:3:0.5 | sparse | 193 -> 182 -> 182 | 31 -> 35 -> 35 | 62 -> 55 -> 55 | 7 -> 10 -> 10 | 40 -> 52 -> 52 |
| nvis | bulk | 1470 -> 1053 -> 743 | 78 -> 85 -> 85 | 18 -> 10 -> 10 | 4 -> 5 -> 5 | 17 -> 20 -> 21 |
| nvis | dense | 2226 -> 1207 -> 805 | 65 -> 80 -> 80 | 30 -> 14 -> 14 | 5 -> 6 -> 6 | 25 -> 23 -> 22 |
| nvis | sparse | 381 -> 266 -> 266 | 32 -> 46 -> 46 | 58 -> 44 -> 44 | 10 -> 11 -> 11 | 44 -> 54 -> 54 |

The residual is split in the `0e0ada31` runs, which the old rows cannot be (they
have no `floor_air`; the tag's runs have the same split and no floor frame
either, and are in `efficiency_airtime_v1.9.28.csv`):

| channel | traffic | floor frames % | keying overhead % | pattern air s (not in the shares) | keys |
|---|---|---|---|---|---|
| awgn:0.02 | bulk | 0.0 | 7.8 | 0.0 | 7 |
| awgn:0.02 | dense | 0.0 | 10.0 | 0.1 | 30 |
| awgn:0.02 | sparse | 0.0 | 10.9 | 0.0 | 20 |
| cliff:8 | bulk | 0.0 | 4.9 | 0.0 | 7 |
| cliff:8 | dense | 0.0 | 8.1 | 0.1 | 32 |
| cliff:8 | sparse | 0.0 | 11.3 | 0.0 | 20 |
| cliff:3 | bulk | 0.0 | 4.0 | 4.5 | 28 |
| cliff:3 | dense | 0.0 | 5.7 | 3.4 | 64 |
| cliff:3 | sparse | 0.0 | 11.7 | 0.0 | 20 |
| fade:8:0.5 | bulk | 0.0 | 4.4 | 0.8 | 20 |
| fade:8:0.5 | dense | 0.0 | 6.5 | 0.8 | 56 |
| fade:8:0.5 | sparse | 0.0 | 11.3 | 0.0 | 22 |
| fade:3:0.5 | bulk | 0.0 | 3.9 | 5.1 | 38 |
| fade:3:0.5 | dense | 0.0 | 5.3 | 3.0 | 80 |
| fade:3:0.5 | sparse | 0.0 | 10.2 | 0.0 | 28 |
| nvis | bulk | 0.0 | 4.8 | 3.8 | 73 |
| nvis | dense | 0.0 | 5.6 | 3.4 | 94 |
| nvis | sparse | 0.0 | 10.7 | 0.0 | 42 |

What it says, and what it cannot:

- **The control share fell in all 18 cells and the data share rose in all 18**,
  at the tag and at `0e0ada31` alike.  The biggest drops (to `0e0ada31`) are the
  dense rows, 16.4 points on `awgn:0.02` (52.8 -> 36.4), 17.3 on `cliff:8`
  (46.2 -> 28.8), 16.7 on `fade:8:0.5` (37.0 -> 20.2) and 15.7 on `nvis`
  (29.6 -> 13.9); the sparse rows go from 58-69 % to 44-55 %.  The bench's readings (bulk, seed 1)
  are 12 dB on `awgn:0.02`, 8 on `cliff:8`, 3.0 on `cliff:3`, 7.5-9.9 on
  `fade:8:0.5`, 1.9-4.3 on `fade:3:0.5` and 10 on `nvis`, so the short control
  frame (#629, used from 3 dB) carries the control on all six, and only on
  `fade:3:0.5`, which straddles the threshold, does some still go on DATAC16: it
  has the smallest drop (bulk 9 -> 8 %, dense 25 -> 18 %).  That fits the short
  frame, but this run did not switch it off to see.
- **No run at the tag or at `0e0ada31` sent a floor frame.** The old "floor"
  column (3-10 %) was the keying overhead, apart from the three `nvis` runs
  above that did send one; it is 4-12 % of the on-air time in the `0e0ada31`
  runs: about 0.31 s a keydown (110 ms head, 200 ms tail) plus the gaps between
  frames and the rounding.  On a channel that reaches the MFSK floor (`cliff:-5`
  is one) the column would hold floor frames too; none of these six does.
- **On sparse traffic silence is now over half the session**, 52-54 % on all six
  channels (39-44 % before).  Part of that is the sessions shrinking, but the
  silent seconds of a sparse session grew too: 57.5 -> 64.0 s on `awgn:0.02` and
  `cliff:8` (57.6 -> 64.1 on `cliff:3`), 65.8 -> 70.9 on `fade:8:0.5` and
  78.1 -> 94.5 on `fade:3:0.5`; only `nvis` fell (166.9 -> 142.8), and the tag
  and `0e0ada31` agree on all six, so it was already there at 1.9.28.  A guess,
  not tested: the slots are still sized for DATAC16, so part of what PSKC saves
  becomes silence; if it is so, it is a candidate worth listing.
  Dense: silence rose on `awgn:0.02`, `cliff:8`, `cliff:3` and `fade:8:0.5`, and
  fell on `fade:3:0.5` (19 -> 18) and `nvis` (25 -> 22).  The sparse script's own
  9 s gaps (36 s) are part of the silence, so it is not all the protocol's.
- **Pattern air is counted as silence.** The patterns are in no total.  At
  `0e0ada31`: 5.1 s a session on average in the largest cell (`fade:3:0.5`
  bulk; the largest single session is 7.0 s, seed 2).  At the `v1.9.28` tag the
  largest cell is `nvis` bulk, 6.4 s, and the largest session 11.5 s.  About
  1 % of a session, on the channels that use them.
- **Which change moved what is only split in two.**  Between `237481e7` and the
  tag came the rung changes (#599, #602, #621), PSK3 (#628), PSKC (#629) and
  more; between the tag and `0e0ada31` came the climb and fall-back work of
  2026-12-15 (#774, #793, #794, #795; #785 is not in it) and #809.  `nvis` shows
  it most, and the tag column says when: bulk 1470 -> 1053 -> 743 s and dense
  2226 -> 1207 -> 805 s, so a little over half of the bulk gain (417 of 727 s)
  came with the release and the rest after it.  The tag and `0e0ada31` agree on
  every sparse row and on `awgn:0.02`; they differ in the bulk and dense rows
  of `nvis`, `fade:3:0.5` and `fade:8:0.5` (all ten seeds on the first two, 6-8
  on `fade:8:0.5`), in 10 `cliff:3` runs and in one `cliff:8` dense run (65 of
  the 180).  PSK3 carries data on `nvis`.
- **The mode split is the sim's**, as before; no integration log records air per
  mode.

### At `a15858a1` (2026-12-25): the grid again, and what moved it

The same grid and drivers (180 runs, all intact) on current `mercuryv2`, after
the 64 PRs merged since `0e0ada31` (#803 to #930).  Raw rows:
`efficiency_airtime_a15858a1.csv`.  Compression stays off in the sim unless
`CAR_COMP` is set, so the grid is like for like.  Over seeds 1-10, ten of the 18
cells are identical to `0e0ada31`, run for run: every sparse row, `awgn:0.02`,
`cliff:8` bulk and `fade:8:0.5` bulk.  The other eight differ, and one change
does all of it: #930 (Rafael's: the unsent pieces of a resent gap count once).
Three checks agree.  The grid at `15c3e4cf` (#928, the merge before) equals the
`0e0ada31` rows, and nothing merged after #930 moves a cell.  Head with #930
reverted gives the `0e0ada31` rows again, cell for cell, and differs from head
in those same eight.  And #883 (the caller's late data goes in place of its
ack), which one might suspect, changes nothing in this grid.

The first ten seeds overstate some of the small figures, so the table pools
seeds 1-60 (the other fifty were run afterwards, on the two builds on either
side of #930).  Paired by seed, geometric mean, 95 % interval:

| cell | session time | total air (A + B) | seeds shorter / longer |
|---|---|---|---|
| `cliff:3` dense | -5.0 % | -4.9 % [-5.3, -4.5] | 59 / 0 of 60 |
| `cliff:8` dense | -5.8 % | -6.3 % [-7.9, -4.8] | 52 / 2 |
| `fade:3:0.5` dense | -1.3 % | -1.7 % [-2.7, -0.6] | 33 / 14 |
| `fade:8:0.5` dense | -0.8 % | -1.1 % [-3.5, +1.3] | 16 / 12 |
| `nvis` dense | -0.3 % | +0.0 % [-0.8, +0.9] | 24 / 13 |

The gain is in the dense traffic, sessions with data both ways, and it is data
air that falls (`cliff:8` dense, seeds 1-10: 76.9 -> 69.2 s a session at the
median; control air is unchanged).  It is large and certain on the steady links
(`cliff:3`, `cliff:8`), small on `fade:3:0.5`, and not distinguishable from
nothing on `fade:8:0.5` and `nvis`; in the first ten seeds `fade:8:0.5` dense
read +1.3 % and `fade:3:0.5` dense -3.7 %, which the fifty more did not repeat.
The bulk rows move by 0.0 to 0.4 % (`cliff:3` -0.4 % [-0.6, -0.2], `nvis` -0.2 %
[-0.4, -0.1]; `cliff:8` and `fade:3:0.5` straddle zero), including `cliff:8`
bulk, which was identical over the first ten seeds and is not over sixty
(2 seeds shorter, none longer).  The sparse rows were run on seeds 1-10 only.

On the channels #930's own description uses (30 seeds, the bench's bulk 8 KB
transfer): `cliff:-5` -2.8 % of air, `doppler:0` -2.4 %, `doppler:-3` -3.6 %,
against the PR's -3.0 %, -2.6 % and -4.0 % from 400 seeds.  Its dense traffic
here differs from the PR's "file exchange" and the figures do not line up
(`cliff:-5` dense -7.6 % here, against -3.9 % there).  The earlier findings of
this section hold: the control share, the floor residual and the sparse rows
are unchanged.

### At `1b37e021` (2026-12-28): the grid and the connect bench

The same grid and drivers (180 runs, all intact) on `mercuryv2` at `1b37e021`,
after the merges since `a15858a1`.  Raw rows: `efficiency_airtime_1b37e021.csv`.
Compared run for run with `a15858a1` (seeds 1-10, 180 of 180 rows common):
14 of the 18 cells are identical.  The four that differ are all bulk or
`nvis` rows, in session time and total air together:

| cell | seeds identical | session time | total air |
|---|---|---|---|
| `nvis` bulk | 3 of 10 | -4.9 % | -3.3 % |
| `fade:8:0.5` bulk | 8 of 10 | -1.1 % | -1.2 % |
| `fade:3:0.5` bulk | 8 of 10 | +1.3 % | +1.3 % |
| `nvis` sparse | 6 of 10 | +0.1 % | -0.4 % |

(geometric mean over the seeds; ten seeds, so the small figures carry the same
caution as the 0e0ada31 comparison above.)  I did not look for which merge does
it.

`tests/conn_bench` (connect and hang-up, seeds 1-8, one row a seed): the
caller is connected at 8.5 s on every channel and the callee at 10.5 s, except
12.4 s at `fade:0:0.5`; the hang-up takes 12.0 s (13.8-13.9 s at `fade:0:0.5`);
no unconfirmed bytes and no collisions in any run.  `nvis` is the exception:
the connect took 20.3 or 30.0 s in some seeds (callee 22.3 or 32.0 s), and the hang-up 22.5 s in
some.  The fixed cost of a session on a clean channel is therefore still about
20 s of connect and hang-up.

## 3. CPU (utils/modem_cpu_probe, utils/idle_cpu_probe)

Method: x86 (this bench box), one core, `CLOCK_PROCESS_CPUTIME_ID`.
Talking: 200 bursts per mode, raw-data encode and `freedv_rawdatarx` in
sync at +10 dB SNR3k awgn, sync held across frames (steady state; the
first burst's acquisition amortised away).  Re-measured 2026-11-16 with
the probe's timing fixed (Pedro's review, #552): the channel is built
outside the timed region, the gap's noise is no longer added twice, the
receiver's last chunk is zero-filled, and tx is priced per burst second.
This box runs the build ~1.5x slower today than on 11-12 -- the old probe
run today scales the same, so the day, not the fix, moves the absolutes;
the ratios are the finding. Listening: `idle_cpu_probe`,
120 s of noise per mode, stock threshold. The MFSK floor is a different
modem and is not in this table (its detector's CPU is
`pattern_probe`'s cpu mode; its LDPC decode is in `mfsk_rx_probe`'s
territory).

| mode | bytes/frame | air s/frame | encode CPUx | decode CPUx | idle CPU% |
|---|---|---|---|---|---|
| DATAC3 | 128 | 3.41 | 0.005 | 0.006 | 2.5-3.1 |
| DATAC1 | 512 | 4.40 | 0.006 | 0.008 | 3.0-3.2 |
| DATAC17 | 1182 | 6.93 | 0.006 | 0.010 | 2.6-3.0 |
| QAM16C2 | 1215 | 3.30 | 0.007 | 0.038 | 1.5-1.6 |
| DATAC16 (control) | 16 | 3.30 | 0.005 | 0.010 | 2.7-3.3 |
| DATAC15 | 32 | 3.96 | 0.005 | 0.010 | 2.5-3.3 |
| DATAC4 | 56 | 5.39 | 0.005 | 0.009 | 2.3-3.0 |

CPUx = CPU seconds per second of audio (multiply by 100 for percent of one
core; tx is per burst second, rx per audio second including the 0.1 s
gaps). All 200 of 200 frames delivered per mode; every mode decodes on
this channel, so no row is the CPU of a decoder that never commits a
frame.

What it says:

- **The modem is not the bottleneck on any hardware this project targets.**
  Full-duplex talking is 1.1 % (DATAC3) to 4.5 % (QAM16C2) of one x86 core
  as captured on 2026-11-16 -- the 11-12 box state read ~0.7-2.9 % for the
  same build; listening 1.5-3.3 %. These are per-mode components, not a
  whole process: a running engine sums them -- acquisition, the pattern
  detector, the waterfall, audio I/O. A Pi 4 core is conservatively 3-5x
  slower per clock on this kind of DSP, which puts the worst talking case
  -- QAM16C2 encode plus decode -- under a quarter of one core. For a
  measured whole-process reference, three Pi 4 HERMES stations read 25-30 %
  of one core for the whole Mercury process, mostly listening
  (`/proc/<pid>/stat`, ~10 h average and a 20 s idle window) -- newer
  builds than this capture, over RTP with the waterfall on, so not this
  configuration, but it is the number the scaled arithmetic should be read
  against, and it sits under a third of a core. A Pi runs the whole ladder
  with room for the UI, the TNC socket work and the audio stack.
- **QAM16C2's decode was the outlier** (3.8 % against 0.6-1.0 % for every
  other mode; no longer so, see the 2026-12-25 re-capture below): the
  1215-byte frame at 3.3 s air is the top rung's rate,
  paid for in decoder work. It is also the rung the ladder reaches least
  often on fading channels, so its cost is rare by construction.
- **Idle cost is flat across modes** (~1.5-3.3 %; 0.4-0.7 % on the faster box
  of the 2026-12-25 re-capture, the same shape): the acquisition search,
  not the payload demodulator, is what listening spends. That is why
  #455/#470's acquisition knobs traded whole idle percents -- and why the
  wider +-150 Hz search (2.5x idle CPU, OFFSET-ACQUISITION-FINDINGS) remains the
  largest CPU number in the project, still under a tenth of a core.

### Re-captured 2026-12-25, on `a15858a1`

The same probes (`modem_cpu_probe 200`, `idle_cpu_probe MODE 120`, stock
threshold) on an AMD Ryzen 9 5900XT, one core, LDPC decoder avx2.  This is a
different box from the table above, so its absolutes are not comparable with
that one's: the build of 2026-11-17 (`a58c8288`, the probe's fixed timing) was
run on this same box for the comparison, and reads 2 to 4 times lower than the
table above, which is the box.  Head is the median of three runs (run to run
within about 1 %); the 2026-11-17 column is one run.  The rows are today's modes
(QAM16C2 1185 B in 2.88 s and DATAC17 1186 B in 5.44 s, not 1215 B in 3.30 s
and 1182 B in 6.93 s).

| mode | bytes/frame | air s/frame | encode CPUx | decode CPUx | decode at 2026-11-17 | idle CPU% | idle at 2026-11-17 |
|---|---|---|---|---|---|---|---|
| DATAC3 | 128 | 3.41 | 0.0016 | 0.00095 | 0.0017 | 0.6 | 1.2 |
| DATAC1 | 512 | 4.40 | 0.0018 | 0.0013 | 0.0023 | 0.5-0.6 | 1.2 |
| DATAC17 | 1186 | 5.44 | 0.0020 | 0.0014 | 0.0027 | 0.4 | 1.2 |
| QAM16C2 | 1185 | 2.88 | 0.0020 | 0.0023 | 0.0101 | 0.4 | 0.7 |
| DATAC16 (control) | 16 | 3.30 | 0.0016 | 0.0020 | 0.0027 | 0.7 | 1.3 |
| DATAC15 | 32 | 3.96 | 0.0016 | 0.0019 | 0.0025 | 0.7 | 1.3 |
| DATAC4 | 56 | 5.39 | 0.0016 | 0.0019 | 0.0024 | 0.7 | 1.3 |

- **Decode is 20 to 77 % cheaper than on 2026-11-17, and listening 43 to 67 %,
  on this box.**  The build at `0e0ada31` reads the same as head (within 4 %,
  `QAM16C2` -3.5 % the most), so the fall is between those two dates.  Checked
  a second way (the probe pinned to one core, the builds run in both orders,
  and at +4 dB as well as +10 dB, a build at a time): head against 2026-11-17
  reads 0.56 times on the three OFDM data modes, 0.22 on QAM16C2 and 0.75 to 0.80
  on the control modes, and the whole run takes 15.9 s against 22.0 s.  The
  fast (flat) LDPC decoder (#735, merged as #765) explains much of it: the build of 2026-12-06 with
  the decoder's switch off and on reads 0.40 times on QAM16C2 (0.0081 -> 0.0032),
  0.73 on DATAC17, 0.84 on DATAC1, 0.92 on DATAC3 and 0.96 to 0.99 on the
  control modes, which gain little from it.  It does not explain all of the
  fall: between 2026-12-06 and 0e0ada31 all seven modes read 17 to 39 % lower
  again (the control modes 0.0027 -> 0.0021), and I did not find which change
  did that.  At +4 dB, where the LDPC decoder iterates more, the
  2026-11-17 build reads 4.7 times head on DATAC17 and 9 times on QAM16C2
  (QAM16C2 delivers 0 of 100 frames at +4 dB on head, so its CPU there is a
  decoder failing, not one working).
  The receiver-CPU changes merged since `0e0ada31` barely move this table:
  #877 (PSK), #895, #902 and #914 (MFSK) act on modes it does not contain (the
  PSK control frame, the MFSK floor), and #881 (the OFDM demapper), the one
  that does reach it, shows as -3.5 % on QAM16C2 and less on the rest.
- **QAM16C2 is no longer the outlier.**  Its decode (0.0023) is now about equal
  to the control modes' (0.0019 to 0.0020) and 2.4 times DATAC3's.  The top
  rung's cost is the one that fell most (-77 %).
- **Talking is 0.26 to 0.42 % of one core** (encode plus decode) on this box,
  and listening 0.4 to 0.7 %.  The conclusion that the modem is not the
  bottleneck stands, with more room than the table above suggests.  This box is
  not a Pi: the scaled Pi 4 arithmetic of the bullets above is not repeated
  here, and nothing in this re-capture was run on one.
- The PSK control frame (`PSKC`) and the MFSK floor are still not in the
  table; #877, #895, #902 and #914 are about exactly those, and their CPU is
  not measured here.

## What this does not say

- Two fixed realisations per throughput cell (seeds 1 and 2): no
  distribution, no tails. The 2020 comparison's own four-seed spread on
  Poor at 25 dB was 857-1379 bps; our cells carry the same kind of
  variance the fixed seeds hide.
- The VARA figures are 2020 published numbers read off charts (+-5 %),
  of VARA HF 2300 -- not current VARA, and not VARA FM or VARA P2P.
- The airtime shares are the simulator's, at 12 dB nominal; a real band's
  noise, QSB and other stations will move the silent share up and the
  ladder's reach down.
- The CPU numbers are one x86 build, -O2; the scaled Pi 4 statement is
  arithmetic, not a Pi measurement -- the quoted 25-30 % whole-process
  reading is real Pi 4 stations, but newer builds than this capture, over
  RTP with the waterfall on. The absolutes carry the capture day's
  box state (2026-11-16, ~1.5x the 11-12 state, +-15 % run to run); the
  ratios and the margin conclusion do not.
- Two of the airtime cells are effectively n=2, not n=10: on awgn:0.02 and
  cliff:8 the bulk seeds give only 2 distinct outcomes -- the sim's seed
  barely perturbs those cells.
- The MFSK floor's CPU is not measured here (pattern_probe covers its
  detector; the LDPC decode path has no probe yet).

## Reproduce

```
make -C tests test_carousel carousel_bench          # the sim + bench
make -C utils modem_cpu_probe idle_cpu_probe        # the CPU probes
tests/carousel_bench 4 fade:3:0.5                   # bulk
SIM_STATS=1 CAR_SCRIPT='A30+0,B30+9000,A30+18000,B30+27000,A30+36000' \
  tests/carousel_bench 1 cliff:8                    # sparse writes
utils/modem_cpu_probe 200                           # the CPU table
utils/idle_cpu_probe DATAC16 120                    # one listening row
cd tests/integration && MERCURY_CH_ENGINE=watterson \
  MERCURY_CH_FADING=ccir-poor MERCURY_CH_NO=-24 \
  MERCURY_TEST_PAYLOAD_B=32768 MERCURY_TEST_SEED=1 \
  MERCURY_TEST_HOST_CMD_A="COMPRESSION OFF" \
  go test -run 'TestMercuryARQTransfer$' -v -count=1
```

`MERCURY_TEST_HOST_CMD_A="COMPRESSION OFF"` matters since #803: compression
is on by default and the harness's payload is a repeating string, so without it
the transfer is a few frames and the rate is not the link's.  Rows from before
1.9.28 (the 1.9.27 grid and earlier) were taken without compression.

The sweep drivers are checked in next to the rows they produced:
`throughput_sweep.sh` (one channel's grid column, calling
`throughput_sweep_cell.sh` per cell) and `airtime_sweep.sh` with
`airtime_parse.py` (the accounting rows).
