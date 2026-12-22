# specs/notices

What a callee tells its host about an incoming call (`PENDING`,
`CANCELPENDING`, `CONNECTED`, `DISCONNECTED`), as `datalink_arq/arq_fsm.c` and `arq.c` say
it:
- `fsm_listening`'s `RX_CALL` (`cb_notify_pending`);
- `fsm_accepting`'s ACCEPT-retry exhaustion;
- the ACCEPT fallback and its hold of the host (`ARQ_TD_HOLDING`,
  `ARQ_ACCEPT_FALLBACK_HOLD_MS`, `release_fallback_hold`);
- `car_connect_callee`;
- `pending_hold` and `arrival_hold`;
- `accept_connects_early` and `accept_cancel_host`: with `arq:short_connect`,
  `CONNECTED` as an ACCEPT on a short connect frame ends (`Early`).

    java -cp /opt/TLA+Toolbox/tla2tools.jar tlc2.TLC -workers 2 \
        -metadir /tmp/tlc-notices -config CalleeNotices.cfg CalleeNotices.tla

What it models:

- The callee's states: `idle` (LISTENING), `accepting`, `fallback`
  (LISTENING after the ACCEPT retries ran out, still seeded for the caller),
  `connected`, and `off` (the host took the radio: LISTEN OFF or its own
  CONNECT).
- `held` is the code's hold (`teardown == ARQ_TD_HOLDING`).
- `inHold` is time: within `ARQ_ACCEPT_FALLBACK_HOLD_MS` (90 s) of our last
  ACCEPT, while a caller that took it may still come.
- `aPend` is `arrival_hold`'s own `PENDING`: a decoder locked on a frame
  while LISTENING, before anything has decoded (#527).
- The host's view is `hp`, a `PENDING` not yet ended by a `CANCELPENDING`
  or a `CONNECTED`. `PENDING` may repeat (`pending_hold`, every 20 s).
- What can happen:
  - the caller's CALL decoding;
  - a lock that ends with no CALL for us (another station's frame, noise,
    or a caller's poll that did not decode);
  - the retries running out, with an ACCEPT keyed or not, and within the
    hold's time of it or not;
  - the hold's end, then the fallback's end;
  - the caller's first frame (the connect);
  - the caller's DISCONNECT;
  - the host's DISCONNECT/ABORT, LISTEN OFF or CONNECT;
  - LISTEN ON again;
  - a session's end.
- `early` is the code's `host_connected_early`, and `hc` the host's view:
  `CONNECTED`, with no `DISCONNECTED` after it.
- Time is abstract: the two timers are actions, and the hold's always
  comes first.

Not modelled:

- The caller (specs/connect has the handshake). Its frame, its DISCONNECT
  and a new CALL may come whenever they could.
- LISTEN OFF's grace in ACCEPTING (`ARQ_TD_LISTEN_OFF`): here it is
  honoured at once.
- The ABORT hold after a session (specs/teardown, `HoldOwnSession`).

Properties:

- `NoStrayCancel`: no `CANCELPENDING` without a `PENDING` open, so each
  `PENDING` gets one end.
- `Settled`: the host is held exactly while the callee answers
  (ACCEPTING), holds the fallback, or an arrival lock lasts. No path out
  of any of these leaves a `PENDING` open behind it.
- `LateHeld`: in the fallback, within the hold's time, the host is held,
  so a late connect finds a scanning host still on the channel.
- `HeldInTime`: the code holds only in the fallback, within its time.
- `HostKnows`: the host thinks it is connected exactly while a session is up,
  or it was told early and the call is still on.
- `OneEach`: no second `CONNECTED`, and no `DISCONNECTED` without one.

`CONNECTED` may come with no `PENDING` open. That happens with a late
connect after the hold, from a frame no decoder locked on first (the
500 Hz MFSK is not watched for arrivals). A host takes it as a connect
like any other.

The hold (2026-11-24, #657): on air (VE4KLM answering K7EK, 30 m,
2026-11-23 08:24 and 15:37) the caller took our last ACCEPT. We decoded
none of its polls in ACCEPTING, and its next poll connected from the
fallback, 70 s and 51 s after that ACCEPT. But `CANCELPENDING` had gone
when the retries ran out, 31 s and 12 s before the `CONNECTED`. JNOS
does not scan, so the connect survived; a scanning host would have hopped
in between.

Mutants (each `.cfg` gives the violated property):

- `Mut_early.cfg`: `CANCELPENDING` as the retries run out (before #657).
  `LateHeld` is violated: call, retries out, and the host is released
  within the hold's time.
- `Mut_noguard.cfg`: `arrival_hold` runs during the hold (#657 before
  77bcbd4c). A caller's poll that locks and does not decode (the very case
  the fallback is for) ends in a `CANCELPENDING` mid-hold, and `Settled` is
  violated in 5 states. Played on, the hold's own `CANCELPENDING` follows
  with none open.
- `Mut_silent.cfg`: the host's DISCONNECT leaves a held fallback without
  its `CANCELPENDING` (no `release_fallback_hold` on `APP_DISCONNECT`).
  `Settled` is violated.
- `Mut_earlypend.cfg`: `pending_hold` goes on after an early `CONNECTED`.
  `Settled` is violated.
- `Mut_earlysilent.cfg`: the hold's end tells a host that has `CONNECTED` a
  `CANCELPENDING`, not a `DISCONNECTED`. `NoStrayCancel` is violated.

`CalleeNotices.cfg`: no error, 8 distinct states.
`CalleeNotices_early.cfg` (`Early`): no error, 10 distinct states.

## BufferZero

`BUFFER 0` tells the host that the peer has acknowledged every byte, and a
host gives up its copy on it. The model checks that it is never said, before
the session's `DISCONNECTED`, while a byte is not acknowledged (#834). It has
the steps the TCP reactor can see from its own thread:
- its count is two reads, the queue and then the FSM's published count
  (`arq_buffer_bytes_nowait`);
- bytes moving from the queue to the carousel (`session_tx_read`);
- the peer's DISCONNECT, our reply, then the notice (`ARQ_TD_REPLYING`,
  `notify_session_ended`), and the ends that go straight to the notice;
- an encrypted session failing (`crypto_abort`): its queue is dropped at
  once, and the notice comes only after the teardown.

    java -cp /opt/TLA+Toolbox/tla2tools.jar tlc2.TLC -workers 2 \
        -metadir /tmp/tlc-notices -config BufferZero.cfg BufferZero.tla

Properties: `NoFalseZero`, and `CleanEnd` (the next session starts at 0).
Not modelled: `ABORT`, `CLEANTXBUFFER` and a redial that replaces a session
still ending, where the host itself lets its bytes go.

| Configuration | Result |
|---|---|
| `BufferZero` | no error |
| `Mut_bufzeroed` | violates `NoFalseZero`: the count at 0 from the peer's DISCONNECT on, about a second before the host is told (up to 1.9.28) |
| `Mut_bufbare` | violates `NoFalseZero`: bytes leave the queue with the published count still 0 (up to 1.9.28) |
| `Mut_bufifqueued` | violates `NoFalseZero`: the notice raises the count only if bytes are queued, and the host writes one more |
| `Mut_buforder` | violates `NoFalseZero`: the reactor reads the published count first |
| `Mut_buffailed` | violates `NoFalseZero`: an encrypted session fails, and its queue is dropped with the count at 0 |
| `Mut_bufunheld` | violates `NoFalseZero`: the count is raised as the session fails, and the next exact count undoes it |
