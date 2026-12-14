# Gateway beacon

A gateway can send a short beacon by itself, every 15 minutes by default, while
it listens for calls. The beacon gives its callsign, the dial frequency it
listens on, its grid square and its bandwidth. Any Mercury that hears it shows it
in monitor mode, and passes it to broadcast-port clients as it does any station
message. The idea comes from [discussion #553](https://github.com/Rhizomatica/mercury/discussions/553).

The beacon is **off by default**.

## What it does, and what it doesn't

- It goes out on the frequency the gateway is on. Mercury doesn't tune the
  radio: on a gateway, RMS Trimode or BPQ32 controls the radio, and Mercury
  doesn't take that over. To hear a gateway's beacon you need to be listening
  on that gateway's frequency.
- A list of gateways heard on one calling frequency per band needs two more
  things, neither of them here: the operators have to agree on the calling
  frequencies, and the gateway program has to visit them.

## Before you enable it: local rules

An automatic beacon may be regulated where you operate. Check your local rules
before you turn it on:

- **Band segments:** some administrations allow automatically controlled
  beacons only in certain band segments. In the US, for example, §97.203
  limits automatically controlled beacon stations to a few segments. A frame
  that says "this gateway is here" every 15 minutes may count as one.
- **Signal width:** a beacon is one DATAC16 frame, about 200 Hz wide. Some
  rules depend on the width of a signal under automatic control (in the US,
  §97.221 treats signals of 500 Hz or less differently from wider ones), so
  this may decide where on the band you can beacon.
- **Station ID:** the beacon carries the callsign as base-40 data. Whether that
  meets your station-identification rules is for you to decide. Mercury does
  not claim it does.

## Settings

In `mercury.ini`:

```ini
[beacon]
enable = true          ; default false
interval_s = 900       ; 300..14400, default 900
grid = CM87            ; 4 or 6 characters; the first 4 are sent
frequency_hz = 0       ; 0: read the radio's dial (CAT), else sent as unknown
services = rms,p2p     ; what the station offers; empty: not said
```

`interval_s` has a floor of 300 s (5 minutes) that a setting can't lower: a
shorter value is read as 300, and the log says so. Above 14400 (4 hours) it is
read as 14400.

`services` lists what the station offers, separated by commas or spaces, in any
case. Each beacon names one service, by its code. With several set, the beacons
take turns, in code order: `services = rms,p2p` sends RMS, then P2P, then RMS
again, one per interval. Stations usually offer one service per SSID, and the beacon carries
one callsign, so one code per beacon leaves room for 63 services rather than 6
(#760, VA3NB).

| Name | Code | Service |
|---|---|---|
| | 0 | not said: `services` empty, or a beacon from the first release |
| `hermes` | 1 | HERMES station, serving other than UUCP or NNCP |
| `uucp` | 2 | plain UUCP |
| `nncp` | 3 | NNCP |
| `chat` | 4 | keyboard chat |
| `rms` | 5 | Winlink RMS gateway |
| `p2p` | 6 | Winlink peer to peer |
| `bbs` | 7 | BBS (BPQ32, LinBPQ, ...) |
| `other` | 8 | something else |
| `dtn` | 9 | delay-tolerant networking (VA3NB, F4JXQ) |

Codes 10-63 are free for services. A new one is added here and in
hermes-radio-daemon's `docs/BEACON-FORMAT.md` together, so that every decoder
reads the same numbers. A listener running an older release shows a code it
has no name for as its number: 1.9.28 shows `dtn` as `SVC=9`. Development builds of mercuryv2 from
#760 until this table (never released) read the six bits as one flag per
service, so they name the wrong services.

A beacon that could not be queued keeps its service's turn. One dropped at
keying on a busy channel (below) loses it: that service waits for its next
turn. A listener that lists stations should collect each callsign's services
across its beacons, since each beacon names one.

A name Mercury doesn't know makes it send no service at all, and the log says
so. The service takes no extra airtime: it uses spare bits of the frame.

The callsign is the station's (`MYCALL`, else `[main] callsign`). A callsign of
more than 9 characters, or one with a character other than `A`-`Z`, `0`-`9`,
`-`, `/` or `.`, doesn't fit the beacon. Mercury then logs a warning and sends
nothing.

`frequency_hz = 0` reads the dial frequency through Hamlib (`ptt:method =
hamlib`), or from a radio Mercury tunes itself (`-x hl2`). Set it when Mercury
doesn't have CAT access to the radio, as on most Trimode gateways. A gateway
that scans several channels should leave it at 0 only if Mercury reads the
radio. Otherwise the beacon gives the fixed frequency, which is only right on
that channel.

## When it goes out

- **Only while listening:** after `LISTEN ON`, with no session, no carousel,
  no other station message waiting and nothing heard on the channel.
- **Retry when busy:** a beacon that falls due while Mercury is busy is tried
  again 30 to 90 s later. It isn't queued behind the session.
- **Timing:** the first beacon goes out 30 to 150 s after start. Each later one
  follows interval_s ± 10 % after the one before, but never less than 300 s
  after it: at the floor the variation only goes up. Gateways started at the
  same time (after a power cut, say) drift apart instead of colliding every
  time.
- **One beacon per station:** if a host sends its own station beacon through
  Mercury (radiod's position beacon on a HERMES station), the gateway beacon
  stays off. Each station frame a host sends holds it for 8 hours (a station
  ID, layout 3, does not: Mercury's own IDs must not silence it), and the
  log says so once ("A host sends station beacons: gateway beacon held"). It
  comes back 30 to 150 s after the host's last beacon plus those 8 hours.
  No setting is needed on either side.
- **Clear channel only:** a beacon is not queued while the channel is heard. It
  is tried again 30 to 90 s later instead. Once queued, it goes when no decoder
  is on a frame. A host's station message goes anyway after about 10 s of a
  busy channel, but the gateway beacon doesn't: it is dropped and waits for its
  next turn. A decoder stuck in false sync then costs a beacon, not someone's
  QSO.
- **What "heard" means:** with `[channel] busy_detect` off (the default), it
  means Mercury frames only. The beacon can then key over voice or other
  modes. Turn the busy detector on to have it wait for any signal.
- **Airtime:** one DATAC16 frame, about 3.1 s. Every running Mercury decodes
  DATAC16, whatever its listen mode.
- **Scanning hosts nearby:** a listening Mercury that hears a beacon start
  can't yet tell it from a CALL. So it sends `PENDING` to its host for
  about 3 s, then releases it ("No CALL to answer was decoded"). A scanning
  host such as RMS Trimode or BPQ32 then pauses its scan on that channel
  briefly. Any
  DATAC16 frame does this, but a beacon does it every `interval_s`. Keep
  the interval long (the default 900 s) where other gateways scan the
  frequency.

## Wire format

One station message: packet type `0x07`, layout 2. Layouts 0 and 1 are the
HERMES position beacon (hermes-radio-daemon `docs/BEACON-FORMAT.md`). It is
14 bytes, and all integers are little-endian:

```
 offset  size  field
   0       1   header 0xE2 (type 7 << 5 | layout 2)
   1       6   callsign, base 40 (BEACON-FORMAT.md §5): up to 9 characters
   7       4   dial frequency, Hz; 0 = unknown
  11       2   grid: ((F1*18 + F2)*10 + D1)*10 + D2, plus 1; 0 = none
  13       1   bits 0-1: bandwidth (1 = 500, 2 = 2300, 3 = 2750 Hz, 0 = unknown);
               bits 2-7: one service code (1 = HERMES, 2 = UUCP, 3 = NNCP,
               4 = chat, 5 = RMS, 6 = P2P, 7 = BBS, 8 = other, 9 = DTN, 10-63 free);
               0 = not said
```

`F1` and `F2` are the field letters (`A` = 0 to `R` = 17), and `D1` and `D2` the
square digits.

## What a listener sees

In monitor mode (`MONITOR ON`), the control port gets:

```
MONITOR DATAC16 STATION LAYOUT=2 CALL=K6ORJ FREQ=7102500 GRID=CM87 BW=2300 SVC=RMS SNR=-4.5
```

`SVC=` is left out when the beacon names no service, as a beacon from the
first release that has the gateway beacon never does.

Without monitor mode, a broadcast-port client gets the 14 bytes as a station
message (KISS `0x03`), as it does for the HERMES beacon. Releases before this
one report the frame as `STATION LAYOUT=2` with no detail, and ignore it
otherwise.
