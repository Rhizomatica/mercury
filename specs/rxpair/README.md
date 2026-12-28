# Which audio did the worker just read?

The dispatcher in `modem/modem.c` tees capture into the control and
payload rings. For a seeded PSK3 decode to identify a false control
acquisition, the two positions must refer to the same input, even if a
worker is late. A worker need not get a position. It must not get a
wrong one.

`RxPosition.tla` models one ring, its sole reader and the dispatcher.
A write is one quantum. The worker can take any positive number of
queued quanta at once and pause between any steps. The other ring can
only suppress publication (a drop or a flush), never change our queue.
The invariant `Captured` checks that every accepted snapshot dates the
last quantum actually taken: published head minus remaining queue size.
The model uses a one-position gap to distinguish a flush. C uses a
one-second gap to put old notifications outside the overlap window.

Run `make tla-quick TLA_ONLY=rxpair/` from the root. The finite input
ends after `Steps` writes or flushes, so deadlock checking is off.

| Config | Result | Change |
| --- | --- | --- |
| RxPosition | OK, 506177 distinct states | Capacity 4, 12 steps |
| RxPosition_used | Unused violated | A snapshot really is accepted |
| Mut_torn | Captured violated | Keep the old head visible during a write |
| Mut_once | Captured violated | Do not recheck the head after measuring |
| Mut_equal | Captured violated | Publish at exactly one ring after a drop |
| Mut_pending | Captured violated | Publish with an outstanding flush |
| Mut_lateack | Captured violated | Clear the request after clearing the ring |

The last six cases use capacity 2 and 8 steps. At exactly one ring
after a drop the reader can still be holding the last pre-drop chunk:
it freed a whole ring, and has not yet measured the refill. With a late
acknowledgement a second flush can be lost: clear, enqueue, flush again,
then acknowledge the first request. The ring still holds pre-flush data.

This is a bounded scheduling check. It assumes atomic ring operations.
It does not model the detector, sample history inside a codec or the
timing of replies. See `tests/modem/test_ctl_modem.c` for waveform
regressions and `tests/modem/test_rx_inflight.c` for the C snapshot rules.
