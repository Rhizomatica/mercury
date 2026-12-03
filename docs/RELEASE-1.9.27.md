# Mercury 1.9.27: what changed since 1.9.26

1.9.27 adds a new mode on rung 2 (PSK3) and a short control frame (PSKC). On
air it took 0.64 of 1.9.26's time on the field link and 0.78 on the bench,
with every transfer intact. It also adds optional session encryption, off by
default, and fixes what stations running BPQ32 gateways and JNOS reported
since 1.9.26.

> [!WARNING]
> **1.9.27 does not connect to 1.9.26 or any older version, in either
> direction.** Rung 2 is a different mode now (PSK3, below): left to connect,
> a 1.9.26 and a 1.9.27 station would lose every round on that rung. So they
> refuse each other, and the log names both protocol minors (#628, #693,
> #696). **Upgrade every station you talk to at once**, and the gateways
> first.

### Which versions talk to each other

Each group connects only within itself:

| Group | Versions | Connects to |
|---|---|---|
| 1 | 1.9.27 | 1.9.27 |
| 2 | 1.9.25, 1.9.26 | one another |
| 3 | 1.9.20 to 1.9.24 | one another |
| 4 | 1.9.19 | 1.9.19 |
| 5 | 1.9.18 | 1.9.18 |
| 6 | 1.9.17 and older | one another (the ARQ before the carousel) |

A 1.9.27 station logs a CALL from group 2 as `from a station of protocol
minor 2 (Mercury 1.9.26 or older; this build is minor 3)` and doesn't answer
it (#693). A 1.9.27 caller that decodes a group 2 ACCEPT ends the call there,
instead of calling for the rest of `call_max_s` while a scanning gateway
stays held on the channel answering it (#696).

Development builds of `mercuryv2` from #628 on (7476b928) are minor 3 too,
and connect to 1.9.27.

Broadcast (KISS, port 8100) has no handshake and is unchanged: a 1.9.26
station decodes a 1.9.27 broadcast, and the other way round.

## Before you upgrade

- **Every station you talk to must upgrade too** (above).
- **Encryption is off unless you turn it on** (#410). With `[crypto] mode =
  off`, the default, a station sends on the air, and to its host program,
  exactly what it would without encryption. Check your licence before you
  turn it on: amateur rules forbid encryption in many countries.
- **macOS: the settings move to `~/Library/Application Support/mercury`**
  (#685), and the logs to `~/Library/Logs/Mercury` (#681). A
  `~/.config/mercury/mercury.ini` that already exists is still used. A
  `mercury.ini` that an older version wrote inside the app is copied over
  once.
- **A station that calls scanning gateways should set `[arq]
  call_mfsk500 = false`** (#694). A gateway hopping every 15-17 s never
  catches a 27 s CALL on the 500 Hz MFSK: on 28 Nov, of 30 such CALLs
  between two scanning stations, one was decoded.
- **JNOS: raise `vara timeout connection`** to 180 s or more, so a call
  reaches the 500 Hz MFSK (#692, docs/JNOS.md).

## What's new

- **PSK3, rung 2 of BW2300 and BW2750** (#628). Three differential-QPSK
  carriers at 900, 1500 and 2100 Hz, with no channel estimate. It carries
  133 bytes in 3.86 s, which is 277 bit/s against DATAC4's 80. DATAC4 was the
  best rung at no S/N on any channel. BW500 keeps DATAC4.
- **The short control frame, PSKC** (#629). A poll, handover or status goes
  in 1.42 s instead of DATAC16's 3.30 s when the peer hears this station at
  3 dB or more. The connect stays on DATAC16. On the bench (UUCP), PSK3 and
  PSKC together took 0.86 of the time of the same build without them.
- **Optional encryption of ARQ sessions and broadcast files** (#410).
  - The modes are `[crypto] mode = off | optional | required`; off is the
    default.
  - Sessions use Noise_KK (X25519, ChaCha20-Poly1305), between stations that
    hold each other's public key. Broadcast files use XChaCha20-Poly1305
    with a group key. Callsigns and the ARQ headers stay in the clear.
  - `utils/mercury_keygen` makes the keys. docs/TNC.md ("Keys") says how two
    stations compare fingerprints.
  - The host sees VARA's `ENCRYPTED LINK` / `UNENCRYPTED LINK` after
    `CONNECTED`, and `ENCRYPTION READY` / `DISABLED` after `REGISTERED`.
    Both appear only with encryption on. `ENCRYPT ON|OFF` lets a client that
    encrypts end to end (NNCP) skip it.
  - It costs the caller one more exchange: a few seconds on a good channel,
    and about 50 s on the MFSK floor. On the bench, encrypted UUCP took about
    10 % longer.
  - Only builds with libsodium have it. These are Linux, the Debian package
    and a single-architecture macOS build. The released Windows, universal
    macOS, iOS and Android builds don't, and refuse to start with any mode
    other than `off`.
- **`[audio] rx_early_stop`** (#702, default off). This stops a DATAC1 LDPC
  decode that is going nowhere. It saves CPU on a slow machine when frames
  fail; it doesn't make the receiver better. On the bench it lost no DATAC1
  frame.
- **`[audio] rx_notch`** (#703, default off; `MERCURY_NOTCH=1` also turns
  it on). It removes up to four steady carriers (a birdie, a heterodyne,
  someone's tuning carrier) from the received audio before the decoders.
  The busy detector and the waterfall still see them, since a carrier is
  someone on the channel. In the simulator, a carrier as strong as the
  signal cost every frame without it, and at most 4 frames in 40 with it.
  A new carrier takes about a second to be caught. Off, it costs nothing.
  It hasn't been tried on the air yet.

## Fixes

- **A station is not keyed over.**
  - A caller that decodes proof that the station it calls is busy with
    someone else waits before it calls: 3 minutes after the last proof, and
    10 minutes into the call at most (#677). Before, it keyed 13.5 s and
    27 s MFSK CALLs over their session.
  - At the floor, the caller no longer frees the callee's continuation slots
    after missing one of its rounds, so its next keydown doesn't land on the
    callee's continuation (#670).
  - A DISCONNECT to a peer that has been quiet for 120 s still waits out the
    answer to our last keydown. On a one-way path, that peer was still
    answering (#695).
- **The end of a session.**
  - A callee whose DISCONNECT its caller missed keeps the session 60 s
    more, and answers the caller's next polls with the DISCONNECT again
    (#679). Before, the caller polled for up to 4 minutes, unheard.
  - The lost-peer watchdogs wait for the other end to reach the MFSK floor
    before they give up (#682, #697, #698, #623). At BW500, or with
    `silence_fallback_s` near 240, a session used to end just as the
    first floor poll arrived.
- **MFSK.**
  - A frame right behind another one decodes as it does alone (#701, the
    first part of #691). In the test's burst train, the frame behind a lost
    one decoded 20 times in 72; now 72 in 72.
  - A lost frame's tail no longer reads as a new frame starting (#684). It
    held the station whose turn it was for up to 27 s.
- **SNR and the top rungs.**
  - A data frame's unused room is filled with bytes that look random
    instead of zeros (#688). A lone, mostly empty frame read 3 dB low,
    which held the small messages of a UUCP handshake on a lower rung.
  - QAM16C2W has a clip drive of its own (#686). Every frame used to run the
    LDPC decoder to its cap, 0.77 s a frame on a Pi 4, and some decoded too
    late for the round.
  - The 16-QAM modes stop the decoder at 50 iterations.
  - The SNR maps are refitted.
  - A short message (90 bytes or less) is asked for on the rung that
    already delivers, not on a higher rung probed within half the margin
    of its threshold (#667). On the bench, short UUCP replies asked for on
    QAM16C2 at 12 dB were lost in 6 sessions of 16, 30-40 s each time. A
    peer that says it has more to send still gets the probe.
- **TCP ports**: a web page is turned away by how its connection starts
  (`GET`, `POST`, a TLS handshake), on the control port and the broadcast
  port alike (#683). A long URL used to run its body as TNC commands, and a
  KISS frame in it was transmitted.
- **macOS**: the logs and the settings are written where macOS apps keep
  them (#681, #685, #690, above). A sound card plugged in after start shows
  up when the Soundcards dialog opens (#681).

## Measured

UUCP transfers, 2026-12-01/02, two sBitx stations, judged by the
disconnect reason and the byte counts in each journal:

| Link | 1.9.26 | 1.9.27 | Intact |
|---|---:|---:|---|
| Field, 6985 kHz, 2 kB both ways, 3 rounds | 773 s | 493 s (0.64) | 12/12 |
| Bench, 2 kB and 8 kB both ways, 3 rounds | 1548 s | 1210 s (0.78) | 24/24 |

The build measured was trunk plus #670 (be3dd6b0). The release adds #702
and #703, which are off by default, #410 and #667. On the bench, trunk with
and without #410 (encryption off) tied: 1162 s against 1170 s, 12 transfers
each, all intact. In the simulator, #667 took 0.999 of trunk's time over 17
channels and 5 kinds of traffic, with no session lost that trunk
completed.

CPU on a Raspberry Pi 4, with the daemon listening and uucpd attached: 1.9.26
used 30.4 % of a core, trunk before #410 28.4 %, and with #410 28.6 %
(three rounds of 120 s each, interleaved). Encryption costs nothing while it
is off. PSKC listens all the time, at about 1 % of a core, and PSK3
saves more than that over DATAC4.

## Documentation

- docs/JNOS.md: the CONNECT timeout for the MFSK fallbacks (#692), and the
  BW500 ladder up to QAM16N2 (#680).
- docs/MFSK-PORT.md: the pattern connect confirm is gone (#678).
- docs/TNC.md: `ENCRYPT`, the encryption status lines and keys (#410).
- docs/RX-NOTCH-FINDINGS.md: how the carrier notch works and what it was
  measured against (#703).
- docs/CAROUSEL-SPEC.md §23: the minor 3 connect, PSK3, PSKC and every fix
  above, each with its risks.
- README: the Mac App Store (#675).
