# Mercury documentation

Start with the [project README](https://github.com/Rhizomatica/mercury#readme) if you are new. This page is the
map of everything else.

**Install the app:** [Google Play (Android)](https://play.google.com/store/apps/details?id=org.rhizomatica.mercury) ·
[App Store (iPhone, iPad)](https://apps.apple.com/app/mercury-hf-modem/id6822504870) ·
[Releases (Linux, Windows, macOS)](https://github.com/Rhizomatica/mercury/releases) ·
[Debian packages](https://github.com/Rhizomatica/mercury#install-via-debian-package-on-linux).

Documentation here falls into three kinds, and it helps to know which you are
reading: **reference** describes how Mercury behaves today and is kept current;
**guides** are task-oriented; **findings** are dated records of an
investigation, kept because the reasoning and the negative results are worth
having — they are not updated as the code moves on.

## Releases

| Document | What it covers |
|---|---|
| [RELEASE-1.9.29.md](RELEASE-1.9.29.md) | **1.9.29 talks to 1.9.28.** Payload compression, on by default; a station ID before a call and after a session; `call_scanning` for gateways that scan; sessions that end when one side hangs up; 500 Hz sessions that stay inside 500 Hz; `BUFFER 0` only when every byte is acknowledged; less CPU, and Linux AppImages. |
| [RELEASE-1.9.28.md](RELEASE-1.9.28.md) | **1.9.28 does not talk to 1.9.27 or older.** A gateway beacon, receive diversity from a second receiver, 64-QAM as rung 7 and an impulse noise blanker, all off by default; Raspberry Pi GPIO PTT, and fixes to how sessions end. |
| [RELEASE-1.9.27.md](RELEASE-1.9.27.md) | **1.9.27 does not talk to 1.9.26 or older.** PSK3 at rung 2 and the short control frame (PSKC): 0.64 of 1.9.26's time on air. Optional session encryption, off by default. No CALL over a busy callee, a lingering callee for a missed DISCONNECT, watchdogs that wait for the floor, MFSK burst trains, and `call_mfsk500 = false` for stations that call scanning gateways. |
| [RELEASE-1.9.26.md](RELEASE-1.9.26.md) | **1.9.26 talks to 1.9.25.** Fixes from BPQ32, JNOS and Pat field reports: the peer told when a session ends badly, a late connect kept for a scanning host, faster short messages, ACK patterns from an off-frequency peer, `call_mfsk500`, and `DRIVELEVEL` and a stricter TNC parser to check before upgrading. |
| [RELEASE-1.9.25.md](RELEASE-1.9.25.md) | **1.9.25 does not talk to 1.9.24 or older.** 4 dB more transmit level, a ladder of its own for each bandwidth (the 2 kHz MFSK, BW500 up to QAM16N2, two wider BW2750 rungs), the 500 Hz deep floor, `PENDING` as a CALL starts arriving, and BPQ32 and Pat commands. |
| [RELEASE-1.9.24.md](RELEASE-1.9.24.md) | **1.9.24 talks to 1.9.23 and back to 1.9.20.** Fixes from BPQ32, LinBPQ, vARIM and Pat field reports: `ABORT` tells the peer once, `DISCONNECTED` at the session's end, one host at a time on the TNC ports, control frames that follow the data to the MFSK floor, the rung estimate from the data frames, rungs no longer dropped for frames never sent, and a Windows sound card found again by name. |
| [RELEASE-1.9.23.md](RELEASE-1.9.23.md) | **1.9.23 talks to 1.9.22, 1.9.21 and 1.9.20.** Fixes for scanning hosts and teardowns from BPQ32, LinBPQ, JNOS and QTermTCP field reports, `call_max_s` and `log_max_mb`, `RETRIES=n`, the GUI's chat window driving its own engine, busy-detector switches, HERMES beacon frames, and each mode's tolerance to a mistuned carrier, measured. |
| [RELEASE-1.9.22.md](RELEASE-1.9.22.md) | **1.9.22 talks to 1.9.21 and 1.9.20.** Stations on different bandwidths connect on the MFSK floor, `max_keydown_s` for vARIM, the receiver unsync fix (a crash, and a search of old audio), the unanswered-probe fall-back, `silence_fallback_s` and the fast CALL count, and log dates and UTC. |
| [RELEASE-1.9.21.md](RELEASE-1.9.21.md) | **1.9.21 talks to 1.9.20.** The fix for a session whose link falls below the control mode (Pat stalling at `FF>`, #431), MFSK-only transmit for FSK-only radios, the Hermes-Lite 2 backend, and the Mac App Store package. |
| [RELEASE-1.9.20.md](RELEASE-1.9.20.md) | **1.9.20 does not talk to 1.9.19 on the air.** The 2.0 architecture: a ladder that starts where the SNR says and falls back fast, quicker connect and teardown, a 500 Hz MFSK floor, high-Doppler channels, and what was tested. Android and iOS as technology previews. |
| [RELEASE-1.9.19.md](RELEASE-1.9.19.md) | **1.9.19 does not talk to 1.9.18 on the air.** MFSK moved to the centre of the passband (1500 Hz), what an operator sees with mixed versions, and what was tested on air. |
| [RELEASE-1.9.18.md](RELEASE-1.9.18.md) | What changed since 1.9.17 and what to check before upgrading, with 1.9.17 and 1.9.18 measured side by side on real modems and on air. |
| [UPGRADING-TO-1.9.18.md](UPGRADING-TO-1.9.18.md) | **Read before upgrading:** 1.9.18 does not talk to 1.9.x on the air. What an operator sees with mixed versions, how to upgrade a network, and what was tested before the release. |

## Reference — how Mercury works

| Document | What it covers |
|---|---|
| [CAROUSEL-ARQ.md](CAROUSEL-ARQ.md) | The ARQ data link: the connect (CALL2 frames), the erasure-coded carousel that every session runs, the MFSK floor, the bandwidth caps, and the wire formats. The main architecture document. |
| [CAROUSEL-SPEC.md](CAROUSEL-SPEC.md) | The carousel specified rule by rule, from the code: state, messages, timers, transitions and invariants. |
| [SHORT-CONNECT.md](SHORT-CONNECT.md) | The short connect frames (`arq:short_connect`): connecting on MFSK in less time and at a lower SNR. |
| [CAROUSEL-TURNS.md](CAROUSEL-TURNS.md) | Who may key when: the caller's timers and the callee's slots, and the timed TLA+ model behind them. |
| [ARQ.md](ARQ.md) | The connection FSM and the 1.9.x stop-and-wait data plane -- mostly history now; read CAROUSEL-ARQ.md for the current data link. |
| [TNC.md](TNC.md) | Every TNC command and async status on the control socket. What you need to drive Mercury from your own software. |
| [WEBSOCKET_API.md](WEBSOCKET_API.md) | The WebSocket UI API end to end: transport, every command, every event, reply and error, and the binary waterfall frame. |
| [signal-vocabulary.html](signal-vocabulary.html) | An illustrated glossary for newcomers: what a session, turn, transmission, frame, symbol, carrier, piece and block are; where CRC, LDPC and Reed-Solomon sit; and how the MFSK, PSK, OFDM and 16-QAM families differ. Self-contained page with drawings; English, Spanish and Portuguese. |
| [visual-tutorial/index.html](visual-tutorial/index.html) | An 8-episode interactive narrated visual tutorial series and Diátaxis mindmap for newcomers (16 kbps mono Opus voice, `.srt`/`.vtt` captions, zero external dependencies). |
| [MODES.md](MODES.md) | All modulation modes by index, where each is used, and measured bandwidth, payload, FEC and delivery rates — including the Mercury-specific DATAC15/16/17, MFSK and QAM16C2. |
| [GATEWAY-BEACON.md](GATEWAY-BEACON.md) | The opt-in gateway beacon: a 3 s DATAC16 frame with callsign, dial frequency, grid and bandwidth, sent every `[beacon] interval_s` while listening; its settings, schedule and wire layout. |
| [BROADCAST-WIRE-FORMAT.md](BROADCAST-WIRE-FORMAT.md) | The broadcast plane on the wire: frame layout, RaptorQ symbol sizing, and mode agreement. |
| [CHANNEL-MODEL.md](CHANNEL-MODEL.md) | The Watterson HF channel simulator as it is today: the Gaussian Doppler spectrum of CCIR 520-2 / ITU-R F.1487, the named presets (`ccir-poor`, `itur-mm`, ...), the legacy Butterworth presets kept for older results, and the validation of every preset: the C unit tests that CI runs, and a dated one-off comparison with MATLAB's channel objects kept as data. |
| [watterson_model.md](watterson_model.md) | The Watterson simulator's noise axis (how `--No` maps to SNR3k and how that relates to codec2's `ch`), its API, and the double-precision filter state. Its preset table describes the legacy presets; see CHANNEL-MODEL.md for the current model. Not every measurement in these docs used this simulator: `MODES.md` used `ch`. |

## Guides — doing a particular thing

| Document | What it covers |
|---|---|
| [HERMES-LITE-2.md](HERMES-LITE-2.md) | A Hermes-Lite 2 on the network as Mercury's radio and sound card (`-x hl2`): no sound card, CAT or PTT; settings, what goes on the wire, networking, and what was tested. |
| [RETICULUM.md](RETICULUM.md) | Carrying a Reticulum mesh over HF, via the broadcast port or an ARQ backbone. |
| [JNOS.md](JNOS.md) | JNOS 2.0 over Mercury's VARA-compatible TNC: BBS to BBS, and telnet to the other station's Linux with no IP on the air. Bench setup, configs, test transcripts and the problems found. |
| [WINLINK.md](WINLINK.md) | Winlink gateways with Mercury: finding them (service code `MERCURY`, Pat, DigiPi), running one with RMS Trimode, and the known issues. |
| [BROADCAST-FILE.md](BROADCAST-FILE.md) | Broadcasting a file to whoever is listening, with no return path: the RaptorQ carousel, `bcast_file_tool`, and which modes can carry it. |
| [MACOS-UNIVERSAL.md](MACOS-UNIVERSAL.md) | Building the self-contained universal macOS app with vendored static Hamlib. |
| [WINDOWS-SIGNING.md](WINDOWS-SIGNING.md) | Authenticode signing for Windows releases. |
| [MACOS-VM-GLFW-SOFTWARE-OPENGL.md](MACOS-VM-GLFW-SOFTWARE-OPENGL.md) | Running the Fyne UI on a macOS VM with no GPU. |
| [SANITIZERS.md](SANITIZERS.md) | ASan/UBSan and TSan builds. |
| [MACOS-SIGNING.md](MACOS-SIGNING.md) | Apple notarization and signing for macOS releases. |
| [WEBSOCKET_STATUS.md](WEBSOCKET_STATUS.md) | The WebSocket status feed (`-G`) that the Qt/web UI consumes. |
| [FUZZING.md](FUZZING.md) | Fuzzing the frame parsers. |

## Findings — why things are the way they are

Point-in-time investigation records. Each answers a question that was open at
the time; the conclusions shaped the code, and the methods are reusable. Read
them for reasoning, not for current behaviour.

| Document | The question it answered |
|---|---|
| [CAROUSEL-REPORT.md](CAROUSEL-REPORT.md) | Was the carousel with the MFSK floor ready to replace stop-and-wait? On-air and simulator results, what broke on the way, and the deep-fade collisions still open. |
| [EFFICIENCY-FINDINGS.md](EFFICIENCY-FINDINGS.md) | Where a session's time and CPU actually go: throughput vs VARA's published figures, the control tax on message traffic, and the modem's cost per mode — measured, on the bench and the simulator. |
| [EFFICIENCY-FOLLOWUPS.md](EFFICIENCY-FOLLOWUPS.md) | Which of those measured losses a protocol change can buy back, and which are waveform ceilings: per-peer rung memory, HARQ in the retx path, the connect round trip, and the two codec2-scale asks. |
| [HARQ-FINDINGS.md](HARQ-FINDINGS.md) | Does soft-combining repeated frames actually rescue a link at the fading cliff? (Yes — roughly half the frames, where single-shot delivers none.) |
| [ACQ-TUNING-FINDINGS.md](ACQ-TUNING-FINDINGS.md) | Can the DATAC15/16 acquisition knee be moved by tuning knobs? (Yes — `timing_mx_thresh` 0.45 -> 0.40, ~1.5-2 dB at ~0-2% noise-only false syncs; the UW budget buys nothing. Its frequency-offset section was wrong — a defective instrument — and is corrected in place.) |
| [OFFSET-ACQUISITION-FINDINGS.md](OFFSET-ACQUISITION-FINDINGS.md) | How far off carrier can the acquisition capture a mistuned signal, and what does it cost to widen? (±55 Hz today, set by the search's geometry; a ±20 Hz offset is nearly free. A ±150 Hz span captures ±153 Hz for 2.5x the idle CPU. Also the correction of the instrument that got the earlier offset answer wrong.) |
| [ACQUISITION-WINDOWS.md](ACQUISITION-WINDOWS.md) | How far off carrier can **each** mode be captured? (±55 Hz for every OFDM mode -- the span is a modem-level constant -- and ±100 Hz for the MFSK floor, so a station 80 Hz off connects on the floor and one 140 Hz off cannot connect at all. Each mode measured at its own operating point, with the published numbers reproduced first. Also the channel model's carrier offset, so the window can be run over a session.) |
| [CLIPPED-QAM16C2-FINDINGS.md](CLIPPED-QAM16C2-FINDINGS.md) | Does QAM16C2's ~10 dB PAPR cost peak-limited radios the top rung, and does the built-in clipper buy it back? (Yes and yes — drive 2.0/gain2 1.0: PAPR 11.4 -> 6.7 dB, AWGN knee -4.5 dB of radio setting, fading goodput crossover vs DATAC17 ~3 dB earlier; drive 3.0 destroys the mode. Findings-only: the one-line mode change rides the OTA bench.) |
| [FADE-CLIFF-DECISION.md](FADE-CLIFF-DECISION.md) | Should the S1 fade-cliff fix be merged? Simulation evidence behind the decision. |
| [RX-BLANKER-FINDINGS.md](RX-BLANKER-FINDINGS.md) | Can an impulse noise blanker in front of the decoders rescue frames on a band with static crashes and clicks? (Clicks 20-40 dB over the floor: yes — DATAC3 near its cliff from 0 to 59-78 of 80 frames, PSKC and MFSK alike, at no cost without impulses. Strong static crashes and dense 120 Hz buzz: not yet. Simulator only; not in the receive path yet.) |
| [SHORT-CALL-BENCH.md](SHORT-CALL-BENCH.md) | Timing setup, a 30-byte request and reply, and confirmed close separately on a two-radio bench. |
| [SPEED-REGRESSION-FINDINGS.md](SPEED-REGRESSION-FINDINGS.md) | Why a pre-2.0 build was slower than v1.9.9 on the bench — FEC under fading and gear-shift oscillation, not the guard intervals everyone suspected. |
| [OTA-PHASE-A-SNR-CALIB.md](OTA-PHASE-A-SNR-CALIB.md) | Why the mode ladder stuck at the bottom: per-mode SNR estimation bias. |
| [broadcast-length-prefix-root-cause.md](broadcast-length-prefix-root-cause.md) | Why VarAC broadcasts would not decode. |
| [BROADCAST-NNCP-TRIAL.md](BROADCAST-NNCP-TRIAL.md) | A real NNCP bundle carried over the broadcast plane on the bench: where it stops working, and why the cliff is a carousel-length limit rather than a decode floor. |
| [MFSK-PORT.md](MFSK-PORT.md) | Porting the v1 32-MFSK fringe waveform to C, and how deep it actually reaches. |
| [ARDOP-IDEAS.md](ARDOP-IDEAS.md) | What is worth borrowing from ARDOP. |
| [PLAN-arq-robustness-tx-gain.md](PLAN-arq-robustness-tx-gain.md) | Improvements proposed from Gary K7EK's review. |

## Elsewhere

- **Rendered HTML**: https://rhizomatica.github.io/mercury/
- **Web interface**: https://rhizomatica.github.io/mercury/app/ (source in [app/](app/))
- **Visual tutorials**: https://rhizomatica.github.io/mercury/visual-tutorial/ (source in [visual-tutorial/](visual-tutorial/))
- **Illustrated signal vocabulary**: https://rhizomatica.github.io/mercury/signal-vocabulary.html (source in [signal-vocabulary.html](signal-vocabulary.html))
- **Configuration**: every setting with its default is in
  [mercury.ini.example](https://github.com/Rhizomatica/mercury/blob/mercuryv2/mercury.ini.example)
- **Mailing list**: https://lists.riseup.net/www/info/hermes-general

## A note on the measurements

Numbers in these documents come from a calibrated bench, not from estimates.
The channel simulator is checked against published upstream figures before its
results are trusted for our own modes — `docs/MODES.md` records that
cross-check explicitly. Where a result was negative, it is written down as a
negative result rather than removed; several of the most useful pages here are
records of something that did **not** work.
