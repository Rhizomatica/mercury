# Short connect frames

Part of [CAROUSEL-SPEC.md](CAROUSEL-SPEC.md), whose S0 and S1 rows are marked
**[short connect]** where these frames change them.

A CALL or an ACCEPT is 14 bytes, which the MFSK floor pads to its 100-byte
frame (13.5 s; 27 s at 500 Hz).  `arq:short_connect` sends the caller's
MFSK CALLs first on two short connect frames: the floors' geometries,
preambles and patterns, 16 bytes (the frame and its CRC) on a rate-1/5
640-bit code, 2.4 times shorter.  Through the real modem under Watterson
poor (30 bursts a point) the 1 kHz one decoded 22/30 at -10 dB SNR3k where
the floor's frame decoded 2, and the 500 Hz one 21/30 at -14 dB where the
500 Hz floor's decoded none.  The CALL and ACCEPT frames do not change: the
carrier is the negotiation.  Reaching a callee without short frames takes
at least two MFSK attempts: a short CALL and an ordinary one.  A wide caller
with both floors enabled saves the third attempt for the ordinary 500 Hz
frame if it has exactly three.  See RETRIES in `TNC.md`.

Off by default, and then a station neither sends nor listens for them, so
both ends need it on.  `arq:call_scanning` comes before it: its CALLs stay on
the control mode and the floor.

It costs time on a steady signal near -11 dB SNR3k: the call connects sooner,
but the session starts on the 500 Hz floor (last row below).  Two stations over
a simulated channel, 1 KB one way and 64 bytes back, median time from CONNECT
to the reply, off -> on: steady -11 dB 332 -> 548 s (4 paired runs, slower in
all).  It saved time at steady -12 dB, 628 -> 555 s (3), and under Watterson
poor at -11 dB, 748 -> 560 s (8; 6 finished in 15 minutes with it off, all 8
with it on).

| Change | Where | Risks |
|---|---|---|
| Modes 106 (`MERCURY_MODE_MFSK_SC`) and 107 (`_N32_SC`): `mfsk_ldpc_4_20`, 5.44 and 10.88 s bursts; timing rows 5.85 and 11.65 s, payload 14 (the control frame's: no mode is told apart by size but the TX fallback's choice of the control buffer, where connect frames go). | `modem_mfsk.[ch]`, `arq_protocol.c`, `modem.c` (pool) | a long decoder behind a short burst, and the other way: 20/20 each at -6 dB AWGN (`test_mfsk_modem_short_connect_frames`) |
| Two more call listeners (`w_sc`), opened only with `arq:short_connect` on, at the short frames' two geometries, fed while LISTENING or ACCEPTING, flushed and dropped with the floors'. | `modem.c` | Pi 4, both listeners together in noise: process CPU 15.66 to 18.30 % of one core, +12.18 MiB RSS (four paired 45 s runs, BW2300 and BW500; #872) |
| The caller's rotation and its one control-mode CALL (S0), the answer on the CALL's own short frame and the session floor of its geometry (S1); the callee's window after a short ACCEPT is its floor's. | `call_fast_slots`, `arq_call_carrier`, `session_floor_mode`, `accept_rx_window_ms`, `call_must_wait`; TLA+ `specs/connect/ConnectCarrier.tla` (`Short`, `EShort`; `_short`, `_short_narrow`, `_short_cmfsk`, `_shortonly`, `_short_old`, `_sc3`, `_sc4`; mutants `Mut_scfloor`, `Mut_sciv`, `Mut_scbudget3`, `Mut_scbudget4`) | a weak callee without the short frames is reached later: conn_bench, 60 seeds, cliff:-9 mean connect 80 -> 108 s, fade:-14 connected 56 -> 46.  With both on, off -> on, both ends within 60 s: fade:-6 29 -> 55, fade:-9 3 -> 58, fade:-12 1 -> 31, cliff:-9 1 -> 60; mean connect at fade:-9 84 -> 39 s, cliff:-15 159 -> 85 s; from 0 dB up unchanged.  The sim's fading model gives the short frames only their lower cliff, not the ~3 dB they gained under real fading |
| After a 1 kHz short frame whose CALL read -11 dB or below, the session's floor is the 500 Hz MFSK, not the 1 kHz one.  The 1 kHz short frame decodes about 2 dB below its floor: through the real modem under Watterson poor (40 bursts a point) 26, 23 and 15 at -10, -11 and -12 dB SNR3k, the 1 kHz floor's frame 6, 0 and 0, the 500 Hz floor's 37, 36 and 29.  Such a session connected and carried nothing.  The short ACCEPT reports the most recent CALL on that carrier in whole dB.  A wide-only callee reports at least -10 dB there; a wide-only caller refuses an ACCEPT that selects a 500 Hz floor. | `session_floor_mode`, `ARQ_SC_DEEP_FLOOR_DB`, `accept_rx_window_ms`; `test_short_connect_read_weak_takes_the_deep_floor`; TLA+ `specs/connect/ShortFloor.tla` (repeat, rounding and wide-only hosts) | a frame there takes 27 s, not 13.5: on a steady signal at -11 to -13 dB the callee's first data comes at 77 s, not 51 (92 with the setting off).  conn_bench, 600 seeds, first data delivered, before -> after (off): fade:-12 582 -> 600 (599), fade:-13 541 -> 599 (582), fade:-14 472 -> 574 (529), cliff:-14 34 -> 593 (583); -10 dB and up unchanged |
