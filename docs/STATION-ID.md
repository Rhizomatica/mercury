# Station ID

Mercury can send this station's callsign on the air at the start and end of
each connection, for stations whose licence asks them to identify
([#754](https://github.com/Rhizomatica/mercury/issues/754)).  The design and
its reasons are in `datalink_arq/STATION-ID-PLAN.md`.

## What goes out

One short frame: a station message (packet type 0x07, layout 3) with the
callsign in plain 7-bit ASCII, up to 13 characters (`A-Z 0-9 - /`).  It goes
on DATAC16, 3.7 s and about 200 Hz wide, never encrypted.  A station that
transmits only MFSK (`[arq] mfsk_tx_only`) sends it on its MFSK floor.  Any
Mercury that hears it shows it in monitor mode (`STATION LAYOUT=3
CALL=<call>`) and tells a host that asked (`IDHEARD`).

The callsign is ASCII on purpose: a decoder that knows nothing of Mercury can
read it from the frame's bytes.  Whether that meets your rules is for you to
decide.  Mercury does not claim it does.

## When

Only when the station has no session at all, never inside one, and never
over a signal it hears:

- **Before a call.**  The host's `CONNECT` is held until the ID has gone, then
  the call goes as before.  A `CONNECT` while a session is still ending (its
  drain, the DISCONNECT exchange, a callee's linger) waits for that to end,
  then one ID, then the call.  A `CONNECT` while Mercury is answering another
  station's CALL ends that answer at once.
- **After a session**, once its ARQ has completely finished: the caller's 5 s
  after, the callee's 8 s after, so that it follows the caller's.  Only a
  session that connected; a call that never did has had its ID already.

Before either, the channel must have been quiet for 5 s: a CALL on the MFSK
floor decodes up to 4.5 s after it ends, and an ID keyed sooner would be on
the air as that session begins.  On a channel that stays busy the ID is
dropped, with a log line: after 10 s before a call (the call then goes
without it) and after 60 s after a session.

- A CALL answered before the ID after a session has gone drops that ID: the ID
  at the end of the new session stands for it.
- A host's `DISCONNECT` or `ABORT` before the held call has gone cancels the
  call and its ID.
- `LISTEN OFF` drops an ID owed after a session: the host has the radio.

## What it does not cover

- **A session longer than 10 minutes.**  Nothing is sent inside a session.
  The ID every 10 minutes during one changes the ARQ and comes later, with its
  own plan.
- **A callsign of 14 or 15 characters** (Mercury takes up to 15): it does not
  fit the frame, so no ID is sent, the log says why, and a bare `CWID` is
  answered `CWID OFF`.
- **CW.**  There is no Morse ID.

## Settings

In `mercury.ini`, `[arq]`:

```
station_id = allow
```

- `disabled`: never; a host's `CWID ON` changes nothing.
- `allow` (default): the host decides.  On after `CWID ON`, off after `CWID
  OFF`, off until it says.  It is the client's that said it: a client that
  connects next, or the program's own host, starts with it off.  **Pat sends `CWID ON` at every start**, so every
  Pat user sends the ID unless they set `disabled`.
- `always_on`: always, whatever the host says.

## The host

- `CWID ON` / `CWID OFF` are answered `OK` whatever the setting.
- A bare `CWID` is answered `CWID ON` or `CWID OFF`: whether the ID will
  really be sent.  A host that sends its own ID should drop it only on `CWID
  ON`.
- `IDSENT <call>` when this station's ID has gone out, and `IDHEARD <call>
  <snr>` when another station's is decoded, only to a host whose last `CWID`
  was `ON`.
- A `CONNECT` takes longer with the ID on: 5 s of quiet and 3.7 s on the air,
  more after a session that is still ending.  The host's connect timeout
  must allow for it.
- After a session the host is held with `PENDING` until the ID is out, then
  `CANCELPENDING`, as a callee's linger holds it: a scanning host (BPQ32)
  stays on the channel.  About 9 s for the caller and 12 to 18 s for the
  callee on a quiet channel, at most about 64 s after any linger.

See [TNC.md](TNC.md) for the commands.
