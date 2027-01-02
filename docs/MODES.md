# Mercury Data Modes

Mercury uses stock codec2 OFDM data modes and four of its own: `datac15` and
`datac16` (rate-1/3 `H_256_768_22` LDPC, 3-carrier narrowband geometry, for
operation below the floor of `datac4`/`datac13`), `datac17` (QPSK on
QAM16C2's codeword, for intermediate SNR), all defined in
`modem/freedv/ofdm_mode.c`, and a non-coherent 32-tone **MFSK** fringe modem
with its own backend (`modem/mfsk/`, [MFSK-PORT.md](MFSK-PORT.md)).
`QAM16C2` is ported from the Rhizomatica codec2 fork.

Every mode is centred on 1500 Hz audio, so one passband setting on the radio
suits them all.  MFSK's 32 tones, 31.25 Hz apart, span 1015.6-1984.4 Hz.  Up to
1.9.18 they sat at 1531-2500 Hz (a 2000 Hz carrier), which does not interoperate
with this placement; see "Protocol versions" in
[CAROUSEL-ARQ.md](CAROUSEL-ARQ.md).

## Where each mode is used

`mercury -l` lists the modes by index; `-m` and the TNC `MODE` command take
that index.

| Index | Mode | Payload B | Occupied Hz | In Mercury |
|---|---|---|---|---|
| 0 | DATAC1 | 510 | 1687 | ARQ rung 4 |
| 1 | DATAC3 | 126 | 562 | ARQ rung 3; default `-m` |
| 2 | DATAC0 | 14 | 562 | broadcast and tests only |
| 3 | DATAC4 | 54 | 250 | ARQ rung 2 (BW500) |
| 4 | DATAC13 | 14 | 187 | broadcast and monitor; no longer an ARQ mode |
| 5 | DATAC14 | 3 | 222 | broadcast and tests only |
| 6 | FSK_LDPC | 30 | — | experimental, tests only |
| 7 | DATAC15 | 30 | 187 | ARQ rung 1 (BW500) |
| 8 | DATAC16 | 14 | 187 | ARQ control (CALL, ACCEPT, polls, DISCONNECT, CQ) |
| 9 | DATAC17 | 1184 | 2250 | ARQ rung 5 (BW2300) |
| 10 | QAM16C2 | 1183 | 2250 | ARQ rung 6 (BW2300) |
| 11 | MFSK | 98 | 1000 | ARQ rung 0 (the floor); CALLs, control and tone patterns at the floor |
| 12 | MFSK500 | 98 | 500 | ARQ rung 0 of a BW500 session, and of a wider one connected on it (the deep floor); its CALLs, control and patterns at the floor |
| 13 | DATAC17W | 1170 | 2750 | ARQ rung 5 (BW2750) |
| 14 | QAM16C2W | 1169 | 2750 | ARQ rung 6 (BW2750) |
| 15 | DATAN1 | 243 | 562 | ARQ rung 4 (BW500) |
| 16 | QAM16N1 | 179 | 562 | ARQ rung 5 (BW500) |
| 17 | QAM16N2 | 242 | 562 | ARQ rung 6 (BW500) |
| 18 | MFSK2K | 98 | 2000 | ARQ rung 1 (BW2300, BW2750) |
| 19 | PSK3 | 133 | 1300 | ARQ rung 2 (BW2300, BW2750) |
| 20 | PSKC | 14 | 1300 | BW2300/BW2750 ARQ control to a peer that hears me at 3 dB or more |
| 21 | QAM64C2 | 1192 | 2250 | ARQ rung 7 (BW2300) |
| 22 | QAM64C2W | 1150 | 2750 | ARQ rung 7 (BW2750) |

An ARQ session runs each direction on rungs 0-7 of its bandwidth's ladder (0-6 on BW500),
starting on the rung the connect's SNR supports (`ARQ_SNR_MIN_*`, the
thresholds below) and moving on measured delivery
([CAROUSEL-ARQ.md](CAROUSEL-ARQ.md)).  Rung 3 is shared; each bandwidth
has its own floor and top, and BW2300/BW2750 their own rungs 1 and 2
and a rung 7:

| Rung | BW500 | BW2300 | BW2750 |
|---|---|---|---|
| 0 | MFSK500 | MFSK (MFSK500 on the deep floor) | MFSK (the same) |
| 1 | DATAC15 | MFSK2K | MFSK2K |
| 2 | DATAC4 | PSK3 | PSK3 |
| 3 | DATAC3 | DATAC3 | DATAC3 |
| 4 | DATAN1 | DATAC1 | DATAC1 |
| 5 | QAM16N1 | DATAC17 | DATAC17W |
| 6 | QAM16N2 | QAM16C2 | QAM16C2W |
| 7 | — | QAM64C2 | QAM64C2W |

BW2300's top rungs fit 375-2562 Hz, inside the 300-2700 Hz transmit passband
of radios like the IC-7100; BW2750's span 94-2844 Hz for radios that pass
3 kHz; BW500's 9-carrier rungs fit behind a 500 Hz filter.  A BW2300 or
BW2750 session that connected on a CALL on MFSK500 (the caller's fourth and fifth
at the default `RETRIES`, after its 1 kHz CALLs went unanswered) runs on the
deep floor: MFSK500 at rung 0, its bandwidth's modes above
([CAROUSEL-ARQ.md](CAROUSEL-ARQ.md), "The deep floor").

## Mode summary

In the spirit of the upstream
[codec2 README_data.md](https://github.com/drowe67/codec2/blob/main/README_data.md)
table.  Conventions: payload rate = (payload + 2 CRC bytes) × 8 / duration;
duration excludes the ~0.66 s preamble; FEC is (coded bits, data bits) after
shortening; MPP = multipath-poor channel (1 Hz Doppler, 2 ms delay spread),
single-frame bursts, 100 trials, "delivered" = acquired AND decoded.

| FreeDV Mode | RF bandwidth (Hz) | Payload data rate bits/s | Payload bytes/frame | FEC | Duration (sec) | MPP test | Use case |
|---|---|---|---|---|---|---|---|
| DATAC0  | 500  | 291 | 14  | (256,128)   | 0.44 | 70/100 at 0 dB ¹ | Reverse link ACK packets |
| DATAC1  | 1700 | 980 | 510 | (8192,4096) | 4.18 | 94/100 at 3.5 dB carrier (AWGN, see below) | Forward link data (medium SNR) |
| DATAC3  | 500  | 321 | 126 | (2048,1024) | 3.19 | 74/100 at 0 dB ¹ | Forward link data (low SNR) |
| DATAC4  | 250  | 87  | 54  | (1472,448)  | 5.17 | 90/100 at −4 dB ¹ ² | Forward link data (low SNR) |
| DATAC13 | 200  | 64  | 14  | (384,128)   | 2.0  | 90/100 at −4 dB ¹ ² | Reverse link ACK packets (low SNR) |
| DATAC14 | 250  | 58  | 3   | (112,56)    | 0.69 | 90/100 at −2 dB ¹ | Reverse link ACK packets (low SNR) |
| **DATAC15** | 200 | 68 | 30 | (768,256)  | 3.74 | 81/100 at −4 dB, 70/100 at −7 dB ² | Forward link data (very low SNR / fringe) |
| **DATAC16** | 200 | 42 | 14 | (640,128)  | 3.08 | 78/100 at −4 dB, 67/100 at −7 dB ² | Control/ACK packets (very low SNR / fringe) |
| **DATAC17** | 2250 | 1741 | 1184 | (16200,9720) shortened | 5.45 | 90 % reads 2.8 dB (AWGN) ³ | Forward link data (intermediate SNR) |
| QAM16C2 | 2250 | 3286 | 1183 | (16200,9720) shortened | 2.85 | 90 % reads 9.2 dB (AWGN) ³ | Forward link data (high SNR) |
| **DATAC17W** | 2750 | 2089 | 1170 | (16200,9720) shortened | 4.50 | 90 % reads 3.0 dB (AWGN) ³ | BW2750's rung 5 |
| **QAM16C2W** | 2750 | 3897 | 1169 | (16200,9720) shortened | 2.40 | 90 % reads 10.0 dB (AWGN) ³ | BW2750's rung 6 |
| **DATAN1** | 560 | 467 | 243 | (3072,2048) IRA | 4.15 | 90 % reads −1.7 dB (AWGN) ³ | BW500's rung 4 |
| **QAM16N1** | 560 | 639 | 179 | (3072,1536) IRA | 2.25 | 90 % reads 4.4 dB (AWGN) ³ | BW500's rung 5 |
| **QAM16N2** | 560 | 868 | 242 | (3072,2048) IRA | 2.25 | 90 % reads 5.9 dB (AWGN) ³ | BW500's rung 6 |
| **MFSK** | 1000 | ~60 | 98 | LDPC rate 8/16, N=1600 | ~13.5 | 50 % FER at −11.2 dB AWGN (DATAC15 −10.3 on the same harness) ⁴ | Fringe data and control (the carousel's floor) |
| **MFSK500** | 500 | ~31 | 98 | LDPC rate 8/16, N=1600 | ~26.2 | 90 % at −14.1 dB AWGN, −14.1 behind a 500 Hz filter, −10.4 moderate fading ⁵ | The floor of a BW500 session |
| **MFSK2K** | 2000 | ~122 | 98 | LDPC rate 8/16, N=1600 | ~6.56 | 90 % at −8 dB AWGN, −5 CCIR Moderate and Poor ⁵ | Rung 1 of BW2300/BW2750: twice the floor's rate for ~2 dB more under fading |
| **PSK3** | 1300 | 280 | 133 | (2172,1080) IRA | 3.86 | 90 % at −3.1 dB AWGN, +1.6 CCIR Moderate, +1.8 Poor, +8 NVIS (7 ms) ⁶ | Rung 2 of BW2300/BW2750: three differential QPSK carriers, no preamble |
| **QAM64C2** | 2250 | 4967 | 1192 | (16200,10800) shortened | 1.92 | 90 % reads 14.0 dB (AWGN) | BW2300's rung 7 |
| **QAM64C2W** | 2750 | 5750 | 1150 | (16200,10800) shortened | 1.60 | 90 % reads 14.2 dB (AWGN) | BW2750's rung 7 |
| **PSKC** | 1300 | 90 | 14 | (648,128) IRA | 1.42 | 90 % at −2 dB AWGN, +2 CCIR Moderate, +1 Poor (DATAC16: −6, +1, +2) ⁶ | The short control frame: PSK3's carriers, 24 markers a carrier; used only on good links |

⁶ `utils/psk_sweep psk3`, 80 frames a 1 dB point, on the axis of a steady
carrier at the transmitter's peak (the frame goes out 1.4 dB under it,
after the peak reduction in `modem/psk/mpsk.c`).  The receiver finds the
frame from its 12 marker symbols a carrier and the data's fourth power and
decodes it differentially, so it fades like the MFSK rungs rather than the
coherent OFDM ones: on the NVIS channel (ITU-R mid-latitude disturbed, 7 ms)
DATAC4 and DATAC3 never pass 60-68 % and ~50 % (`utils/rung_sweep`).  The
three carriers are offset in time (0, 25 and 55 of a symbol's 80 samples)
to lower the peaks before the clipping.
The peak here is the largest 8 kHz sample.  The clipped waveform goes about
2.1 dB higher between the samples, so the modem sends PSK3 and PSKC that much
lower, to drive the radio to the same peak as the other modes: at equal drive
these figures are 2.1 dB higher.

⁴ [MFSK-PORT.md](MFSK-PORT.md), "The fringe floor was the sync accept
threshold"; its sections have the fading figures and the rate ladder.

⁵ `utils/mfsk_channel_sweep.sh` (Watterson, 100 trials a point, SNR3k at
equal peak power); on the same harness the 1 kHz MFSK reaches 90 % at
−11.1 dB on AWGN and never decodes behind the 500 Hz filter.

³ `utils/rung_sweep`, 40 bursts a 0.5 dB point: the S/N the modem reports
where 90 % of frames decode on white noise (the reading equals the burst's
S/N since the maps were refit).  The 2.0 geometry; the MPP rows of the old
DATAC17 and QAM16C2 are in the section below.

¹ Upstream codec2 figures.
² Mercury bench (ch simulator, `--mpp`, Octave-generated fading file).  The
bench reproduces upstream DATAC13 exactly (90/100 at −4 dB) and DATAC4 within
0.5 dB (89/100 at −3.6 dB), so the DATAC15/16 rows are directly comparable.

## DATAC17 and QAM16C2: the fast end of the ladder

**2.0 geometry.**  DATAC17 and QAM16C2 now run on 36 carriers (375-2562 Hz),
a 4 ms guard and a pilot every 8 symbols, without edge pilots: DATAC17
1362 -> 1741 bit/s (+28 %), QAM16C2 2941 -> 3286 (+12 %), at the same
thresholds on white noise and CCIR Moderate/Poor (`utils/rung_sweep`; edge
pilots measured no difference faded).  BW2750's DATAC17W and QAM16C2W are the
same on 44 carriers (94-2844 Hz, +20 % and +19 %), BW500's DATAN1, QAM16N1
and QAM16N2 9-carrier modes on repeat-accumulate codes built by
`utils/ldpc_ira_peg.py`.  The DVB-S2 short codes of rates 2/5 to 4/5
(`utils/ldpc_dvbs2_gen.py`) are in the code table; rates 3/4 and up floor
under fading and are not used.

**16-QAM under fading: the preamble detector.**  The 16-QAM rungs (QAM16C2,
QAM16C2W, QAM16N1, QAM16N2) kept codec2's default preamble-detector
threshold, 0.30, where DATAC1, DATAC3 and DATAC17 use 0.10.  Under CCIR Poor
a fade over both the preamble and the postamble then lost the frame at any
S/N: QAM16C2 found 33 of 40 bursts from +18 to +28 dB (37 of 40 on
Moderate), QAM16C2W 30-34 of 40 (found, not delivered: the table below
counts delivered frames), and the unique word never failed
(`RS_DIAG=1 utils/rung_sweep`).  At 0.10 every burst is found; what is
still lost was found, passed the unique word and failed in the decode.

| Delivered (40 bursts) | +18/+20 dB | +23/+24 dB | +28 dB |
|---|---|---|---|
| QAM16C2, Poor (0.30 -> 0.10) | 19 -> 20 | 31 -> 36 | 32 -> 37 |
| QAM16C2, Moderate | -- | 37 -> 40 | 37 -> 40 |
| QAM16C2W, Moderate | 25 -> 32 | 32 -> 37 | 32 -> 38 |
| QAM16C2W, Poor | 20 -> 20 | 25 -> 30 | 29 -> 37 |

**QAM16C2W's own clip drive.**  QAM16C2W took QAM16C2's drive into the
clipper (`clip_gain1` 2.0, and its `amp_scale`, set for 36 carriers: the 44
carriers add ~0.9 dB into the clipper).  The in-band distortion left a few
of the code's parity checks unmet at any S/N, so every frame ran the LDPC
decoder to its 100 iterations: ~0.36 s a frame on a PC and ~0.8 s on a
Pi 4, where every other mode stops in 1-7 at 20 dB.  On the bench a
QAM16C2W frame behind a short control frame decoded ~0.8 s after its burst,
and the caller scored three such rounds lost before they came (2026-11-28).
Only the drive changes, to 1.8; `amp_scale` stays QAM16C2's, and the sweep
below and the SNR map were fitted at that drive.
At drive 1.8 a frame takes 10-13 iterations at ~18 dB, the peak-to-average
ratio is 6.4 dB (QAM16C2's 6.5), and it is better at equal peak on every
channel (`utils/rung_sweep`, delivered of 40 bursts; carrier S/N):

| QAM16C2W, drive 2.0 -> 1.8 | | | | |
|---|---|---|---|---|
| White noise | +14 dB: 9 -> 31 | 90 % at +14.4 -> +14.1 (80 bursts) | | |
| CCIR Moderate | +16: 6 -> 12 | +18: 24 -> 30 | +20: 34 -> 38 | +22: 38 -> 40 |
| CCIR Poor | +20: 20 -> 25 | +24: 31 -> 36 | +28: 34 -> 38 | +30 to +40: 35 -> 39 |

Its SNR map (`SNR_MAP_QAM16C2W`) is refitted on frames at the new drive:
the raw estimate now rises to 13.9 at 28 dB true, where it flattened at
12.5.

At 1.8 a frame still runs to the cap now and then (2 of 30 at 18 dB, 5 at
16).  So QAM16C2 and QAM16C2W stop at 50 iterations, not the code's 100: a
frame not settled by 50 almost never is by 100 (60 random frames a point:
QAM16C2W 59/60 either way at 11 dB, QAM16C2 56/60 against 57/60 at 10 dB),
and the worst decode is ~0.4 s on a Pi 4, inside the margin the caller's
round timer leaves past a burst.  The QPSK modes keep 100: DATAC17 at 3.5
dB delivers 40/60 at 50 against 44/60.

QAM16N1 and QAM16N2 under Poor, 160 bursts: equal or better at every point
(QAM16N2 113/125/126 -> 117/125/128 at +20/+24/+28 dB).  White noise is
unchanged, and no trigger came from 600 s of white noise or from DATAC1, 3,
4, 16 and 17 frames.

**A channel estimate per data cell.**  freedv gave each carrier one channel
estimate for a whole modem frame, the mean of the pilot rows before and
after it.  That averages a channel that turns between the two pilots
(CCIR Poor, 1 Hz) and carries the noise of two pilots alone.  DATAC17,
QAM16C2 and their W versions now estimate every data cell, on the receive
side only (the frames sent are byte for byte the same, so every version
still decodes every other):
- each pilot row is smoothed across carriers, [1 2 1] on the 16-QAM rungs
  and [1 2 3 2 1] on the QPSK ones, after the mean phase step from one
  carrier to the next (the timing offset inside the guard and the mean
  delay) is taken out, and put back after;
- each data row takes the straight line in time from this frame's pilot
  row to the next one's.

`utils/rung_sweep`, 40 bursts a point, seeds 7 and 11, the S/N where 90 %
of frames decode, on the axis of a steady carrier at the frame's peak:

| | White noise | CCIR Good | CCIR Poor |
|---|---|---|---|
| QAM16C2 | 14.4 -> 13.5 | 21.6 -> 20.2 | 23.6-25.6 -> 17.6-18.3 |
| QAM16C2W | 15.5 -> 14.4 | 22.5 -> 20.8-21.3 | 24.4-25.8 -> 19.1-19.3 |
| DATAC17 | 8.3 -> 6.3 | 16.9 -> 15.4 | 13.4 -> 11.0-11.4 |
| DATAC17W | 8.5 -> 7.4 | 17.2 -> 15.5 | 14.5 -> 11.9 |

QAM16C2's floor on CCIR Poor (185 of 200 frames at the top five points) is
gone, and no point on any curve delivers fewer frames.  The demodulator
costs ~3-5 % more (~15 µs a 160 ms modem frame on a PC); a frame then needs
fewer LDPC iterations, so a decode near threshold costs 24-38 % less.  The
cleaner symbols read 0.5-1.2 dB higher in the raw SNR estimate, so the four
maps were refitted, with knots down to the new thresholds; on CCIR Poor the
16-QAM rungs now report 0.5-3.7 dB higher, closer to the truth, where they
now decode.

**QAM16C2 and QAM16C2W.**  These modes also use the two-row path
search described below. The receiver computes the effect of the first
transmit clipper on the known pilot once at startup. Removing this
repeatable ripple from the channel estimate lets it distinguish a weak
second path from clipping distortion. The transmitted and acquisition
pilots do not change.

The timing loop tracks the strongest pilot peak. For the FFT window,
also look for a second local peak above 55% of the strongest and 10 to
28 samples away. A 3 ms echo, for example, leaves only 8 of the 32
prefix samples common to both arrivals. Keep the current window start
inside that common interval, allowing four samples at each edge where
possible. Without such a peak the original timing bounds apply. This
uses the fine timing search only; it does not move the acquisition peak
or change the clock correction.

Refine the dominant delay, then fit the first two paths together, as
close paths can pull the peak of the first one away from its true delay.
Keep the sequential fit if the two ramps are almost parallel. In addition
to explaining more than a quarter of the residual energy, the second
path must explain at least 0.4% of the original pilot energy; later paths
still need 2%. The fitted pilots use a 9 dB soft-decision scale instead
of 10 dB to avoid overconfidence in deep notches. This does not change
the reported S/N. If the search FFT is unavailable, use the three-carrier
smoother, its 10 dB scale and its original S/N map. The narrow and
64-QAM modes do not use this fit.

**DATAC1: fitting the paths.**  Its 27 pilots per row describe the same
paths across the band.  Each delayed copy is a phase ramp across carriers.
`cell_est` 3 finds the strongest delay in the summed power of the two
zero-padded inverse transforms, interpolates the peak between bins, fits
the complex gain separately on each row and subtracts that path.  Up to
three more paths can follow, each explaining at least a quarter of the
remaining energy.  The data cells use the same time interpolation as above.
The LLR scale and S/N map are for the resulting symbols.  No change to
the transmitted waveform, the acquisition thresholds or the ARQ ladder.
DATAN1 keeps its old estimates and LLR scale.

`utils/rung_sweep datac1`, 50 bursts per point and payload seed (61, 203),
with independent fading seeds (759834, 2512824).  On white noise at 3.5 dB
carrier S/N, about -0.7 dB from burst RMS power, 0 to 94 of 100 decode;
at 5 dB, 65 to 100.  On CCIR Poor at 8 dB, 60 to 92, but at 12 dB,
100 to 98.  These are single-frame results, not session throughput.

**DATAC17 and DATAC17W: paths and residuals.**  A fit of discrete
paths can miss two nearby echoes that resemble a single broad peak.
`cell_est` 4 refines the dominant delay, retaining sequential fits
and a 2% floor for secondary paths in both widths. Run the five-carrier
smoother on what is left in each pilot row, using the phase step of
the original pilots. Add half the smoothed residual to the fit before
interpolating in time. This keeps some of the signal between peaks
without putting back all the noise.

A short echo can still leave a phase offset on one carrier that
looks like extra noise in a packet-wide estimate. Rotate each QPSK
decision onto the positive real axis. On each carrier between two
pilot rows, subtract the mean quadrature component before measuring
noise. Include the weaker carriers as well. This changes the S/N
reading, not the symbols sent to the decoder. If the delay FFT is
unavailable, use the original five-carrier smoother, noise estimate
and S/N map. No extra LDPC decode or transmit change is needed.

The history below describes the 1.9.x modes.

Goodput, not raw bps, picks the ladder order.  Under the old stop-and-wait ARQ,
where every frame paid a ~5.3 s ACK cycle, that was DATAC1 ≈ 50 B/s, DATAC17
≈ 98 B/s, QAM16C2 ≈ 142 B/s; the carousel ranks rungs by measured goodput the
same way.  DATAC17 is a Mercury custom mode: QPSK on the same rate-0.6
`H_16200_9720` codeword QAM16C2 uses, shortened to np=61 so its 1180-byte
frame stays distinct from QAM16C2's 1213 bytes (frame sizes are kept
pairwise distinct across the mode table).  QAM16C2 is ported from the Rhizomatica codec2 fork
(dr-qam16-cport).  It is clipped like the other data modes (drive 2.0, no
make-up gain: peak-to-average ratio 6.7 dB).  Unclipped, as it ran until
1.9.24, it peaked 11.4 dB over its average, so a peak-limited transmitter
sent it 4.7 dB weaker than DATAC17 at the same setting and its +15 dB
operating point was out of reach where the QPSK modes' figures said it
was not.  The clip costs the decoder about 1 dB and gives the transmitter
almost 5: on the air, at a setting where DATAC17 read 10 dB, the unclipped
mode decoded 0 frames of 64 and the clipped one 58
([CLIPPED-QAM16C2-FINDINGS.md](CLIPPED-QAM16C2-FINDINGS.md)).  The figures
below were measured on the unclipped mode, each mode at its own average
power.

Measured MPP delivery (1 Hz Doppler, 100 single-frame bursts), same bench as
the DATAC15/16 tables (DATAC1 control row reproduces upstream within ~1 dB):

| SNR (3 kHz) | DATAC1 | DATAC17 | QAM16C2 |
|---|---|---|---|
| +2 dB  | 32 | —  | —  |
| +4 dB  | 72 | 3  | —  |
| +6 dB  | 93 | 54 | —  |
| +8 dB  | —  | 89 | —  |
| +10 dB | —  | 97 | 36 (+9.7) |
| +12 dB | —  | —  | 73 (+11.7) |
| +14 dB | —  | —  | 84 (+13.7) |
| +16 dB | —  | —  | 94 (+15.7) |

AWGN: DATAC17 100/100 at +5, 63/100 at +3; QAM16C2 100/100 down to +8.7.

**Thresholds (2.0).**  From DATAC3 up, each rung's `ARQ_SNR_MIN_*` is the
reading where 90 % of its frames decode on white noise plus about 1.5 dB,
the margin DATAC3 and DATAC1 keep, which lands about 2 dB over each rung's
goodput crossover with the rung below: DATAC17 5.5, QAM16C2 11.5, DATAC17W
6.5, QAM16C2W 13.5, DATAN1 0, QAM16N1 6, QAM16N2 7.5 dB.  The 64-QAM rungs
sit 2 dB over the rule, at 18 (QAM64C2) and 18.5 dB (QAM64C2W): under CCIR
Poor the reading is 4-6 dB under CCIR Good's at the same channel S/N, and a
lost 64-QAM probe costs about 13 s (an exchange for one rung-6 frame).  The 1.9.x values
(DATAC17 +7, QAM16C2 +13) were set on readings about 2 dB high.  The
carousel uses them for its start rung and its SNR gate.

## QAM64C2 and QAM64C2W: rung 7

Two 64-QAM configs in `modem/freedv/ofdm_mode.c`, FreeDV modes 31 and 32
(`mercury -l` 21 and 22), rung 7 of BW2300 and BW2750.  BW500 has no rung 7.

**Off by default: `[arq] rung7`.**  A station asks for rung 7 only with it
on; off, it never asks, and still sends rung 7 to a peer that does (the
receiver picks the rung, so the switch is each receiver's own and the ends
need not agree).  On air it has been tested on FM only (29.62 MHz, 2026-12-07):
sBitx to sBitx it works; sBitx (flat audio) into an IC-7100 on FM-D the
path read high enough for it but could not hold it, and 64 KB took 11-14 %
longer than with the same build capped at rung 6.  **Not yet tried on SSB**:
the HF bench never read above 15 dB.  Turn it on for a path that reads
above ~18 dB and stays there; the Go harness
(`MERCURY_TEST_RUNG7=1`) measures what it buys on a simulated channel.
The measurements below were made before they had mode IDs, through codec2's
custom slot (`utils/rung_sweep qam64c2`, `utils/qam16_papr_sweep qam64c2`).

- QAM16C2's and QAM16C2W's geometries (36 and 44 carriers, 16 ms symbols, a
  4 ms guard, a pilot every 8 symbols, the 168-bit unique word) with square
  Gray-labelled 64-QAM, the generic soft demapper, and the DVB-S2 short
  rate-2/3 code (`H_16200_10800`) shortened to the packet.
- QAM64C2: np 10, 1192-byte payloads, 1.60 s a frame in a keydown (5970
  bit/s in-burst, 1.6x QAM16C2), 1.92 s alone.  QAM64C2W: np 8, 1150 bytes,
  1.28 s (7200 bit/s, 1.6x QAM16C2W), 1.60 s alone.
- Clip drive 1.35 on QAM64C2 and 1.25 on QAM64C2W, no make-up gain (the
  16-QAM rungs use 2.0 and 1.8); LLR scale `EsNodB` 14; the 16-QAM modes'
  50-iteration decoder cap.  The decision-directed S/N estimate reads them
  raw (no map).

Measured with `utils/rung_sweep`, seed 7, 1 dB points.  Carrier S/N is the
equal-peak axis (a steady tone at the transmitter's peak), burst S/N in
brackets.  "Capped" counts frames whose decode ran to the 50-iteration cap,
delivered or not: they set the worst-case CPU.  These used the 2-pilot channel
estimate; with the per-cell estimator (#724) QAM64C2 delivers 90 % at +20
carrier S/N on white noise, +28 on CCIR Good, +26 on Moderate and +30 on
Poor; QAM64C2W floors at about 82 % on Poor.

**The LLR scale** (drive 1.25, 80 bursts a point; `RS_ESNO`).  Lower scales
help white noise and stall the decoder under fading; 18 converges under
fading but runs almost every frame on white noise to the cap.  14 is the
only measured scale with the best 90 % point on both channels of both
configs, and it has the fewest capped frames of 14-18:

| 90 % at | 10 | 11-13 | 14 | 16 | 18 |
|---|---|---|---|---|---|
| QAM64C2, white noise | +22 | +21 | +21, 19/80 capped | +21, 51/80 | +21, 80/80 |
| QAM64C2, CCIR Good | never (62 % at +33) | never (11, 12), +31 (13) | +30 | +30 | +30 |
| QAM64C2W, white noise | +22 | +21 | +21, 19/80 capped | +21, 66/80 | +22, 79/80 |
| QAM64C2W, CCIR Good | never (64 % at +33) | never (11, 12), +31 (13) | +30, 13/80 capped | -- | +30, 43/80 |

**The drive** (LLR scale 14, 100 bursts a point; `RS_DRIVE`):

| 90 % at | 1.15 | 1.25 | 1.35 | 1.45 |
|---|---|---|---|---|
| QAM64C2, PAPR | 10.1 dB | 9.4 | 8.8 | 8.3 |
| QAM64C2, white noise | +21 | +21 | **+20** | +20 |
| QAM64C2, CCIR Good | +30 | +30 | +30 | +30 |
| QAM64C2W, PAPR | 9.3 dB | 8.6 | 8.1 | 7.6 |
| QAM64C2W, white noise | +21 | **+21** | +21 | +21 |
| QAM64C2W, CCIR Good | +31 | **+31** | +31 | never (86 %) |

QAM64C2 at 1.35 and 1.45 tie, and the gentler clip is kept.  On QAM64C2W
the drives tie but 1.45; 1.25 has the fewest capped frames under fading (24
of 100 at +28, against 32 at 1.35).

**Before and after** (the step-1 defaults, drive 1.3 and scale 18, against
these; 100 bursts a point):

| 90 % at | white noise | capped there | CCIR Good | capped there |
|---|---|---|---|---|
| QAM16C2 (40 bursts) | +14 (10.5) | | +21 (16.4) | |
| QAM64C2 before | +21 (14.9) | 100/100 | +30 (22.2) | 28/100 |
| QAM64C2 after | **+20 (14.2)** | 35/100 | +30 (22.5) | 18/100 |
| QAM16C2W (40 bursts) | +15 (11.6) | | +22 (17.2) | |
| QAM64C2W before | +22 (16.7) | 99/100 | +31 (23.4) | 56/100 |
| QAM64C2W after | **+21 (15.4)** | 20/100 | +31 (23.2) | 14/100 |

At equal peak 64-QAM needs about 6 dB more than 16-QAM on white noise and
9 dB more on CCIR Good, for 1.5x the goodput of a single-frame burst.  White
noise shows no error floor: every burst is delivered from 1 dB above the
90 % point.  On CCIR Good 3-6 bursts in 100 are still lost at +33 dB.
**On CCIR Poor neither reaches 90 %**: QAM64C2 delivers 46 % at +40 dB
(QAM16C2 90 % at +26), QAM64C2W 54 % (QAM16C2W 90 % at +24), 80 bursts a
point.  These are white-noise and CCIR Good rungs, with the shipped 2-pilot
channel estimate.

Decoding: an iteration costs 0.70x a QAM16C2 iteration (2.2 against 3.1 ms
on a PC).  3 dB above the 90 % point the median is 9 iterations.  On a Pi 4
(caldono, one core, `utils/modem_cpu_probe` with frames back to back at the
burst S/N below, `utils/rxcost_bench` on noise), in % of one core:

| | QAM16C2 -> QAM64C2 | QAM16C2W -> QAM64C2W |
|---|---|---|
| listening (noise) | 4.1 -> 4.1 | 4.1 -> 4.1 |
| decoding, 30 dB | 2.1 -> 2.7 | 2.6 -> 3.4 |
| decoding, 20 dB | 2.2 -> 3.1 | 2.7 -> 4.0 |
| decoding, 16 dB | 2.4 -> 4.1 | 3.0 -> 5.8 |
| decoding, 14 dB | 2.7 -> 6.3 | 3.3 -> 15.8 (81 of 100 decoded) |

Listening costs the same.  Above the 18 dB threshold 64-QAM decodes at about
3-6 % of a core; the 15.8 % is QAM64C2W 1 dB under its 90 % point, where
failed frames run the decoder to its cap.  Every frame capped (8 and 11 dB,
none decoded) costs 16.9 % on QAM64C2 and 20.6 % on QAM64C2W: about 0.33 s
of the core per failed frame, against 0.42-0.43 s for a failed 16-QAM frame,
well inside the 1 s the round timer gives a decode (`D_OFDM_MS`).  The
estimate before this measurement (17.5 % and 21 %) was that bound.  The two
pool instances add about 0.45 MB of RSS at start (27.80 against 27.35 MB, 20 s
after start, two runs each).

**As a rung** (Go harness, Watterson, 32 kB, seeds 1 and 2, carrier S/N
17-29 dB; session time with `[arq] rung7` on against off, the same build):
white noise 0.79, CCIR Good 0.80, CCIR Poor 1.04 (0.92-1.22 a cell, where
repeats of one build differ by about 8 %); 0.87 over all 24 cells, all
intact.  On Poor the cost is lost 64-QAM probes.  These are with the table's
burst lengths fixed (2.37 and 2.05 s; they had held the frame alone, which
rated rung 7 1.62x rung 6 instead of 1.40x): before, 0.75, 0.78 and 1.08.

## Why DATAC15/16: behavior below the DATAC4/13 floor

The new modes trade peak delivery rate for graceful degradation.  Their
longer frames span more fade cycles on MPP, which costs acquisitions at high
SNR (the ~85 % plateau below is acquisition-limited — decode failures are
near zero once acquired).  In exchange, the rate-1/3 code keeps delivering
where the rate-1/2 modes collapse.  Measured delivered/100 frames:

**MPP channel (1 Hz Doppler):**

| SNR (3 kHz) | DATAC15 | DATAC4 | DATAC16 | DATAC13 |
|---|---|---|---|---|
| −1 dB  | 87 | —  | 91 | —  |
| −3 dB  | 86 | 89 | 82 | 94 |
| −4 dB  | 81 | 84 | 78 | 90 |
| −5 dB  | 77 | 68 | 78 | 86 |
| −7 dB  | 70 | 41 | 67 | 73 |
| −9 dB  | 40 | 10 | 50 | 46 |
| −11 dB | 11 | 1  | 29 | 25 |

**AWGN channel:** ³

| SNR (3 kHz) | DATAC15 | DATAC4 | DATAC16 | DATAC13 |
|---|---|---|---|---|
| −7 dB  | 100 | 95 | 95 | 100 |
| −8 dB  | 95  | 65 | 95 | 100 |
| −9 dB  | 95  | 5  | 96 | 98 |
| −10 dB | 80  | 0  | 82 | 81 |
| −11 dB | 20  | 0  | 52 | 28 |

³ Per-mode SNRs vary ±0.6 dB around the row label (ch sets noise density, not
SNR).  DATAC15/DATAC4 cells and the −7/−8 dB DATAC16 cells are 20-trial runs
(±5 %); the rest are 100-trial.  AWGN 90 %-delivery points: DATAC15 ≈ −9.5 dB
vs DATAC4 ≈ −7.5 dB (the ~2 dB payload-floor extension); DATAC16 ≈ −9.3 dB vs
DATAC13 ≈ −9.6 dB, with DATAC16 degrading much more gracefully below that.

Operational consequences, reflected in the ARQ design
([CAROUSEL-ARQ.md](CAROUSEL-ARQ.md)):

- **DATAC15** is the lowest OFDM rung (rung 1 at BW500; at BW2300 and BW2750
  rung 1 is MFSK2K), above the MFSK floor.
  Including the stop-and-wait cycle overhead (frame + guards + DATAC16 ACK ≈
  frame + 5.3 s), goodput crossed over vs DATAC4 at ≈ −7.5 dB MPP / −8.5 dB
  AWGN, which set `ARQ_SNR_MIN_DATAC4_DB = −6 dB`.  The carousel never
  *starts* on DATAC4 (slower than DATAC15 from a cold start); it reaches it
  on measured delivery.
- **DATAC16** replaced DATAC13 as the ARQ control mode.  The choice is
  channel-dependent: on fast fading (1 Hz) DATAC13 delivers a few points more
  in the −4…−8 dB band, while on slow fading (0.5 Hz, closer to calm NVIS)
  DATAC16 wins the same band (e.g. 76 vs 67 at −7 dB) — its longer frame is
  not punished and the stronger code prevails.  On AWGN below −10 dB DATAC16
  delivers roughly twice as many frames; on fading the deep-fringe difference
  is small.  See the control-mode comparison table below.
- Acquisition (preamble/UW detection) is the dominant loss for both new modes
  above −5 dB MPP — a tuning candidate (`timing_mx_thresh`, UW length),
  measured on the AWGN bench in
  [ACQ-TUNING-FINDINGS.md](ACQ-TUNING-FINDINGS.md) (threshold lowered for
  datac15/16; the UW budget buys nothing).  Note that the acquisition table
  below and the reproduce command were recorded at the stock 0.45 threshold;
  after that change lands they describe history, not the current build.  It is also what sets the *fringe* floor, which
  is measurable rather than inferred (`utils/acquire_vs_decode DATAC16 100 -13 -8`,
  AWGN, 0 % clipped):

  | SNR3k | acquired | delivered | decode given sync |
  |---|---|---|---|
  | −8 dB | 100/100 | 99/100 | 99 % |
  | −9 dB | 99/100 | 98/100 | 99 % |
  | −10 dB | 84/100 | 78/100 | 93 % |
  | −11 dB | 52/100 | 48/100 | 92 % |
  | −12 dB | 26/100 | 19/100 | 73 % |
  | −13 dB | 7/100 | 2/100 | 29 % |

  Acquisition falls away far faster than decoding: 99 → 52 → 7 between −9 and
  −13 dB, while frames that do sync still decode 92–99 % of the time down to
  −11 dB.  The decoder does eventually join in below that, so acquisition is the
  *first-order* limiter rather than the only one.  These figures agree with the
  independent AWGN table above (98 vs 96 delivered at −9 dB, 78 vs 82 at −10,
  48 vs 52 at −11), which is what licenses trusting them.

  Two traps, both of which produced confident and wrong tables first.  **Level:**
  freedv emits DATAC16 at rms ~8000 / peak ~16400, so at fringe SNRs
  signal+noise hits the int16 rail — 23 % of samples clipped, delivering −7.1 dB
  when −9.0 was asked for.  The tool normalises the burst before adding noise and
  prints the clipped percentage on every row.  **Budget arithmetic:** DATAC16's
  floor implies Eb/N0 ≈ 9.3 dB against ~1–2 dB for a rate-0.2 code near
  capacity, which looks like ~7 dB of acquisition deficit — until cyclic prefix
  (~1.3 dB), pilots (~1.3 dB), channel-estimation and implementation loss
  (~1.5 dB) and short-code loss at N=640 (~2.5 dB) are subtracted, leaving ~1 dB.
  The budget cannot answer this question; the split above can.

## Control-mode comparison: DATAC13 vs DATAC16 vs DATAC18

The first OTA session (June 2026, São Roque–Belo Horizonte) measured a ~7 dB
asymmetric link whose weak direction sat at −7…−9 dB and lost ~50 % of
frames; control-frame retries dominated session latency.  **DATAC18** was a
prototype designed against that data point (benched below, **not merged**):
the same effective rate-1/3 code class as DATAC13/16 but spread over 9
carriers (~560 Hz, fits BW500) in a 1.10 s frame (1.65 s with preamble) —
3× the frequency diversity and half the fade exposure, at ~2.6 dB less
energy per bit.  Config, for future revival: nc=9, ns=5, np=10, ts=0.016,
tcp=0.006, `H_256_768_22` shortened to 128+512, nuwbits=80,
bad_uw_errors=30, timing_mx_thresh=0.10, DATAC3 TX chain.

Measured delivery/100 frames (rows aligned by each mode's actual SNR3k;
DATAC18 reads ~1.2 dB lower than DATAC13 at equal noise density):

**Fast fading (1 Hz Doppler):**

| ≈SNR | DATAC13 (2.64 s) | DATAC16 (3.74 s) | DATAC18 (1.65 s) |
|---|---|---|---|
| −2 dB | 97 | 89 | 94 (−2.3) |
| −4 dB | 92 | 86 | ~80 (interp.) |
| −6 dB | 83 | 76 | ~55 |
| −7 dB | 74 | 65 | ~46 |
| −8 dB | 57 | 57 | ~28 |
| −9 dB | 51 | 50 | ~14 |

**Slow fading (0.5 Hz Doppler):**

| ≈SNR | DATAC13 | DATAC16 | DATAC18 |
|---|---|---|---|
| −2 dB | 94 | 89 | 90 (−2.3) |
| −4 dB | 89 | 88 | ~78 |
| −6 dB | 78 | 80 | ~49 |
| −7 dB | 67 | 76 | ~34 |
| −8 dB | 56 | 66 | ~23 |
| −9 dB | 49 | 47 | ~16 |

Verdict (control plane stays **DATAC16**): DATAC18's short frame gives the
best airtime-per-delivered above ≈ −6 dB (2.1 s vs 2.9/4.3 at −4), but its
energy-per-bit deficit collapses preamble acquisition below −7 dB — exactly
the OTA design point — so it loses there to both incumbents and was dropped
rather than left in the tree as a dead mode.  DATAC13 vs DATAC16 splits by
Doppler: fast fading favours DATAC13, slow fading (the measured OTA regime)
favours DATAC16.

## Reproducing the measurements

```sh
cd modem/freedv
# fading file (once; needs octave + signal pkg):
octave-cli -qf --eval 'pkg load signal; ch_fading("unittest/fast_fading_samples.float", 8000, 1.0, 8000*620)'
# (run from original_docs/octave, or add it to the octave path)

./freedv_data_raw_tx --testframes 100 --bursts 100 DATAC15 /dev/zero - | \
  ch - - --No -10 --mpp --fading_dir unittest | \
  freedv_data_raw_rx --testframes DATAC15 - /dev/null
```

`ch` reports the resulting SNR3k on stderr; delivered = `Tfrms − Tfers` from
the RX summary.  Drop `--mpp` for AWGN.  End-to-end ARQ behavior under noise
can be exercised with `tests/integration` (`MERCURY_CH_NO=-6 go test -run
TestMercuryARQTransfer`).
