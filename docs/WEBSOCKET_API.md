# Mercury WebSocket API

Mercury exposes a single bidirectional WebSocket endpoint used by the Qt client,
the embedded and published web UIs, and the Fyne client. It doubles as a small
static HTTP server for the bundled web pages.

- **Default URL:** `ws://<host>:10000/websocket` (plain) or
  `wss://<host>:10000/websocket` (TLS). Which one is served is chosen at
  startup (`-T` / `ui_protocol`), not negotiated at connect.
- **Direction:** client → server **commands**, server → client **events** and
  **binary spectrum frames**, plus a per-command acknowledgement.
- **Encoding:** commands and events are JSON **text** frames; the waterfall is
  a **binary** frame. Frames from the client are always masked (RFC 6455).

The same command handler serves the embedded (in-process) Fyne UI, so local and
remote clients cannot diverge in behaviour.

---

## 1. Transport and connection

| Property | Value | Source |
|---|---|---|
| Endpoint path | `/websocket` | `gui_interface/websocket/mercury_websocket.c:138` |
| Default port | `10000` (`UI_DEFAULT_PORT`) | `gui_interface/ui_communication.h:37` |
| Bind address | `0.0.0.0` | `mercury_websocket.c:137` |
| Plain / TLS | `ws` or `wss`, chosen at startup (`ui_protocol` / `-T`); `wss` needs OpenSSL | `mercury.ini.example:20-23` |
| Max concurrent connections | 32 | `ws_server.c:50` |
| Max inbound message | 8192 bytes | `gui_interface/ui_transport.h` (`UI_MAX_MESSAGE_SIZE`) |
| TLS certificate / key | PEM files (`ui_tls_cert` / `ui_tls_key`) | `mercury.ini.example:25-29` |

Incoming **binary** frames from a client are ignored — clients only send text
(`mercury_websocket.c:53-54`).

### HTTP behaviour on the same port

The server also answers HTTP so a browser can load the UI. It accepts
`GET` and `HEAD` only.

| Response | When |
|---|---|
| `101 Switching Protocols` | Valid WebSocket upgrade |
| `200 OK` | Static asset fetch (`/` → `index.html`, etc.) |
| `400 Bad Request` | Malformed request / missing `Connection: upgrade` / missing `Sec-WebSocket-Key` / target containing `..` or too long |
| `404 Not Found` | Unknown asset |
| `405 Method Not Allowed` | Method other than `GET`/`HEAD` (`Allow: GET, HEAD`) |
| `426 Upgrade Required` | Missing/invalid `Upgrade: websocket` or `Sec-WebSocket-Version: 13` |
| `431 Request Header Fields Too Large` | Oversized request header block |

Static pages are compiled into the binary (`gui_interface/websocket/web_assets.h`,
`web_packed.c`): `index.html`, `mercury.html`, `waterfall.html`, `test.html`.
`web_packed.c` is generated at build time by `pack_web.sh` from
`websocket/web/` and is not in the repository.

---

## 2. Command envelope (client → server)

Every command is a flat JSON object. The `command` key is **mandatory**; a
missing `command` yields `{"error":"malformed command JSON"}`. Values are
carried in positional string fields `value` … `value7` (all optional, default
empty).

```json
{
  "command": "set_audio_config",
  "value":   "plughw:0,0",
  "value2":  "plughw:0,0",
  "value3":  "left",
  "value4":  "alsa",
  "value5":  "",
  "value6":  "",
  "value7":  ""
}
```

Struct definition: `ws_command_t` in `gui_interface/websocket/ws_json.h:23-32`.
Parsing: `ws_json_parse_command()` (`ws_json.c:307-327`), a structural flat-JSON
walker (`ws_json_find_key()`, `ws_json.c:233-305`) that decodes JSON escapes
including `\uXXXX` and surrogate pairs. A malformed object returns -1.

Limits: `command` ≤ 63 chars, each `valueN` ≤ 255 chars; the whole message must
be ≤ 8192 bytes. Oversized strings are truncated, not rejected. Unknown
commands log a warning and return an error.

---

## 3. Commands

There are exactly five implemented commands. Dispatch is a `strcmp` chain in
`ui_comm_handle_command()` (`gui_interface/ui_communication.c:162-367`).

### 3.1 `set_audio_config`

Change the audio subsystem, capture/playback devices and input channel.
Restarts `audioio`, waits up to 3 s for health, and persists to the INI on
success: the device ids, and each device's name as listed then
(`input_device_name`, `output_device_name`; none for a device not in the
list), which finds the device at the next start on Windows if its id has
changed.

| Field | Meaning | Accepted values |
|---|---|---|
| `value` | Capture (input) device id | Device id (e.g. `plughw:0,0`); empty = leave current |
| `value2` | Playback (output) device id | Device id; empty = leave current |
| `value3` | Input channel | `left` (default), `right`, `stereo`; any other value silently becomes `left` |
| `value4` | Audio subsystem (optional) | `alsa`, `pulse`, `dsound`, `wasapi`, `oss`, `coreaudio`, `aaudio`, `shm`, `null`, `fifo`, `sock`, `rtp`, `hl2` |

If the subsystem changes and no device is supplied for it, the stale device id
is cleared so the new subsystem resolves its own default. Invalid subsystem →
error. Only a bad subsystem name returns an error: the reply is
`{"status":"ok"}` even when the audio fails to start or times out, in which
case the config is simply not persisted. Source: `ui_communication.c:171-277`.

### 3.2 `set_ptt_config`

Configure PTT (rig control). Applies via `ui_apply_ptt_config`, persists, and
republishes the radio list.

| Field | Meaning | Accepted values |
|---|---|---|
| `value` | PTT method | `none`, `hamlib`, `serial`, `cm108`, `hermes_shm`, `gpio` (legacy `serial_rts`) |
| `value2` | Device path; for `gpio`, the GPIO chip | e.g. `/dev/ttyUSB0`, `127.0.0.1:4532`; `/dev/gpiochip0` |
| `value3` | Hamlib model id | Integer > 0 (required for `hamlib`) |
| `value4` | Hamlib serial speed | Integer, clamped ≥ 0 |
| `value5` | Serial PTT line | `rts`, `dtr`, `both` |
| `value6` | Serial invert; for `gpio`, active-low | `none`, `rts`, `dtr`, `both`; `true`/`false` (or `1`/`0`) |
| `value7` | CM108 GPIO pin; for `gpio`, the BCM line | Integer 1–4; integer ≥ 0 |

Validation: `hamlib` requires `value3 > 0`; `serial` requires a non-empty
`value2`. `value2` always replaces the device path, so an empty one clears it;
only the omitted advanced fields (`value3`–`value7`) retain their current
values.  For `gpio`, `value2` is the chip and the saved serial/Hamlib device
path is left as it is (an empty `value2` keeps the saved chip). Source: `ui_communication.c:278-326`.

### 3.3 `set_waterfall`

Enable or disable the spectrum / waterfall feed.

| Field | Meaning |
|---|---|
| `value` | `"off"` disables; **any other value enables** |

Toggles `modem_set_spectrum_enabled`, starts/stops the spectrum publisher
thread, and persists `waterfall_enabled`. Source: `ui_communication.c:328-331`,
`ui_communication.c:369-403`.

### 3.4 `set_tx_gain`

Set the transmit gain.

| Field | Meaning |
|---|---|
| `value` | TX gain in dB as a string; `atof`, NaN/Inf → 0, clamped to **[-20, +20] dB** |

The dB value is converted to linear (`10^(dB/20)`) and pushed via
`modem_set_tx_gain`, then persisted to the INI. Source:
`ui_communication.c:333-348`.

### 3.4a `set_hl2_config`

Set the Hermes-Lite 2's radio settings (`-x hl2`, see
[HERMES-LITE-2.md](HERMES-LITE-2.md)).  An empty field keeps the current
value.  Applied at once, also mid-session, and persisted to the `[hl2]` INI
section.

| Field | Meaning |
|---|---|
| `value` | Dial frequency in Hz, upper sideband, `0..38400000` (out of range is an error); `0` = unset, never transmits |
| `value2` | RX gain in dB, clamped to **[-12, +48]** |
| `value3` | TX drive, clamped to **[0, 255]** |
| `value4` | PA: `"1"` on, `"0"` off |

The current values ride in the status event's `hl2` field.

### 3.4b `refresh_devices`

Re-list the capture and playback devices. No fields. The engine enumerates
the devices again and publishes `capture_dev_list`, `playback_dev_list`,
`input_channel` and `audio_system` (§5.2–§5.4) to every client, as it does
when a client connects. The lists are otherwise sent only on connect and after
`set_audio_config`, so a sound card plugged in later was not offered until a
restart (issue #556). The UI sends this when its Soundcards dialog opens.

The lists go to every connected client, and each carries the engine's current
selection. A UI that puts its pickers back to that selection when a list
arrives (the Fyne UI does) loses a choice its operator has made but not yet
applied, whenever any other client sends `refresh_devices`.

### 3.5 `set_callsign`

Persist the operator callsign so it survives a restart.

| Field | Meaning |
|---|---|
| `value` | Operator callsign (stored in `cfg.callsign`) |

Source: `ui_communication.c:350-359`.

### 3.6 `set_tcp_ports`

Set the TNC TCP ports: the ARQ control and data ports and the broadcast port
(issue #722). The Fyne UI sends it from **Settings > TCP Ports**.

| Field | Meaning |
|---|---|
| `value` | ARQ base port, decimal. Control is this port, data is this port + 1 |
| `value2` | Broadcast port, decimal |

The ports are **saved to mercury.ini and used from the next start**. The
running listeners are not moved, so a connected host client is not cut off.
Until the restart the engine still listens on, and reports to the embedded UI,
the ports it started with.

Refused with `{"status":"error",...}`, and nothing changed, when:

- either value is empty or not a plain decimal number;
- the ARQ base port is outside **1-65534** (base + 1 must also be a port);
- the broadcast port is outside **1-65535**;
- the broadcast port is the ARQ control or data port;
- any of the three ports is the engine's UI (WebSocket) port;
- mercury.ini cannot be written, or the engine was started without one. The
  ports in memory are then put back, so a later save of another setting does
  not write them either.

The engine's log says which rule refused it. Source: `ui_communication.c`
(`set_tcp_ports`, `ui_comm_tcp_ports_problem`).

### 3.7 `set_answer_bw500`

Whether 500 Hz sessions are taken (`[arq] answer_bw500`). The Fyne UI sends it
from **Settings > Connections**.

| Field | Meaning |
|---|---|
| `value` | `on` or `off` |

It applies from the next CALL, without a restart, and is saved to mercury.ini.
Any other value is refused with `{"status":"error",...}` and changes nothing.
The same error with `on` or `off` means that mercury.ini could not be written:
the setting is in use, but is lost at the next restart. `status` reports the
setting in use as `answer_bw500`. Source: `ui_communication.c`.

---

## 4. Command replies (server → same connection)

Sent on the connection that sent the command (`mercury_websocket.c:45-102`).

| Condition | Response |
|---|---|
| Handler returned 0 | `{"status":"ok","command":"<command>"}` |
| Handler returned non-zero `rc` | `{"status":"error","code":<rc>,"command":"<command>"}` |
| No command handler registered | `{"error":"no handler"}` |
| Empty message or > 8192 bytes | `{"error":"invalid message size"}` |
| JSON parse failure / missing `command` | `{"error":"malformed command JSON"}` |

`command` names the command answered, so a client can tell which change was
refused. It is left out when the name is not plain (`[A-Za-z0-9_]`), since it
comes from the client and is echoed only when it needs no escaping. Older
engines (1.9.27 and before) reply without `command`. Formatted by
`ws_json_command_reply` (`ws_json.c`).

---

## 5. Events (server → all clients)

Sent to every connected client via `ws_broadcast_json()` /
`ws_broadcast_binary()`.

| Event (`type`) | Encoding | Cadence / trigger |
|---|---|---|
| `status` | text JSON | Every 500 ms (`UI_PUBLISH_INTERVAL_US`) |
| `capture_dev_list` | text JSON | On connect / after an audio change / on `refresh_devices` |
| `playback_dev_list` | text JSON | On connect / after an audio change / on `refresh_devices` |
| `input_channel` | text JSON | On connect / after an audio change / on `refresh_devices` |
| `audio_system` | text JSON | On connect / after an audio change / on `refresh_devices` |
| `radio_list` | text JSON | On connect / after a PTT change |
| `history` | text JSON | On connect |
| spectrum | **binary** | Polled every 50 ms; sent only when a new spectrum is available |

The "on connect" lists are produced by the 500 ms publisher loop: a new client
sets a pending flag on connect (`ui_communication.c:106-113`) and the next
publish cycle broadcasts the device lists, `radio_list` and `history` to every
connected client, not just the newcomer, within up to 500 ms
(`ui_communication.c:740-896`).

### 5.1 `status`

Rendered by `ui_status_to_json()` (`gui_interface/ui_status.c:11-84`). Field
order is a stable wire format — do not reorder.

```json
{"type":"status",
 "bitrate":0,
 "snr":0.0,
 "user_callsign":"NOCALL",
 "dest_callsign":"",
 "sync":false,
 "direction":"rx",
 "client_tcp_connected":false,
 "bytes_transmitted":0,
 "bytes_received":0,
 "tx_gain_db":0.0,
 "tx_peak_dbfs":0.0,
 "waterfall":true,
 "audio_ok":true,
 "audio_error":"",
 "arq_tx_mode":"",
 "arq_rx_mode":"",
 "radio_frequency_hz":null,
 "radio_frequency_age_ms":null,
 "peer_snr":-99.9,
 "peer_snr_valid":false,
 "peer_hears_mode":""}
```

| Field | Notes |
|---|---|
| `bitrate` | Bits per second |
| `snr` | Signal-to-noise ratio of the last frame this station decoded (dB, 1 decimal): the control port's `SN` |
| `user_callsign` / `dest_callsign` | Local and destination callsigns |
| `sync` | ARQ/modem sync flag |
| `direction` | `"tx"` or `"rx"` |
| `client_tcp_connected` | TNC TCP client connected |
| `bytes_transmitted` / `bytes_received` | Counters |
| `tx_gain_db` / `tx_peak_dbfs` | TX gain and peak level |
| `waterfall` | Spectrum feed enabled |
| `audio_ok` / `audio_error` | Audio health and reason string.  `false` also while a capture device that opened delivers no audio (`capture: the capture device delivers no audio (still trying it)`); back to `true` when samples return.  Likewise while the playback device takes no audio: after three reopens in a row that bring nothing (`playback: the playback device takes no audio (still trying it)`); back to `true` when the device takes audio again.  With `[audio] pulse_keepalive` on, this can also happen while idle |
| `arq_tx_mode` / `arq_rx_mode` | Payload modes; see `WEBSOCKET_STATUS.md` |
| `radio_frequency_hz` / `radio_frequency_age_ms` | Cached Hamlib frequency, or `null` |
| `peer_snr` / `peer_snr_valid` | In a carousel session, how the peer last said it hears this station (whole dB from its control frames, or the connect's report); `-99.9` / `false` outside a session and before the peer has said.  `-24` and `+38` are the ends of the report's range: "-24 or worse", "+38 or better".  See `WEBSOCKET_STATUS.md` |
| `peer_snr_age_ms` | How long ago the peer said it (ms), or `null` while `peer_snr_valid` is false |
| `peer_hears_mode` | Highest rung the peer reports supporting |
| `freq_offset_hz` / `freq_offset_age_ms` | Carrier offset of the last decoded frame and its age, or `null` |
| `listen_mode` / `listen_mode_name` | The broadcast plane's listen mode (`MODE` index and name; `-1` and empty while unknown) |
| `busy` | What holds the modem: `"arq"`, `"broadcast"` or `""` |
| `broadcast` | The host's broadcast carousel: `{"state":S,"cycle":N,"cycles_total":N,"frames_sent":N}` |
| `hl2` | On `-x hl2`, `{"frequency_hz":N,"rx_gain_db":N,"tx_drive":N,"pa":bool}`; `null` otherwise |
| `answer_bw500` | Whether 500 Hz sessions are taken (`set_answer_bw500`); absent up to 1.9.28 (last field) |

See [WEBSOCKET_STATUS.md](WEBSOCKET_STATUS.md) for the full semantics of the
ARQ-mode, frequency and peer fields.

### 5.2 `capture_dev_list` / `playback_dev_list`

Built by `ui_device_list_to_json()` (`ui_status.c:86-110`):

```json
{"type":"capture_dev_list",
 "selected":"plughw:0,0",
 "list":[{"name":"Built-in Audio","id":"plughw:0,0"}]}
```

`type` is `capture_dev_list` or `playback_dev_list`.

### 5.3 `input_channel`

```json
{"type":"input_channel",
 "selected":"left",
 "list":["left","right","stereo"]}
```

Source: `ui_communication.c:796-800`.

### 5.4 `audio_system`

```json
{"type":"audio_system",
 "selected":"alsa",
 "list":["alsa","pulse"]}
```

`list` contains only the subsystems compiled into this build. Source:
`ui_communication.c:802-818`.

### 5.5 `radio_list`

```json
{"type":"radio_list",
 "selected":"",
 "device_path":"/dev/ttyUSB0",
 "serial_speed":9600,
 "ptt_method":"serial",
 "ptt_line":"rts",
 "ptt_invert":"none",
 "cm108_gpio":1,
 "gpio_chip":"/dev/gpiochip0",
 "gpio_line":17,
 "gpio_invert":false,
 "list":[{"name":"None","id":"-1"}]}
```

`list` is the Hamlib model list with `None` first.  `gpio_chip`,
`gpio_line` and `gpio_invert` are the `gpio` method's settings. Source:
`ui_communication.c:822-868`.

### 5.6 `history`

Wraps the persisted chat ring (each line is a complete JSONL object) into a
single frame (`ui_history.c:26-50`):

```json
{"type":"history",
 "messages":[
   {"ts":1700000000,"ms":123,"plane":"arq","dir":"rx",
    "peer":"MYCALL","text":"hello"}
 ]}
```

Message fields: `ts` (epoch seconds), `ms` (milliseconds), `plane`
(`arq`|`bcast`), `dir` (`tx`|`rx`), `peer`, `text`. Source:
`common/message_store.c:411-414`.

### 5.7 Binary spectrum / waterfall frame

Sent while the waterfall is enabled. The publisher polls the modem every 50 ms
and emits a frame only when a new spectrum is available
(`ui_communication.c:909-962`). All multi-byte fields are **little-endian**.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Magic, `uint32` = `0x4D435259` (bytes `59 52 43 4D` = `"YRCM"`) |
| 4 | 2 | FFT size (`uint16`), number of bins |
| 6 | 2 | Sample rate (`uint16`) |
| 8 | `fft_size × 4` | `float32` dB bins |

Total length = `8 + fft_size * 4`.

---

## 6. WebSocket-level behaviour

Handled by `gui_interface/websocket/ws_frame.c` and `ws_server.c`. Opcodes
(`ws_frame.h:22-27`): `CONT 0x0`, `TEXT 0x1`, `BINARY 0x2`, `CLOSE 0x8`,
`PING 0x9`, `PONG 0xA`.

- Fragmented messages are reassembled (continuation frames supported).
- `Ping` → `Pong` is answered automatically.
- `Close` is echoed back; codes below `1000` and the reserved `1005`, `1006`,
  `1015` are normalised to `1000`.
- Protocol violations close the connection with **1002** (unknown opcode,
  continuation without a start frame, interleaved fragments, unmasked client
  frame, oversized or fragmented control frame).
- A message larger than the limit closes with **1009**.
- Server-to-client frames are never masked (RFC 6455).

---

## 7. Configuration

INI (`mercury.ini.example:11-32`):

| Key | Default | Meaning |
|---|---|---|
| `ui_enabled` | `false` | Enable the WebSocket server |
| `ui_port` | `10000` | Listen port |
| `ui_protocol` | `ws` | `ws` (plain) or `wss` (TLS) |
| `ui_tls_cert` | `/etc/ssl/certs/hermes.radio.crt` | PEM certificate for `wss` |
| `ui_tls_key` | `/etc/ssl/private/hermes.radio.key` | PEM private key for `wss` |
| `waterfall_enabled` | `true` | Start the spectrum feed |

CLI flags: `-G` enable UI WebSocket, `-U <port>` set the port, `-T` enable
WSS/TLS, `-W` disable the waterfall (see `mercury.1`).

---

## 8. Example session

```text
# Enable waterfall and set a callsign
{"command":"set_waterfall","value":"on"}          -> {"status":"ok"}
{"command":"set_callsign","value":"N0CALL"}       -> {"status":"ok"}

# Set 10 dB TX gain
{"command":"set_tx_gain","value":"10"}            -> {"status":"ok"}

# Re-list the sound cards, e.g. after plugging one in
{"command":"refresh_devices"}                     -> {"status":"ok"}
   then capture_dev_list, playback_dev_list, input_channel, audio_system

# Bad PTT config: hamlib requires a positive model id
{"command":"set_ptt_config","value":"hamlib","value3":"0"}  -> {"status":"error","code":-1}

# Unknown command
{"command":"frobnicate"}                          -> {"status":"error","code":-1}
```

---

## 9. Source map

| File | Role |
|---|---|
| `gui_interface/ui_communication.c` | Command dispatcher (`ui_comm_handle_command`) and event publishers |
| `gui_interface/ui_transport.h` | The UI transport interface and `UI_MAX_MESSAGE_SIZE` |
| `gui_interface/websocket/mercury_websocket.c` | Its websocket implementation: JSON parse, ack/error replies, broadcast |
| `gui_interface/websocket/ws_server.c` | Poll loop, handshake, framing, HTTP, broadcast queue |
| `gui_interface/websocket/ws_server.h` | Server options and callbacks |
| `gui_interface/websocket/ws_frame.c` / `.h` | RFC 6455 frame codec |
| `gui_interface/websocket/ws_json.c` / `.h` | Flat-JSON parser, `ws_command_t`, UTF-8 sanitiser, command replies |
| `gui_interface/websocket/ws_crypto.c` / `.h` | SHA-1 + base64 for `Sec-WebSocket-Accept` |
| `gui_interface/websocket/ws_tls.c` / `.h` | Optional WSS via OpenSSL |
| `gui_interface/ui_status.c` | `status` and device-list JSON rendering |
| `gui_interface/ui_history.c` | `history` event rendering |
| `common/message_store.c` | Chat history ring and JSONL message format |
