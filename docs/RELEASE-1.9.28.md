# Mercury 1.9.28: what changed since 1.9.27

1.9.28 adds a gateway beacon, receive diversity from a second receiver,
64-QAM as a new top rung (rung 7, opt-in), an impulse noise blanker and a
Raspberry Pi GPIO PTT backend. It fixes how sessions end when one side goes
quiet or hangs up, and what stations running BPQ32 gateways reported since
1.9.27. It also wraps the connect protocol's minor back to 0, ready for 2.0.

> [!WARNING]
> **1.9.28 does not connect to 1.9.21 through 1.9.27, in either
> direction.** The connect minor's two bits ran out at 3 (1.9.27), so it
> wraps to 0 (#719). A 1.9.28 station refuses 1.9.21 to 1.9.27 and logs
> both minors. **1.9.20 also sent minor 0 and is not told apart:** the two
> connect, on different ladders, and the transfer fails. Don't pair 1.9.28
> with 1.9.20. **Upgrade every station you talk to at once**, and the
> gateways first.

### Which versions talk to each other

Each group connects only within itself:

| Group | Versions | Connects to |
|---|---|---|
| 1 | 1.9.28 | 1.9.28 |
| 2 | 1.9.27 | 1.9.27 |
| 3 | 1.9.25, 1.9.26 | one another |
| 4 | 1.9.20 to 1.9.24 | one another (1.9.20 also "connects" to 1.9.28, see above) |
| 5 | 1.9.19 | 1.9.19 |
| 6 | 1.9.18 | 1.9.18 |
| 7 | 1.9.17 and older | one another (the ARQ before the carousel) |

1.9.25 to 1.9.27 refuse minor 0 themselves. 1.9.21 to 1.9.24 read any minor
and answer a 1.9.28 CALL; the 1.9.28 caller ends its call on that ACCEPT
(in about 8 s on the bench) instead of calling for the rest of `call_max_s`.

Development builds of `mercuryv2` from #719 on (91d095d8) are minor 0 too
and connect to 1.9.28. Builds from before #747 (8d2e25e2) don't know rung 7
and drop every rung-7 poll from a station with `rung7` on, so keep `rung7`
off when you talk to one of them.

Broadcast (KISS, port 8100) has no handshake and is unchanged: a 1.9.27
station decodes a 1.9.28 broadcast, and the other way round.

## Before you upgrade

- **Every station you talk to must upgrade too** (above).
- **Field logs read MFSK2K about 3.2 dB lower than before** (#744). The
  frames and the decode are the same; only the SNR reading moved, onto
  DATAC16's scale. Compare logs from before and after the upgrade with that
  in mind.
- **Everything new is off by default:** the beacon, receive diversity,
  rung 7 and the blanker. A 1.9.28 station with its 1.9.27 `mercury.ini`
  behaves as before, apart from the fixes below.
- **The gateway beacon is an automatic transmission.** Check your licence
  before you turn it on (in the US, 97.203).

## What's new

- **Gateway beacon** (`[beacon]`, discussion #553, #733, #760, #764).
  - While a gateway listens for calls, it sends a 3 s DATAC16 frame with
    its callsign, dial frequency, grid and bandwidth, so a station tuned
    there sees the gateway and how well it hears it. A scanning host gets a
    `PENDING` for it.
  - `services` names what the gateway offers (hermes, uucp, nncp, chat,
    rms, p2p, bbs, other). Each beacon names one; with several, they take
    turns.
  - `interval_s` defaults to 900 s and can't go below 300 s; each gap
    varies by ±10 % so gateways started together don't keep colliding.
  - It never sends during a session, nor over a channel it hears busy.
  - The frequency comes from the radio by CAT (Hamlib, or `-x hl2`), or
    from `frequency_hz` without CAT. docs/GATEWAY-BEACON.md.
- **Receive diversity** (`[diversity]`, discussion #532, #731).
  - A second receiver with its own antenna, such as an RTL-SDR under GQRX
    or ka9q-radio, or another radio, tuned to the same frequency. Mercury
    decodes its audio alongside the main radio's, and whichever decodes a
    frame first delivers it. A frame lost in a fade at one antenna can
    still arrive through the other.
  - The same setup serves a separate, quieter receive antenna.
  - The audio comes as RTP (`input = rtp`, ka9q-radio; recommended, since
    its timestamps keep the timing across a lost packet) or as raw PCM over
    UDP (`input = udp`, GQRX).
  - Linux and macOS only for now. Tone ACK/NAV patterns are heard on the
    main radio only. Bind or firewall the UDP/RTP port: anyone who can send
    to it can feed frames into your sessions. docs/RX-DIVERSITY.md.
- **64-QAM, rung 7 of BW2300 and BW2750** (`[arq] rung7`, default off,
  #747).
  - QAM64C2 carries 1192 bytes in 2.05 s and QAM64C2W 1150 bytes in 1.73 s:
    64-QAM on QAM16C2's and QAM16C2W's carriers, about 1.5 times their
    goodput. BW500 keeps rung 6 as its top.
  - The receiver asks for it above 18 dB (QAM64C2W 18.5 dB), 2 dB over the
    rule the other rungs follow, since CCIR Poor reads 4-6 dB under CCIR
    Good at the same S/N.
  - Off, a station never asks for it, but still sends it to a peer that
    does, so the two ends need not agree.
  - On air it was tried on FM only: it worked sBitx to sBitx, and cost
    11-14 % on a path that read high but couldn't hold it. Not yet tried on
    SSB. docs/MODES.md.
- **Impulse noise blanker** (`[audio] rx_blanker`, default off;
  `MERCURY_NB=1` also turns it on, #749). Static crashes, power-line and
  switching-supply bursts 20-40 dB over the noise floor are zeroed, with
  their ring, before any decoder sees them. The busy detector and the
  waterfall keep the raw audio. The decoders hear the audio 25 ms late. In
  the simulator, clicks 30-40 dB over the floor took DATAC3 near its limit
  from 0 to 59-78 of 80 frames, PSK3, PSKC and MFSK alike; without impulses
  it changed nothing. Strong static crashes and dense 120 Hz buzz are not
  rescued. It hasn't been tried on the air yet. docs/RX-BLANKER-FINDINGS.md.
- **Raspberry Pi GPIO PTT** (`[ptt] method = gpio`, `gpio_chip`, `gpio_line`, #540,
  thanks PU2SWX). It keys through libgpiod 2.x on Linux, and the Web UI
  sets it up. `gpio_line` is the BCM offset, not the header pin (BCM 17 is
  pin 11).
- **`[arq] answer_bw500 = false`** (#728) leaves CALLs from 500 Hz stations
  unanswered, for a wide station in the US ACDS segments. The CALL's
  bandwidth decides, not its mode: a wide caller's CALLs on the 500 Hz MFSK
  are answered. docs/TNC.md, "Not answering 500 Hz callers".
- **TNC.**
  - `CRYPTO PUBKEY` and `PEER LIST|ADD|DEL` let a host program manage the
    encryption keys (#732, #734).
  - `VERSION`'s second line names Mercury, not VARA (#721, #730).
  - The status's `peer_snr` is how the peer says it hears this station
    (#761), so the Web UI, the GUI and a linked host see the link's SNR in
    both directions.
- **Configuration.**
  - At startup the log lists every key the file set, one line a key, and
    the keys set at startup that the file doesn't hold (#737, #739, #740).
  - The UI says which `mercury.ini` the engine read (#558).
  - The GUI sets the TNC TCP ports in Settings > TCP Ports (#722, #726).
- **The modem.**
  - QAM16C2/W and DATAC17/W estimate the channel per data cell, receive
    only; the frames sent are the same (#724). The 90 % point moves down by
    0.9-2.0 dB on white noise and 2.4-8.0 dB on CCIR Poor, where QAM16C2's
    floor at 92 % is gone.
  - The LDPC decoder stops when its decisions are a codeword (#723). PSKC
    and PSK3 keep frames whose bits were right but were dropped before
    (PSKC on white noise at -6 dB: 32 to 40 of 40). The OFDM modes deliver
    the same frames in less time: DATAC17 at +8 dB, 105 to 49 ms a frame.
  - The monitor decoders run in parallel, at idle priority (#753, #758).
    With `MONITOR ON` on a Pi Zero 2W they ran one at a time on one core,
    fell behind and overflowed the call listener's ring. On a board too slow
    for them all, it is now the monitor that drops audio, not the decoders
    the link needs.

## Fixes

- **The end of a session.**
  - A callee's teardown ends once the caller has been silent 120 s, not at
    the end wait's 180 s (#745). On 5 Dec, VE4KLM's host heard
    `DISCONNECTED` 5.5 minutes after its own `DISCONNECT`, for a caller
    gone since before it.
  - A callee whose caller hung up (its final ack says so) and whose
    `DISCONNECT` was lost ends 120 s after that ack, with one `DISCONNECT`
    out of turn on a clear channel. Before, it waited for the 240 s
    lost-peer watchdog, holding its host and a scanner (#756).
  - An ABORT's out-of-turn `DISCONNECT` keys only on a channel that is
    known to be clear, and gives up within the bound's own deadline (#662,
    #700, thanks Nathan Goodall).
- **Weak paths and BPQ32.**
  - A receiver that can't hear the sender's control mode listens at the
    MFSK floor after its last ack, and the sender sends its next round
    there (#736). On 4 Dec, VE4KLM missed four MFSK polls in 85 s after
    K7EK's forward and BPQ32 aborted the session before its 3-byte reply;
    in the simulator the receiver's reply went from 99.4 s to 55.0 s.
  - The caller polls a control-deaf callee on the rung the callee listens
    on, behind a mark every receiver reads, instead of on the floor (#752).
  - After an MFSK connect at a good SNR, the receiver goes straight to the
    rung its reading starts on, instead of one rung per exchange (#742). On
    4 Dec (N3JXB to K7EK) a 321-byte BBS banner took 82 s, and BPQ32, which
    drops a silent new user at about 110 s, hung up before the user's first
    line. In the simulator: banner 82.6 to 35.0 s, the user's line 96.9 to
    49.3 s.
  - A connect frame decoded on the control mode puts control on MFSK at the
    carousel's own line, -7.5 dB (#711, thanks Shaun).
- **MFSK SNR** (#744). The noise is read from each stream's own off-tone
  bins, not the bins outside the band, which on MFSK2K lie past a radio's
  SSB filter. MFSK2K read 6.6-7.3 dB over DATAC16 at K7EK and KG9NI and
  12.3 dB under at VE4KLM; on air (PU2UIT-4 and PU2UIT-7, 6 Dec) it now
  reads 3.2-3.3 dB lower and lands within 0.2 dB of DATAC16.
- **TNC**: a control command ends at CR or LF, so a host that sends CR LF
  is read (#750).
- **Audio**: a capture stall says what it was (#762, #763): the longest the
  capture loop went without running and, with ALSA, the PCM state and the
  overruns recovered since open. Near the stall's length, the thread was
  starved; a few ms, the device was silent.
- **Shared memory**: error-path leaks and a name buffer overflow in the
  POSIX ring buffer are fixed (#743, thanks vefose), and the Windows
  mutex/event names are bounded (#748).
- **Configuration**: a `ui_port` out of range keeps the value before,
  whatever its size, instead of wrapping (#739, #746).

## Measured

This release has no field A/B of the whole build against 1.9.27. The
numbers per change are above; the larger ones:

| Change | Test | Result |
|---|---|---|
| Rung 7 (#747) | Go harness, Watterson, 32 kB, 17-29 dB, seeds 1-2, against the same build capped at rung 6 | session time 0.75 white noise, 0.78 CCIR Good, 1.01-1.12 CCIR Poor; 0.85 over 24 cells, all intact |
| Rung 7 decode cost | Pi 4, estimate | 17.5 % and 21 % of a core, against 15.6 % and 19 % on the 16-QAM rungs |
| Monitor in parallel (#758) | fifo backend fed noise at 4x real time, `LISTEN ON` + `MONITOR ON` | ~1.1 cores and 363 "monitor ring full" before; ~2.5 cores and none after |
| MFSK SNR (#744) | real-modem Watterson harness, 2 kB, seeds 1-6, CCIR Moderate and Poor | session time 0.92 of trunk, 36 of 36 transfers intact |

## Documentation

- docs/GATEWAY-BEACON.md: the beacon, its frame and the `PENDING` it
  raises on scanning hosts.
- docs/RX-DIVERSITY.md: setting up a second receiver, and what it doesn't
  do yet.
- docs/RX-BLANKER-FINDINGS.md: how the blanker works and what it was
  measured against.
- docs/MIMO-RX-DESIGN.md: several receivers (receive-side MIMO), a design
  proposal (#741).
- docs/MODES.md: QAM64C2 and QAM64C2W.
- docs/EFFICIENCY-FINDINGS.md: the 1.9.27 rerun of the throughput grid
  (#718).
- docs/TNC.md: not answering 500 Hz callers, rung 7, and the monitor's ten
  decoders.
- README: where `mercury.ini` lives on Windows (#725), and the Sailfish
  build.
- docs/CAROUSEL-SPEC.md: every carousel fix above, each with its risks.
