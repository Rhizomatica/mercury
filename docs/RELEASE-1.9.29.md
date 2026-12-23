# Mercury 1.9.29: what changed since 1.9.28

1.9.29 compresses the payload, can send your callsign before a call and
after a session, and has a calling mode for gateways that scan. Sessions end
sooner when one side hangs up, 500 Hz sessions stay inside 500 Hz, and
`BUFFER 0` now means what it says. It also decodes with less CPU, and adds
Linux AppImages.

> [!NOTE]
> **1.9.29 connects to 1.9.28, in both directions.** You don't have to
> upgrade every station at once. Like 1.9.28, it does not connect to 1.9.21
> through 1.9.27, and must not be paired with 1.9.20.

### Which versions talk to each other

Each group connects only within itself:

| Group | Versions | Connects to |
|---|---|---|
| 1 | 1.9.28, 1.9.29 | one another |
| 2 | 1.9.27 | 1.9.27 |
| 3 | 1.9.25, 1.9.26 | one another |
| 4 | 1.9.20 to 1.9.24 | one another (1.9.20 also "connects" to 1.9.28 and 1.9.29, and the transfer fails) |
| 5 | 1.9.19 | 1.9.19 |
| 6 | 1.9.18 | 1.9.18 |
| 7 | 1.9.17 and older | one another (the ARQ before the carousel) |

A session with a 1.9.28 station is never compressed. Fixes in how one end
receives or ends a session work with a 1.9.28 peer too, on the 1.9.29 side.

## Before you upgrade

- **Compression is on by default.** The calling station decides, for both
  directions. Your program still reads and writes the same bytes. A
  compressing session uses 8 MB of memory. To turn it off, set
  `[compression] mode = off`, or have the program send `COMPRESSION OFF`
  (for the calls it makes).
- **Pat users will send a station ID.** Pat sends `CWID ON` at every start.
  Mercury used to ignore it; now it sends your callsign, a 3.7 s frame,
  before each call and after each session. A call starts about 9 s later
  for it. Set `[arq] station_id = disabled` if you don't want it.
- **The command-line `mercury` exits with an error, 13 s after it starts,
  if the sound card or the radio failed to start** (#792). A supervisor such
  as systemd can then restart it. Use `-N` to keep it running as before. The
  GUI is unchanged and keeps running.
- **Hanging up no longer waits for the other side's data** (#795). When your
  program sends `DISCONNECT`, whatever the peer still had to send is dropped.
  Your own data still goes first. A program that wants all of the peer's
  data must read it before it disconnects.
- **`answer_bw500 = false` refuses more** (#843). It now also ends your own
  wide calls that are answered at 500 Hz, and ignores CALLs on the 500 Hz
  MFSK. The default, `true`, is unchanged.
- **With the sound system on `auto` and no device chosen**, Mercury tries
  each one in turn: ALSA then PulseAudio on Linux, WASAPI then DirectSound on
  Windows (#797, #801). A sound system or device you have set is never
  replaced.
- **A malformed number in `mercury.ini`** (`2junk`, or a port out of range)
  is refused, and the value before it is kept (#769, #777).

Everything else new is off by default.

## What's new

- **Payload compression** (`[compression]`, #506, #803, #841, thanks Nathan
  Goodall).
  - PPMd7, agreed when the session connects. The `COMPRESSION` command works
    as VARA's does: `OFF`, `TEXT`, `FILES` or `ON`.
  - Each block goes compressed or as it came, whichever carries more, so
    data that is already compressed costs about one byte a block.
  - An encrypted session is compressed, then encrypted.
  - Tested in the simulator and between two Mercury processes, not measured
    on the air. docs/TNC.md.
- **Station ID** (`[arq] station_id`, #754, #759, #800).
  - Your callsign in plain ASCII on DATAC16, sent once before each call you
    place and once after each session that connected. It is never sent inside
    a session or over a signal.
  - `allow` (default) leaves it to the host's `CWID ON|OFF`; `always_on` and
    `disabled` don't. A host that asked hears `IDSENT` and `IDHEARD`.
  - It does not cover a session longer than 10 minutes, a callsign of 14 or
    15 characters, or CW. Whether it meets your licence's rules is for you
    to decide. docs/STATION-ID.md.
- **Calling a gateway that scans** (`[arq] call_scanning`, default off, #807,
  #810). It calls on DATAC16 every 9 to 13 s, so a scanning gateway is more
  likely to catch a CALL, with every 8th CALL on the MFSK floor. Leave it off
  for stations that stay on one frequency: weak ones take longer to connect,
  and the weakest may not connect. Not yet tried on the air. docs/TNC.md,
  "Calling a scanning gateway".
- **Steady weak links** (`[arq] steady_climb` and `deaf_mfsk_keep`, both off,
  #774, thanks Shaun). The receiver climbs sooner off the MFSK floor, and
  stays up, on a link that is weak but does not fade.
- **500 Hz connections in the GUI** (#882). Settings > Connections > "Accept
  500 Hz connections" is `answer_bw500`, without editing the file.
- **Linux AppImages** of the GUI for x86_64 and 64-bit ARM, Raspberry Pi
  included (#790, thanks Eric Flores).
- **Windows programs and installer signed through SignPath** (#784).
- **Logs.**
  - `[main] log_daily` starts a log file each UTC day and `log_keep_days`
    keeps the last 30 (#787). Off by default.
  - When a CALL for another station held a scanner, the log names the caller
    (#789).
- **TNC.** `BUSYTHRESHOLD`, `BUSYHYSTERESIS`, `BUSYDEBOUNCE` and `BUSYHANG`
  change the busy detector while Mercury runs (#781, thanks Shaun).
- **Audio.**
  - The GUI keeps showing a saved sound card that is unplugged or off (#797,
    thanks Eric Flores).
  - `[audio] rt_priority` gives the audio threads real-time priority on Linux
    and FreeBSD, for a busy single-board computer (#481, #833, thanks Ben
    Cranston and Tony Hagale). Off by default.
- **Less CPU.**
  - One LDPC decoder with SIMD kernels for x86 and ARM (#765, thanks Eric
    Flores).
  - The OFDM search uses FFTW where the build has it (#767).
  - `[audio] rx_acq_fold` makes an idle receiver's search cheaper (#770,
    thanks Eric Flores). Off by default. docs/ACQ-FOLD-FINDINGS.md.
- **Gateway beacon**: `services = dtn` for delay-tolerant networking (#778).

## Fixes

- **The end of a session.**
  - An end whose program hung up stops waiting for the peer's data (#795).
    On 13 Dec, VE4KLM's host hung up on K7EK and the session ran 149 s more.
  - A false preamble no longer keeps a callee's last `DISCONNECT` off the air
    (#846). On 20 Dec, KG9NI's never went out, on a channel that read busy
    for 64 s after K7EK had gone.
  - A callee's `DISCONNECT` waits for the end of a caller's transmission that
    it already knows about, instead of keying over it (#815), and an ABORT's
    held past its time goes out once, not twice (#809).
  - An `ABORT` also stops a data transmission that was queued but had not
    started. It could still go out in full, 27 s on the MFSK floor (#912).
  - After an `ABORT`, a scanning host is held until the `DISCONNECT` is off
    the air (#874).
  - A burst of data from the host can no longer push its `DISCONNECT` out of
    the queue (#878).
- **`BUFFER`.**
  - `BUFFER 0` comes only when the peer has acknowledged every byte, at the
    end of a session too (#834, #839), and when an encrypted session fails
    (#844).
  - With encryption on, the bytes queued before the session is up are
    counted (#879).
- **500 Hz sessions.**
  - Control frames stay inside 500 Hz. On a strong link they went out on
    PSKC, which is 1300 Hz wide (#863). A short message arrives about 2 s
    later for it, in the simulator.
  - With `answer_bw500 = false`, a wide call answered at 500 Hz is ended, and
    the other station is told, so its scanner is free in about 4 s (#843,
    #845, #847).
- **Speed and turns.**
  - Data that reaches the caller just as it acknowledges goes at once,
    instead of after the peer's empty slot (#883). K7EK's logs have 69 such
    waits in a month, 11.5 s in the median and 72 s at most.
  - After a round that loses more than half its frames, the next goes one
    rung lower (#794), and frames lost early in a round are counted (#793).
  - A callee's replies stay in their slot after a round that arrived in part
    (#865).
  - The caller no longer waits for frames the callee doesn't have (#830).
- **Wrong or false frames.**
  - A frame that passes its CRC but fails too many of its LDPC checks is
    dropped, on the OFDM modes (#856) and on MFSK (#880).
  - A corrupt control frame on the floor is dropped, not read as data (#780,
    thanks Shaun).
  - MFSK carrier sense hears a second station that starts during a frame
    (#802, thanks Nathan Goodall), and no longer holds the channel after a
    frame that decoded (#831).
- **Calls.**
  - A station that has no callsign yet answers no CALL. It used to answer
    everyone's (#829).
  - `MYCALL` is answered once the callsign is in effect (#818, #824).
  - A measured SNR of exactly 0 dB counts as a reading (#852).
- **Windows sound cards** are found again when the USB instance number in
  their name changes, as K7EK's did after moving computers (#805, #821).
- **Logs, messages and channels**: log files are closed instead of leaked
  (#804), message numbers out of order are repaired (#832), and closed
  channels are skipped (#849, #889), thanks vefose.

## Measured

This release has no field comparison of the whole build against 1.9.28. The
larger results per change:

| Change | Test | Result |
|---|---|---|
| Compression (#841) | simulator, messages of 600 to 4096 bytes, 15 channels | time 0.655 of uncompressed for text, 1.001 for random data |
| Compression (#841) | simulator, 55 KB, 6 channels | time 0.270 of uncompressed for text, 1.000 for random data |
| Hang-up in mid-transfer (#795) | on air, PU2UIT-7 and PU2UIT-4, 15 Dec | both ends out in 14-33 s, against 156-298 s |
| One rung lower after a bad round (#794) | simulator, 11 channels, both ways | time 0.937 of trunk before it. On air the rule fired, but the times did not separate the builds |
| Late data (#883) | simulator, logon exchange | 65.3 to 54.6 s at -7 dB; no change on a strong link |
| `steady_climb` and `deaf_mfsk_keep` on (#774) | HF channel simulator bench, 1 KB, steady noise at +3 dB | 77 s, against 90-109 s |
| LDPC decoder (#765) | Raspberry Pi 3B+, one DATAC17 decode of noise | 2543 to 466 ms |
| `rx_acq_fold` on (#770) | idle Mercury, Raspberry Pi 3B+ | 59 to 35 % of a core |

## Known issues

- The macOS app needs macOS 15. docs/MACOS-UNIVERSAL.md says how to build for
  an older one (#819, #822).

## Documentation

- docs/STATION-ID.md: what the station ID sends, when, and what it does not
  cover.
- docs/TNC.md: `COMPRESSION`, `CWID`, not taking 500 Hz sessions, calling a
  scanning gateway, and the busy detector's commands.
- docs/WINLINK.md: settings for calling gateways that scan.
- docs/JNOS.md: the connect timeout is a deadline, not an idle timer (#772,
  thanks Nathan Goodall).
- docs/LDPC-FAST-FINDINGS.md and docs/ACQ-FOLD-FINDINGS.md: the decoder and
  the cheaper search, measured.
- docs/EFFICIENCY-FINDINGS.md: the airtime grid on 1.9.28 (#813, thanks
  Nathan Goodall).
- docs/SHORT-CALL-BENCH.md: timing short calls on two radios (#890).
