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
- With an interval of 10 minutes or less (`interval_s = 540`, since the
  timing varies by 10 %), the beacon also works as an automatic station ID.

## Settings

In `mercury.ini`:

```ini
[beacon]
enable = true          ; default false
interval_s = 900       ; 120..3600, default 900
grid = CM87            ; 4 or 6 characters; the first 4 are sent
frequency_hz = 0       ; 0: read the radio's dial (CAT), else sent as unknown
```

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

- **Only while listening:** after `LISTEN ON`, with no session, no carousel and
  no other station message waiting.
- **Retry when busy:** a beacon that falls due while Mercury is busy is tried
  again 30 to 90 s later. It isn't queued behind the session.
- **Timing:** the first beacon goes out 30 to 150 s after start. Each later one
  follows interval_s ± 10 % after the one before. Gateways started at the same
  time (after a power cut, say) drift apart instead of colliding every time.
- **Clear channel:** once queued, the beacon is sent like any station message
  (`docs/TNC.md`, `BEACONMODE`), when no decoder is on a frame. If the channel
  stays busy for about 10 s, it is sent anyway.
- **Airtime:** one DATAC16 frame, about 3.1 s. Every running Mercury decodes
  DATAC16, whatever its listen mode.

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
               bits 2-7: zero, ignored by a receiver
```

`F1` and `F2` are the field letters (`A` = 0 to `R` = 17), and `D1` and `D2` the
square digits.

## What a listener sees

In monitor mode (`MONITOR ON`), the control port gets:

```
MONITOR DATAC16 STATION LAYOUT=2 CALL=K6ORJ FREQ=7102500 GRID=CM87 BW=2300 SNR=-4.5
```

Without monitor mode, a broadcast-port client gets the 14 bytes as a station
message (KISS `0x03`), as it does for the HERMES beacon. Releases before this
one report the frame as `STATION LAYOUT=2` with no detail, and ignore it
otherwise.
