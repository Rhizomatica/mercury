# Measuring a short request and reply on two radios

A faster CONNECT can hide an expensive return path. Measure the exchange and
close separately before attributing a change in session time to acquisition.
Use dummy loads. The result is a short-call timing, not a calibrated
sensitivity measurement, an OTA test or a bulk transfer rate.

## Procedure

Use two isolated bench radios and record the direction, drive, levels and
exact builds. Use a monotonic clock on the caller for all four timestamps.
Do not subtract timestamps from different hosts.

1. With both control ports ready, give each station its own callsign with
   MYCALL, set BW2300 and request COMPRESSION OFF. Set the responder to
   LISTEN ON. Start timing just before sending CONNECT.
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
