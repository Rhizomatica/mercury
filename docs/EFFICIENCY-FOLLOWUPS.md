# Throughput next: where the protocol can still gain

Reads [EFFICIENCY-FINDINGS.md](EFFICIENCY-FINDINGS.md) and asks the question
its numbers leave open: which of the losses it measured can a protocol change
buy back, and which are waveform ceilings no protocol change touches. Desk
analysis, 2026-11-14, on `mercuryv2` at `274bd5c9`; the candidate-A grid
measured 2026-11-15 against the same tree. Every claim below cites a row in
the efficiency tables, a findings doc, or a function of `carousel.c`.
**Since `274bd5c9`, `mercuryv2` has moved the rungs this doc reasons about:**
#575 (clipped QAM16C2, candidate C, merged), #599 (DATAC17 and QAM16C2 on a
faster geometry -- 5.90 s / 1184 B and 3.30 s / 1183 B in `arq_mode_table`
-- and a ladder per bandwidth, BW2750's topped by QAM16C2W) and #602 (rung 1
of BW2300 and BW2750 is a 2 kHz MFSK; DATAC15 stays rung 1 of BW500 only).
The measurements here and in FINDINGS are of the earlier build; where a
figure moved, the text says so.

**Update, 2026-12-17, `mercuryv2` at `d150d077` (after 1.9.28; revised
2026-12-21).** An audit of this doc against the code and the PRs, not a
re-measurement: no table in this doc was rerun, and in FINDINGS only §2's
airtime grid was (2026-12-19, on the `v1.9.28` tag and on `0e0ada31`; the
throughput grid's last rerun is 1.9.27, 2026-12-03). What
changed in the doc's claims: candidate E is partly built (#629, §E); candidate A and #603 (candidate G) were closed
unmerged on 2026-12-03 (§A, §G); candidate B's premise does not hold in the
carousel (§B); candidate D's main idea is already in (§D); and a new section
(§I) holds what the code says about time to connect against a scanning
gateway (#807).  The rung table, the control frame's size and time and the
700 ms and 900 ms guards quoted here still match `arq_protocol.c` and
`arq_protocol.h`; `[arq] rung7` is still off by default.  Among what merged
since the 1.9.27 grid (not all of it is listed: #736, #742, #747 and #752 are
also after it), the climb and fall-back work of 2026-12-15, none of it in the
grid: #794 (a rung is dropped after a
round that loses more than half; on air the rule fires, and transfer times did
not separate the builds), #793 (a round's lost head frames are counted: the
size was short in 27 % of the sim's rounds, 1.3 % after), #774 (steady-link
climb and `deaf_mfsk_keep`, both off by default) and #795 (an end whose
application hung up stops waiting for the peer's data).  #785 (short messages
climb off the MFSK floor; on air, weak direction: 2 kB took 29 % less time and
8 kB 12 % less, the strong direction a tie) merged the same day and was reverted
about 20 minutes later (`53a5b119`), because in the sim it slowed short messages
on lossy links (mean delay 83.3 -> 103.0 s on `cliff:-8` with the S/N read 3 dB
high, 52.2 -> 59.4 s on `cliff:-4` with 35 % loss).  It is not in `mercuryv2`;
#798 reapplies it, as a draft until those regressions are understood, so its
on-air gains are not in anything measured here.  The residue
decomposition below is the 1.9.27 grid's and is unchanged.

## The residue, decomposed

The 32 KB transfer at 25 dB AWGN measures 1954 bps. QAM16C2's raw piece rate
was about 2.6 kbps on the build that run measured (`arq_mode_table`: 1213 B
payload in 3.70 s, minus frame and segment headers), so the session achieved
**~75 % of the top rung** then. On current `mercuryv2` QAM16C2's slot is
1183 B in 3.30 s, about 2.87 kbps, and 1954 bps is **~68 %** of it (the
shape of the decomposition below does not change). (A frame-time note:
FINDINGS §3 lists the bare freedv bursts, measured at `237481e7` -- QAM16C2
1215 B in 3.30 s, DATAC16 16 B in 3.30 s -- while this doc quotes
`arq_mode_table`'s session slot, which is the burst plus a ~0.45 s margin,
with the payload minus headers. Both differ on purpose, DATAC16's slot at 14
B in 3.74 s and QAM16C2's at 1183 B in 3.30 s. #599 shortened QAM16C2's
burst to about 2.85 s (36 carriers, 1185 B), so today's 3.30 s slot shares
its number with §3's old burst by coincidence, not because the frame time
held.) The missing quarter -- about a third against today's table -- is, in
the order the efficiency report priced it:

- **the connect** (7.8–7.9 s of DATAC16 in every run, §1);
- **the climb** — the receiver starts every session cold, its per-level
  goodput table empty (`carousel.c`'s `rung[lv].sent/lost` die with the
  session), so early rounds run on low rungs until the probe economics
  (the link-adaptation comment above `PROBE_UP_DELIVERY` in `carousel.c`:
  "a probe costs one frame, a wrong climb costs a round") carry it up;
- **control frames between rounds** — the share the airtime table puts at
  6.7–24 % even for bulk;
- **the gaps the turns rules require** — Tg, D, and slot waits, the report's
  17–44 % silent share on message traffic (6–44 % with the bulk rows in);
  the hold-for-response part is #495's (§G).

And two ceilings protocol work cannot move:

- **the control waveform**: DATAC16 carries 14 B in 3.74 s, ~30 bps, and
  prices every CALL, ACCEPT, status and non-inline poll at one frame;
- **the top rung**: nothing above 16-QAM exists in the codec2 set. #599's
  BW2750 ladder tops out at QAM16C2W (1169 B in 2.85 s, about 3.3 kbps raw
  against QAM16C2's ~2.9) -- a wider geometry, not a higher order -- so the
  ceiling moved up on BW2750 but is still 16-QAM. That is why Mercury
  capped near 1950 bps on BW2300 at `237481e7` (before #599) where VARA
  reaches 2330–4990, pulling ahead from ~21 dB on AWGN (on the CCIR grids
  the two sit near 1 from 13 dB up; EFFICIENCY-FINDINGS §1).

## Candidates, ranked

| # | candidate | layer | expected gain | cost |
|---|---|---|---|---|
| A | per-peer rung memory | protocol, receiver-only, no wire change | measured below: -11 % clean, three of ten fade seeds to -17 %; +6 % cliff:8, +3..+18 % nvis | **closed unmerged 2026-12-03 (#570)**: slower on `cliff:8` in every seed and on NVIS in four of five |
| B | HARQ in the carousel's retx path | modem + protocol glue | large at low SNR and under fading, **if copies exist**: the carousel sends different codewords (§B) | medium, and the premise below needs a design pass |
| C | clipped QAM16C2 (2.0/1.0) | modem config, TX-only | fading crossover vs DATAC17 ~3 dB earlier | done: #575, merged 2026-11-17 (on air, 58 of 64 frames against none) |
| D | trim the connect handshake | protocol | ~4 s a session (an estimate) | the ACCEPT-as-first-poll part **is in** (§D); what is left is not measured |
| E | a short control burst | modem | much of the control share on message traffic (23–69 % at `237481e7`, 13–55 % at `0e0ada31`) | **done in part: the short control frame PSKC (#629, merged 2026-11-30)**, 14 B in 1.42 s against DATAC16's 3.30 s, to a peer that hears us at 3 dB or more; the connect and the weaker peers stay on DATAC16 |
| F | rungs above 16-QAM | modem config + ladder | closes the VARA gap above ~21 dB (AWGN) | done: 64-QAM rung 7 on BW2300/BW2750 (QAM64C2/W), off by default (`[arq] rung7`); Go harness, rung7 on against off: 0.79 of the time on white noise, 0.80 on CCIR Good, 1.04 on CCIR Poor ([MODES.md](MODES.md)) |
| G | the empty response slot after each keydown | protocol, turns timing | the largest single silence item on air: ~7 s per keydown (#495) | **#603 closed unmerged 2026-12-03** (the turns spec's never-keyed-together guarantee stays); #495 open; #806, a narrower route, parked 2026-12-16 (§G) |

### A. Per-peer rung memory

**Closed, 2026-12-03 (#570).**  Per-peer rung memory saved 11 % on a clean
channel, but it was slower on `cliff:8` in every seed and on NVIS in four of
five, so it was judged not to pay for the extra state; the branch (`rung-hint`)
is kept in case the idea comes back.  What follows is the grid it was judged on.

Measured against trunk, 6 channels x 5 seeds, bulk one-way, warm = the same
seed run again after its cold run wrote the hint (the prototype branch,
`MERCURY_RUNG_HINTS=<file>`; cold cells fresh):

| channel | cold median s | warm median s | median of per-seed deltas | per-seed delta |
|---|---|---|---|---|
| awgn:0.02 | 52.1 | 46.3 | **-11.1 %** | -11 x5 |
| cliff:3 | 361.7 | 361.7 | 0 | 0 x5 |
| cliff:8 | 75.0 | 79.4 | **+5.9 %** | +6 x5 |
| fade:3:0.5 | 575.6 | 521.6 | 0 | -12, 0, +2, -17, 0 |
| fade:8:0.5 | 199.0 | 199.0 | 0 | -16, 0, 0, 0, -4 |
| nvis | 1482.8 | 1646.5 | **+3.2 %** | +3, +18, +3, +10, 0 |

The wins are where a rung clearly delivers and the cold session spends early
rounds failing on the one above it; the fade seeds split — three of ten win
by 12–17 %, one by 4 %, one loses 2 %. The costs are deterministic, and they
are the design's real edge: on cliff:8, where the cold session never leaves
DATAC17, the hint buys nothing but re-aligns the poll schedule (+6 %, all
five seeds); on nvis, where nothing delivers above ~0.7, the hint steers
early rounds into re-measuring mid rungs and every seed pays (all five
slower or even). Seeding only what delivered (a rung that lost half its
frames seeds nothing) was needed even to get that far: the first cut seeded
DATAC1's 89 % loss into the next session's probe and it probed that rung
four times. The one -55 % fade win of the first, cap-limited grid did not
reproduce on the re-run; the table is the bounded result. And the original
estimate — "a stale hint costs one probe frame" — was too kind: on a channel
that moved, the cost is a few rounds of re-measuring.

That is why the branch ships **off by default**: `MERCURY_RUNG_MEMORY=1`
turns it on. Where the hint has something solid to say it buys a tenth of
the session (awgn, all five seeds) and takes three of the ten fade seeds by
12–17 %, a fourth by 4 %; where the channel never lets a rung deliver it
costs 3–18 %.
The open question for the on-air A/B is whether the hint should carry a
"settled" mark only when the top rung delivered cleanly, so a struggling
channel writes no hint at all — that keeps the clean and fade wins and
costs cliff:8 and nvis nothing, at the price of one more piece of state.

The link adaptation is the best-measured part of the protocol — per-level
delivery estimated from frame counts, dead levels verdict-ed, probes priced
one frame (`level_rate`, `level_goodput` and the probe rules in
`carousel.c`) — and it is reset to zero by every session end. What it
learned about a peer on a channel that changes over hours, not minutes, is
thrown away. Persisting it (keyed by peer callsign, decayed, written at
teardown, read at session start) seeds the estimator so a session between
the same two stations on the same band starts where the last one topped out.

Two properties make this safe. The receiver chooses the rung in this
protocol (CAROUSEL-TURNS §4), so the hint never crosses the wire — a Mercury
with memory interoperates with one without, in both directions. And the
existing gates still apply: a hint above what the current SNR estimate
supports is filtered by `level_allowed()` before it can cost anything, and a
stale hint that does get through costs a few rounds of re-measuring (the
grid above), never a wrong verdict. #545 improved what a session learns from
data frames' readings; this is the same idea one session earlier.

### B. HARQ in the carousel's retransmission path

**Status, checked against the code on 2026-12-17: the premise this section
was written on does not hold.**  It said the carousel's retransmissions map
one-to-one onto combining opportunities, and that what was missing was the ARQ
half (mark a retx of the same codeword, reset the soft buffer on new payloads,
hold one frame's LLRs).  They do not map: Chase combining adds the soft values
of bit-identical copies, and the carousel does not send copies.  It sends the
pieces of a block and then repair pieces, each its own codeword, and
`modem_apply_crc_seed` switches combining off for every carousel session for
exactly that reason ("consecutive carousel frames are different codewords,
never copies", `modem.c`; CAROUSEL-ARQ.md says the same).

What is true: the combining hook is in the vendored OFDM path and measured
(HARQ-FINDINGS: ~3 dB per doubling in AWGN, more under fading, where copies
fade independently; roughly half the frames rescued at the cliff where
single-shot delivers none).  The hook in the library is off by default, but
Mercury turns it on for the data modes (HARQ-FINDINGS, "ARQ integration --
LANDED"; `modem.c` has `MERCURY_HARQ=0` as the kill switch), so it combines
wherever copies exist, which in a carousel session they do not: a carousel
session never sends the same frame twice.
What B would take is a design decision, not glue: send an identical frame
again where the soft gain is worth more than the erasure code's repair piece,
or a different kind of combining.  Neither is costed here, and the
measurements above are the freedv layer's, not the carousel's.  The reason to
look at it is unchanged: it is the lever at the low-SNR fringe, where the MFSK
floor lives (and DATAC15 at BW500; since #602 rung 1 of BW2300 and BW2750 is
the 2 kHz MFSK, which has its own combining question).

### C. Clipped QAM16C2

Done: #575 merged on 2026-11-17 (CLIPPED-QAM16C2-FINDINGS has the
simulation; on air, 58 of 64 frames delivered against none). TX-side only,
interoperates with stock, fading goodput crossover vs DATAC17 ~3 dB earlier.

### D. Trim the connect

CALL then ACCEPT is one full DATAC16 round trip, 7.8–7.9 s, and the 4 KB
rows pay it whole — that is why they run at 40–75 % of the 32 KB rows'
bps. Letting ACCEPT carry the callee's first poll/status starts data one
control frame earlier; capability bits (HARQ support, hint availability)
could ride CALL rather than cost a separate exchange. Small money, but it
is the fixed cost every session pays.

**Status, 2026-12-17.**  The first of those is in the code: "The ACCEPT is
the carousel's first poll" (`arq_fsm.c`; CAROUSEL-ARQ.md, Connect): the
ACCEPT names the rung the caller's first round goes out on, and the caller
sends that round without waiting for another control frame.  The 1.9.27 grid
still measured the connect at 7.8–8.0 s in every cell, which is one CALL and
one ACCEPT on DATAC16 and the guards between them, so what is left of the ~4 s
estimate above is not measured: it is an estimate from the residue split.
The connect alone was re-read on 2026-12-26, on `82c8ee0b`, from the Go
harness's `CONNECTED after` line in the 16 KB runs of the rung-7 comparison:
on white noise (12 to 24 dB in 3 kHz, 132 runs) it is 7.8 s in 126 and 7.7 s in
6, so nothing has moved it since 1.9.27, and against a 57 to 70 s session it
is 11 to 14 %.  On CCIR Poor (60 runs) it averages 8.56 s, with a worst run of
30.8 s whose cause was not looked at.  Capability bits on the CALL:
the encryption offer already rides the CALL's session id, and the
payload-compression offer (#803, merged 2026-12-19) does; HARQ support and hint
availability have no bit.  How long the connect takes is a different
question from how likely it is to happen at all (§I).

### E and F. The waveform ceilings

**Status of E, 2026-12-17: partly built.**  #629 (merged 2026-11-30, eleven
days after this doc) put POLL, HANDOVER and STATUS on a short control frame,
PSKC: the control mode's 14 bytes on PSK3's three carriers, 1.42 s instead of
DATAC16's 3.30 s, chosen per frame when the peer says it hears us at 3 dB or
more (`ARQ_SNR_MIN_CTL_FAST_DB`).  The connect stays on DATAC16, and below that
S/N control stays on DATAC16 too.  Its own sweep (carrier S/N for 90 % delivered,
lower is better) has DATAC16 more robust by 4 dB on white noise (-6 against -2)
and by 1 dB on CCIR Moderate (+1 against +2), and PSKC by 1 dB on CCIR Poor (+1
against +2): it is the faster frame, not the more robust one.  #629 reports 0.865 of the session time on
the Go harness (8 kB, white noise and CCIR Moderate, 5-15 dB, 3 seeds; 17 of 18
faster) and 0.952 on the sim matrix, and has on-air runs (sBitx bench, 2026-11-25: 0.858 of `mercuryv2`'s time,
the geometric mean of 8 pairs, faster in all 8); the control share in FINDINGS
§2's first table predates it (see the second table, 13-55 % on message
traffic).  What is not built is the ~0.5-1 s burst this section asked for, nor
one that reaches the weak links, where control is still a 3.30 s DATAC16 burst
(3.74 s as a scheduled slot) against PSKC's 1.42 s (1.86 s).

Both belong upstream. E, a robust short control burst (~0.5–1 s), is what
would actually reclaim the control tax on message traffic — the turns work
already took the cheap half of it (inline polls: two keydowns per
request/response exchange instead of four, 16–32 % faster in the sim; the
0.64 s pattern ACK replacing the 3.7 s DISCONNECT frame). F, anything above
16-QAM at this code rate, is the only route to VARA's 4990 bps at 25 dB.
What is already in is a wider geometry (#599: QAM16C2W on BW2750, ~3.3 kbps
raw); what is still missing is a higher modulation order.
Both are codec2-scale projects; raising them upstream, with the efficiency
tables as the case, is worth more than any local patch.

### G. The empty response slot

#495 measured it on air (N3JXB to K7EK, 2026-11-07, both stations' logs
aligned to a few milliseconds): after each keydown the caller waits out an
empty response slot, ~7 s above the floor, before keying host data — the
largest single piece of the report's 17–44 % silent share on message
traffic. It is already being worked: #603 takes the slot as over once the
peer's keydown, had it come, would have been sensed (the prototype is
Pedro's `proto/early-slot-release` branch). The prototype's own commit
flags the price: it gives up the turns spec's never-on-the-air-together
guarantee, so it is a design decision, not a drop-in (off by default,
`car_set_early_slot`). The complementary lever needs no such trade: the #495 logs carry per-station
key-to-key latency, and the guards are compile-time constants
(`arq_protocol.h`: 700 ms channel guard, 900 ms post-ACK guard) sized for
one radio's switching latency — a guard derived from the measured peer is
protocol-side, and the INI route is closed (`channel_guard_ms` sits in the
config removed-keys list), so no operator knobs return.

**Status, 2026-12-17.**  #603 was closed unmerged on 2026-12-03: releasing
the empty slot early gives up the turns spec's guarantee that the two
stations are never keyed at once, and that guarantee stays for 2.0.  #495 is
still open.  The nearest route that keeps the guarantee, #806 (the callee's
ABORT DISCONNECT in the answer slot of a caller keydown it sensed), was parked
by its author on 2026-12-16: the rule takes the decoder losing sync as the
caller's keydown ending, a fade breaks that (reproduced in the sim, and in a
bounded variant of `AbortKey.tla`), and in 19 on-air trials it never keyed.  One thing it turned
up stands alone: the one-copy cut for a held ABORT DISCONNECT never ran, fixed
in #809 (merged 2026-12-17).  The guard-from-the-measured-peer lever above is
unchanged, and so is the #714 slot margin (the burst plus 200 ms), which is
on hold for an on-air measurement of how late a keydown end really is.

### I. Time to connect against a scanning gateway (#807)

Not a throughput loss: the chance that a CALL is heard at all.  A Winlink RMS
that scans bands (BPQ32) stays on a band only for its dwell (8 s a band in the
report, #807), and a CALL is caught only if the gateway's decoder locks onto it
(`arq_note_call_in_flight`) while it is there: the lock raises PENDING and the
host holds the scanner (`arrival_hold`).  The caller's schedule, from the code
(`arq_call_carrier`, `arq_protocol_call_interval_for_mode_s`): two CALLs on
the control mode (DATAC16, 3.74 s); the wait is 8 s after the first, but after
the second it is the floor's 24 s, because the ACCEPT may come back on the floor
(`call_answer_carrier`, #536), which is the 15 -> 45 s gap in the times quoted
below; then a CALL on the bandwidth's
floor (1 kHz MFSK, 13.5 s, 24 s interval), then, with `[arq] call_mfsk500` on
(the default), two on the 500 Hz MFSK (27 s, 37.5 s interval) in each group of
three.  The 500 Hz MFSK cannot hold a scanner at all
(`rx_inflight_call` excludes it: no stay on a channel is that long), and with
the default four retries (five CALLs, a 300 s cap) that leaves three that can.  The reporter saw
attempts at 0, 15, 45, 85 and 150 s against VARA's and ARDOP's every 3–4 s.

With `[arq] call_scanning` on (#810, merged 2026-12-18, **off by default**; only
the caller needs it and nothing on the wire changes), the caller's schedule is
different: the control-mode CALLs go out 5 s and 7 s in turn after the last one
ends, 9 to 13 s from start to start; every 8th CALL is on the floor, with the
full 24 s wait before and after it; a caller wider than 500 Hz sends none on
the 500 Hz MFSK; and at least 16 CALLs go out (about 4 minutes).  The cost is
on weak paths, against a callee that does not scan (#810's `conn_bench`, 40
seeds): the same 40 of 40 connect at 8.5 s on the strong channels, but 108 s
instead of 68 s on `cliff` -9 and -13 and `fade` -9, and none of 40 on `cliff`
-14 and -16 (the default connects all 40), which is why it is an option.

Status: #807 is closed (2026-12-20).  The maintainers first said that
`call_mfsk500 = false` swaps the 27 s CALLs for shorter ones that a scanner can
catch, and that a CALL every 6–9 s looked achievable (one takes 3.7 s and the
reply about 5 more).  The reporter then ran #810 on air against his RMS with
`call_scanning` on, on a strong signal (about +8 dB, dummy load): 10 attempts on
a 3-band, 8 s scan and 10 on a 5-band, 4 s scan, and every attempt that was not
stopped by hand connected, with a median of 27 s and the slowest 47 s (the
maintainers' reading of his log).  That is on air, but on strong signals only;
nothing is known on weak paths, where #810's sim shows the cost above, and the
simulator still has no scanning callee.  The CALL turn rules are modelled in
`specs/connect` (`CallHold`), which a faster cadence would have to keep.

## Two more, outside this doc's layer

Two candidates the report's numbers point at that this doc does not
develop, because both live above the protocol layer it measures:

- **Payload compression at the byte pipe.** Only part of the traffic this
  network carries compresses at the pipe: plain text does (2–4x), but NNCP
  packets are end-to-end encrypted — NNCP compresses before it encrypts,
  when it does at all — and Winlink B2F messages are already
  LZHUF-compressed, so a second pass gains neither. What the pipe can buy
  is a plain-text multiplier only, not a 2x on all real message bytes, and
  VARA has no compression, so whatever the measured ratio turns out to be,
  it is a differentiator the bps tables cannot see. Sizing it — the ratio
  on captured session payloads — is the prerequisite for ranking this
  against the modem gains in the table. It has since been sized and built
  (#506; section H above: the measured ratios, what does not compress, the
  CPU): the offer rides the CALL's session id and the answer an ACCEPT bit,
  as the encryption's do; it is on by default, and the host's `COMPRESSION OFF`
  ends it. It is not costed in the tables because it changes what they
  measure — bytes per message, not bps.
- **Session reuse across queued messages.** The 4 KB rows run at 40–75 %
  of the 32 KB rows' bps because connect and climb amortize badly over
  short payloads. But the application layer already reuses sessions where
  it can: uucico moves every queued job in one session, and a B2F exchange
  carries all of its proposals in one session — for those hosts the fixed
  cost is paid once per session, not once per message, and the candidate's
  gain shrinks to whatever is left between their sessions. The gain that
  remains is for hosts that open a session per message; which hosts do
  that, and how much of the real traffic they carry, is the sizing
  question, and it needs data before this can rank. Where it does apply,
  holding a session open compounds D and A directly. Fairness, the
  lost-peer watchdog and the turns model all have a say, so it stays
  unranked until someone designs it.

### H. Payload compression (#506)

Not a protocol candidate of the residue above: it shortens what the carousel
carries, not what a round costs.  The host's `COMPRESSION` command (on until
it says `OFF`, docs/TNC.md) and the CALL's offer negotiate
PPMd7 on a session (docs/CAROUSEL-ARQ.md); the numbers behind it, simulator and
this machine, and the integration harness's simulated channel; nothing on the
air.

**Airtime to deliver 8 KB** (`CAR_PAYLOAD_FILE`, `carousel_bench`, plain
against compressed with segments, geometric mean over 20 seeds at `15a5f812`;
the sim's `cliff:8` is a steady 8 dB link and `nvis` a slow, deep fade):

| payload (first 8 KB of) | `cliff:8` | `nvis` |
|---|---|---|
| English technical prose (docs/CAROUSEL-SPEC.md) | -49.2 % | -42.5 % |
| English technical prose (docs/MODES.md) | -49.9 % | -49.7 % |
| an x86-64 executable (/usr/bin/ls, 159 KB) | -65.8 % | -54.9 % |
| gzip data (`gzip -9` of docs/CAROUSEL-SPEC.md) | 0.0 % | 0.0 % |

Every run's payload came back intact.  Read these as "airtime to deliver
8 KB", not as a ratio, for two reasons.  First, 8 KB is four blocks plain and
two compressed, so on a steady link the figure moves in whole blocks: fifteen
8 KB windows of prose and C source, whose coded sizes run from 0.31 to 0.46 of
the original, all give -49 to -60 % on `cliff:8`.  Second, the start of a file
is not the file: the first 8 KB of `ls` (an ELF header) gives -66 % and its
64 KB figure below is lower, and on `nvis` the same fifteen windows range from
-42.5 to -54.1 %, so the `nvis` column carries about 6 points either way
from the choice of window.  The ratio is in a longer transfer (64 KB, 10 seeds,
`CAR_SIM_BYTES=65536`):

| payload (first 64 KB of) | `cliff:8` | `cliff:-3` | for reference: xz -9e |
|---|---|---|---|
| docs/CAROUSEL-SPEC.md | -67.1 % | -67.0 % | -64.7 % |
| /usr/bin/ls | -56.9 % | -57.0 % | -61.1 % |
| modem/modem.c | -73.7 % | -73.5 % | -71.9 % |

The xz column is not airtime: it is the share an outside compressor saves on
the same bytes, a check that the sim's airtime follows the data.  Compressed
blocks go out in segments (docs/CAROUSEL-ARQ.md) so that the application
hears them as they arrive; against one segment to a block that costs 1.4
to 1.6 points of time on the 8 KB prose and executable (20 seeds, five
channels), and at the longest wait the receiving application sees on the
sim's `cliff:-3`, 14.7 s against 70.3 s on the executable (`app_gap` in
`carousel_bench`).  The segment size itself (`CAR_SEG_ROOM`)
was swept from 96 to 2400 (#803): 96 and 128 cost 1.8 to 5.3 points of time
against 192, and a whole block to a segment gains at most the 1.4 to 1.6
points above, for a longer wait on weak links.

**What does not compress.**  Anything already compressed, or encrypted by the
application: a gzip,
a JPEG, an archive, and so a Winlink B2F message, whose own LZH
leaves about 1.1x.  Such a payload costs the tag byte a block: every block is
encoded, and goes compressed or stored, whichever carries more (#841).  In the
sim a message of random bytes takes as long as with compression off (1.001,
geometric mean over 15 channels).  Before, a block that did not shrink carried
only the bytes the coder had taken, and it took up to 7 % longer on weak
channels.  Encrypting does not cost the gain:
an encrypted session (`[crypto]`) compresses each record before it seals it.

**CPU** (`make car_comp_bench && ./car_comp_bench [file ...]`).  On a
Raspberry Pi 4, one core: prose and mail 3.0 to 3.3 MB/s each side, an
executable 2.4 to 2.6 MB/s, incompressible data 1.4 MB/s (it is still encoded,
or fed to the model).  On a Ryzen 9 5900XT: text 10 to 14 MB/s, incompressible
data 4.5 to 5.8 MB/s.  The channel moves at most ~2.5 KB/s, so the codec is
under 0.2 % of one Pi 4 core at its worst.  Memory is the
cost that does not scale down: two models of 4 MB a compressing session, none
otherwise (`CAR_COMP_MEM`).

**Short messages** (`CAR_SIM_BYTES` set to the size; the start of
docs/CAROUSEL-SPEC.md; plain against compressed).  On `cliff:8` nothing changes
below 800 bytes: the message goes in one frame either way.  On the steady weak
links (`cliff:-3`, `cliff:-5`, 20 seeds) airtime falls 14 to 39 % from 200
bytes up.  On `nvis` (100 seeds) the median seed is unchanged up to 400 bytes,
and single seeds run from 0.25 to 4.6 times plain, so no gain or loss is
detectable there; at 800 and 1600 bytes the median is 0.77 and 0.82 of plain,
and 63 and 92 of 100 seeds are shorter.  Through the real modem (the
integration harness, a payload taken from the middle of the file, SNR3k about
-2.8 dB, paired seeds): on a steady noise channel the transfer takes 18.5 %
less time at 800 bytes (7 seeds, 95 % interval -26 to -13) and 25.8 % less
at 1600 (8 seeds, -34 to -13); on the `itur-mdv` fading channel at 800 bytes
it is -9 % with an interval of -28 to +14 (12 seeds, and one seed runs from
87 to 245 s), which shows no effect either way.  One run of 16 with
compression off did not connect, before any data, and is left out.

**Where it does not help.**  The floor rung gains least (blocks of ~275 bytes:
the model has little to learn from in a block), and a session of short chat
lines has too few bytes to warm a model.  The floor rung was not measured
separately.

## What this does not say

- A's grid is measured (§A); D's gain is still an estimate from the
  residue decomposition, not a measurement.
- The residue split (climb vs control vs gaps) is not measured separately —
  the report prices the session whole. The A/B above prices the climb's
  share for candidate A only.
- B's numbers are the freedv-layer measurements under synthetic fading, not
  carousel-integrated ones; integration changes the retransmission pattern
  the combining sees.
- Everything here inherits EFFICIENCY-FINDINGS' caveats: fixed seeds,
  simulator airtime, chart-read VARA figures, no radio.

## Offer

Happy to take any of these as far as wanted: A was prototyped on the branch
`rung-hint` (#570, closed unmerged; the branch is on the author's fork, not
upstream: `datalink_arq/rung_hint.c`, half-weight seed at session
start, write at teardown, off by default — `MERCURY_RUNG_MEMORY=1` is the
switch, sim A/B via `MERCURY_RUNG_HINTS`); D is a connect-FSM change I can
measure the same way; B needs a design pass with Rafael and Pedro before
code; C is done (#575); G was #603 (closed unmerged; Pedro's
`proto/early-slot-release` prototype is still on upstream); E and F are
letters to write, and the efficiency tables are the case to attach.
