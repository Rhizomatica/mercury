# Measuring a short request and reply on two radios

A faster CONNECT can hide an expensive return path. Measure the exchange and
close separately before attributing a change in session time to acquisition.
These are dummy-load observations, not calibrated sensitivity measurements,
OTA results or bulk transfer rates.

## Procedure

Use two isolated bench radios and record the direction, drive, levels and
exact builds. Use a monotonic clock on the caller for all four timestamps.
Do not subtract timestamps from different hosts.

1. With both control ports ready, set BW2300 and request COMPRESSION OFF.
   Set the responder to LISTEN ON. Start timing just before sending CONNECT.
2. Record CONNECTED, then open the data streams. Write a 30-byte request.
   Read exactly 30 bytes at the responder, compare them, then write a
   different 30-byte response. Use deterministic data, for example
   `hashlib.shake_256(bytes([i])).digest(30)` for i = 0 and 1 respectively.
3. Record when the caller has received and verified all 30 response bytes.
   Request DISCONNECT and record the caller's DISCONNECTED. Separately
   verify both peers' terminal states and the reason for closing. Keep both
   modems alive until both have finished. A local close is not a peer ACK.
4. Save timeouts, mismatches and unconfirmed closes, not just successes.
   For a performance comparison alternate order and direction, change one
   option at a time, repeat, and report completion counts with timings.

## Observation, 2026-12-22

Two Pi 4 hosts with RTP audio, sBitx calling IC-7100, same dial and radio
settings for each call. The Mercury runs used the same local integration
binary, including the changes under review in [#886](https://github.com/Rhizomatica/mercury/pull/886),
[#887](https://github.com/Rhizomatica/mercury/pull/887) and
[#888](https://github.com/Rhizomatica/mercury/pull/888). The switches are
experimental, not instructions for configuring a release. One call each
in the order below. All four exchanged the correct bytes. Seconds rounded
independently; power values are sampled forward maxima, not calibrated RF.

| Build | Setup | Exchange | Close | Total | Caller / responder (W) |
|---|---:|---:|---:|---:|---:|
| Mercury, short_call and start_mfsk2k off | 67.289 | 40.451 | 10.514 | 118.254 | 0.4 / 8.2 |
| Mercury, both on | 27.746 | 55.871 | 10.614 | 94.232 | 0.6 / 8.4 |
| Xara, registered at both ends | 9.098 | 19.964 | 3.593 | 32.654 | 0.2 / 8.0 |
| Data2G, local disconnect only | 21.315 | 51.035 | 18.459 | 90.808 | 1.0 / 9.5 |

Executable SHA-256 prefixes: Mercury `f86b71b27c9f`, Xara `33ed3eafc8f3`,
Data2G `4c81e80a7c5a`. Data2G used a pipe-to-RTP bridge and did not enforce
COMPRESSION OFF. Its caller logged an unconfirmed close. The responder's
12 s shutdown grace was shorter than the gap between the two disconnect
events, so the harness may have interfered. Both Mercury callers logged
`peer_ack`. The first run needed separate verification of service restoration
after its measurement ended.

## Where the time went

With both switches on, the responder decoded the PSKC CALL, but the
caller missed the response. A DATAC16 retry and MFSK reply established
the link. The responder then decoded the request on DATAC3. It sent three
13.53 s bursts during the exchange; the caller logged only two MFSK
decodes in that interval (-11.06 and -10.08 dB) and polled for the reply
between them. These are decoder estimates, not channel SNR settings.

Setup was 39.543 s shorter, but the exchange was 15.420 s longer. Look
at when the reply becomes available relative to the first ACK, the cost
of a missed ACK, and the subsequent poll. Neither a single pair nor the
different sampled RF levels support a ranking across channels, a change
to defaults or attribution to one patch.
