# Carousel data plane: protocol specification

Derived from the code by reading it, at commit 2c07bf4: every `file:line`
reference is to that commit.  Section 11 lists what has changed since (the
integrity work, branch carousel-integrity), and the rules it touched are
updated where they stand, marked **[since 2c07bf4]**.  The code is normative; this is the reference for
reviewing it, modelling it and re-implementing it.  What has been verified
against it is in [specs/carousel/README.md](https://github.com/Rhizomatica/mercury/blob/mercuryv2/specs/carousel/README.md) (a TLA+
model of the block layer) and `tests/sim/car_explore.c` (the real carousel.c
under every loss and sensing-failure pattern up to a bound).  Section 8 lists
the risks found while writing it; section 9, where the older
[CAROUSEL-ARQ.md](CAROUSEL-ARQ.md) disagrees with the code.


Source of truth: `datalink_arq/carousel.c` (abbrev. **C**), `datalink_arq/carousel.h`
(**H**), `datalink_arq/arq_fsm.c` (**F**), plus the few runtime hooks they call
(`datalink_arq/arq.c` **A**, `modem/modem.c` **M**, `datalink_arq/arq_protocol.[ch]` **P**).
Every rule cites `file:line`. Where `docs/CAROUSEL-ARQ.md` disagrees with the code,
the code wins; the differences are listed in section 9.

Notation. `now` is the event time in ms. Timer `T := x` means `deadline[T] = x`
(`x == 0` is stored as 1, C:352). "Disarm T" means `deadline[T] = 0` (C:353).
`A(lv)` = frame airtime of rung `lv`; `gap(lv)` = inter-burst gap; `CTL` = air of
one control frame (see 1.4). `round_air(lv,n) = n*A(lv) + max(n-1,0)*gap(lv)` (C:194-197).

---

## 1. Scope and assumptions

### 1.1 What is modeled

The carousel runs only while the ARQ session is in `ARQ_CONN_CONNECTED` and
`sess->car_active` (F:2408). It is the only data plane: since the carousel-only
build (section 14) there is no stop-and-wait data-flow sub-FSM. CALL/ACCEPT
(connect) and DISCONNECT (teardown) are the generic ARQ FSM; only the parts
that touch the carousel are specified here (section 5.12).

### 1.2 Physical/link assumptions (what the code relies on)

| # | Assumption | Where it shows |
|---|---|---|
| A1 | Half duplex. A station never receives while its own keydown (or pattern) is on the air. `tx_busy` is true from `keydown()`/`send_pattern()` until `car_on_tx_done()` (C:382-387, C:1177, C:1644). | runtime emits exactly one `ARQ_EV_TX_COMPLETE` per keydown/pattern (A:170-175, F:2312-2314); a dropped keydown forces PTT-off so TX_COMPLETE still comes (A:250-266) |
| A2 | Two decoders during a session: the **control decoder** (DATAC16) always runs; the **payload decoder** is bound in advance to exactly one mode via `bind_rx` → `sess->peer_tx_mode` (F:1411, C:389-393). The MFSK call-listener is not fed while connected (M:2865-2873). | a burst in any other payload mode is not decoded at all, and is not even carrier (comments C:597-599, C:1217-1218) |
| A3 | Frames are **erasure-or-correct**: each coded frame carries CRC16 XOR a 16-bit session seed (M:1192); a frame is delivered to the carousel only if it matched the seed (`seeded`, M:2409, M:2041-2047 → A:775-789 → `ARQ_EV_RX_CAROUSEL`). **[since 2c07bf4]** Each block also ends in a 4-byte check (3.1), and a failed check ends the session (R1). | |
| A4 | Seed = CRC16(session_id ‖ nonce ‖ CALLER ‖ '/' ‖ CALLEE) (**[since 2c07bf4]** nonce: the callee's 16 bits from the ACCEPT, 3.4, little-endian), callsigns upper-cased, never 0 (0 → 0x5A5A) (F:1461-1480). Set on the callee when it sends a carousel ACCEPT (F:914-918), on the caller when it hears one (F:1758); cleared when the station enters DISCONNECTED/LISTENING (F:201-203, F:1515-1520), except while the reply to the peer's DISCONNECT is still to go (`ARQ_TD_REPLYING`), and in a callee's linger (`ARQ_TD_LINGER`, S8), which clears it as it ends. While set, HARQ is off and DATAC16/MFSK still accept plain-CRC frames (CALL, ACCEPT, DISCONNECT, broadcast) (M:1872-1897). | |
| A5 | **Patterns** (**[step 3]** ACK/BREAK tone lists bound to the session seed, `mfsk_session_patterns`; see section 12) (ACK/BREAK, ~0.64 s Welch-Costas tone bursts, `PATTERN_AIR_MS`, C:98) carry no bits beyond the 1-bit kind. Before step 3 they had **no session binding**; since step 3 the binding is the tone list itself, not a field. The detector runs only while `car_expect_pattern()` is true (C:1730-1733 → F:1384-1388 → A:1331 → M:2966-2978). Detection is reported ~0.25 s after the pattern ends (comment C:99-101). | |
| A6 | **Carrier sense** (**[step 3]** also a heard NAV header: `nav_busy_until_ms`, section 12) = `io.peer_keyed` = `peer_is_transmitting()` (F:1420, F:1245-1258): true iff (busy detector on and busy — off by default) OR `now < rx_frame_busy_until_ms` (a preamble was caught: busy for one frame duration of that decoder's mode, cleared when any frame decodes; A:1267-1283, M:2988-2995) OR `now - last_rx_sync_ms < ARQ_CHANNEL_SYNC_HOLD_MS (250)` (P:341, A:1295-1298). It cannot see a burst in a mode neither decoder is bound to, nor one too weak to sync on (hidden terminal). | |
| A7 | No reordering, no duplication on the channel; a frame is decoded at (approximately) its end. Event processing is serialized on one event-loop thread (`g_sess_lock`). | |
| A8 | Each carousel function is pure protocol: no clock, no threads; time arrives as `now` (H:25-27). The FSM converts `car_next_deadline()` into the session deadline (F:4010-4021) and fires `ARQ_EV_TIMER_CAROUSEL` → `car_on_time()` (F:2323-2334). | |

### 1.3 The ladder (rungs) and derived per-rung constants

`LADDER` (C:130-134); payload bytes and airtime from `arq_mode_table` (P:91-105,
read via `mode_payload`/`mode_air`, C:157-167). `ppf = (payload - 6) / 24`
(C:193). `gap` (C:136-139). `keydown_cap` (C:852-858). `block_k_for` (C:419-428).
`min_db` (C:776-787). Start threshold (C:1533-1551).

| lv | mode | payload B | A(lv) ms | ppf | gap ms | keydown_cap | block K | level_min_db | start if SNR ≥ |
|---|---|---|---|---|---|---|---|---|---|
| 0 | MFSK (floor) | 98 | 13500 | 3 | 200 | 2 | 15 | -99 | (default) |
| 1 | DATAC15 | 30 | 4400 | 1 | 100 | 3 (slow-rung cap) | 14 | -7 | -3 dB |
| 2 | DATAC4 | 54 | 5800 | 2 | 100 | 3 (slow-rung cap) | 22 | -6 | never a start |
| 3 | DATAC3 | 126 | 3820 | 5 | 100 | 7 | 80 | -1 | +1 dB |
| 4 | DATAC1 | 510 | 4810 | 21 | 100 | 6 | 96 | +3 | +8 dB |
| 5 | DATAC17 | 1180 | 7400 | 48 | 100 | 4 | 96 | +7 | +12 dB |
| 6 | QAM16C2 | 1213 | 3700 | 50 | 200 | 8 | 96 | +13 | +18 dB |
| 7 | QAM64C2 | 1192 | 2050 | 49 | 200 | 14 | 96 | +18 | never a start (BW2300/BW2750 only) |

Control mode: DATAC16, 14 payload bytes, 3740 ms (P:92, P:208).

**[bw500-cap]** The session's bandwidth caps the ladder at `max_level`
(`car_max_level_for_bw`): the level of each bandwidth's top mode, 6 for BW500
(QAM16N2) and 7 for BW2300 and BW2750 (QAM64C2, QAM64C2W).  `LADDER_500[7]`
repeats QAM16N2 only so that every ladder has `CAR_NLEVELS` entries; a frame
that names a level over the session's top (`ladder_top`) is dropped in
`decode_ctl`.  The start rung stays at most 6, so the ACCEPT is unchanged.  Since 1.9.25 the
narrowing comes from the ladder itself (`ladder_for_bw`: BW500's rungs are
MFSK500 to QAM16N2); through 1.9.24 the cap held BW500 at 3 (DATAC3).  Both
ends derive the cap and the ladder from the bandwidth the connect negotiated (the ACCEPT carries
min(caller, callee)), so they agree.  No rung above `max_level` is chosen,
started on or sent (invariant I-BW, section 7).

**[fsk-ladder]** A session whose connect negotiated it (§3.4, §24;
`[arq] fsk_ladder`, off by default) runs the FSK ladder on BW2300 and BW2750
(`car_set_ladder`): MFSK floor, MFSK2K, **MFSK_W4** (16 tones at 125 Hz,
125-byte frame, 4.08 s; timing row 4.47 s, payload 123), PSK3, DATAC3, DATAC1,
DATAC17 (DATAC17W), QAM16C2 (QAM16C2W): every rung from PSK3 up one level
higher, and no 64-QAM, so level 7 is 16-QAM and `[arq] rung7` does not gate it
(`rx_top`).  A session on the 500 Hz floor has the same above level 0; BW500
is unchanged.  A frame's level is looked up on the session's own ladder
(`frame_level`); the start rung is the mode the plain table picks, at its level
there, at most 6 (`fsk_start`: MFSK_W4 is not a start).  `level_min_db` of
MFSK_W4 is `ARQ_SNR_MIN_MFSK_W4_DB` (-5.8), and its gate half the others'
(1.5 dB: `car_rung_gate_db`).

### 1.4 Global constants (C:51-124 unless noted)

| Name | Value | Name | Value |
|---|---|---|---|
| CAR_PIECE | 24 B (H:42), the max; a session's size is `piece_of(c)` | CAR_MAX_K | 96 (H:49) |
| CAR_PIECE_FLOOR | 23 B (H:48), when the caller's start rung is 0 (`piece_for_start`) | | |
| CAR_WIN | 8 (H:49) | CAR_NLEVELS | 8 (H:50) |
| CAR_POLL_BYTES | 14 (H:52) | CAR_KEYDOWN_MAX | 17 (H:53); runtime cap ARQ_KEYDOWN_FRAMES 17 (A.h:90) |
| FRAME_HDR / SEG_HDR | 2 / 4 B | FB_UNSEEN | 255 (wire 127) |
| RS_MAX_PIECES | 256 (rs_erasure.h:20) | SLOW_RUNG_FRAMES | 3 |
| TURN_QUANTUM_MS | 30000 | TURN_CAP_MS | 45000 |
| MAX_KEYDOWN_MS | 30000 (a station may hold its own lower: `arq:max_keydown_s`, §20) | HEAD_MS (H) | 110 |
| TAIL_MS (T) | 200 | GUARD_MS (G) | 700 (P:211) |
| ISS_GUARD_MS (IG) | 900 (P:222) | CHAIN_GAP_MS (CG) | 300 (P:340) |
| RESEND_RUN | 2 | WINDOW_MARGIN_MS (WM) | 1000 |
| SENSE_MS (S) | 1400 | CARRIER_CHECK_MS (CC) | 250 |
| SENDER_SILENCE_MS (SS) | 90000 | FLOOR_POLL_EVERY | 4 |
| FLOOR_DEEP_DB | 3.0 | FLOOR_POLL_EVERY_DEEP | 12 |
| FLOOR_SILENT_MAX | 6 | FLOOR_LATE_MS | 9000 |
| PATTERN_AIR_MS | 640 | PATTERN_SENSE_EXTRA_MS | 2000 |
| FLOOR_ANSWER_MS | 4000 | FLOOR_SENSE_MS | 3000 |
| FLOOR_DELAY_MARGIN_MS | 2000 | HANDOVER_SOON_MS | 5000 |
| BLOCK_MIN_K / BLOCK_AIR_MS | 8 / 60000 (C:419-422) | CTL_FLOOR_MARK | 0x07 (C:184) |
| CTL_DEAF_ON_DB | -7.5 (C:185) | CTL_DEAF_OFF_DB | -6.0 (C:186) |
| ARQ_SNR_MIN_DATAC15_DB | -7.0 (P:369) | ARQ_SNR_HYST_DB | 5.0 (P:368) |
| ARQ_CAR_PEER_LOST_MS | 240000 (F:1391) | DISCONNECT drain default | 45 s (P:476) |

Link-adaptation constants (C:700-705, 796, 842-847): PROBE_UP_DELIVERY 0.5,
PROBE_EVERY 8, DEAD_PROBE_MS 60000, DEAD_PROBE_MAX_MS 480000, LV_DECAY 0.8,
DEAD_RUN 4, SNR_GATE_DB 3.0, ROUND_OVERHEAD_MS = 4400+G+IG+H+T = 6310,
FLOOR_OVERHEAD_MS = 640+G+IG+H+T = 2550.

Derived control airtimes:
- `ctl_on_floor(c) = io.pattern && peer_ctl_deaf` — **my** control frames go on MFSK (C:187).
- `peer_ctl_on_floor(c) = io.pattern && ctl_deaf` — the **peer's** control comes to me on MFSK (C:188).
- `peer_ctl_air(c) = peer_ctl_on_floor ? 13500 : 3740` (C:189-192).
- `peer_floor_wait_max(c)` (C:665-670) with `ctl = ctl_on_floor ? 13500 : 3740`:
  `G+H+ctl+T+WM + S+FLOOR_SENSE+H+ctl+T+FLOOR_ANSWER` = **18200 ms** (DATAC16) / **37720 ms** (MFSK).

---

## 2. Roles and per-station state (`car_t`, H:111-189)

Each station runs one `car_t`. Per direction, the **receiver drives** (polls) and
the **sender** answers. `sending == true` means "I hold the turn (I am the
sender of my direction)"; `sending == false && !idle` means "I am driving the
peer". Both ends start from `car_init` (C:1553-1561: everything 0/false except
listed).

### 2.1 Global / medium

| Field | Meaning | Init |
|---|---|---|
| `io` | callbacks (H:63-88) | copied |
| `sending` | I hold the turn | false; caller → true at start (C:1570) |
| `idle` | nothing in flight either way | false |
| `rx_level` | rung the payload decoder is bound to (mirror of last `bind_rx`) | 0 (but runtime binding set by ACCEPT path, see 5.12) |
| `snr_level` | start rung for the peer derived from SNR measured here (connect SNR) | `rx_level` arg |
| `snr_ema`, `snr_valid` | the rung estimate: EMA (0.7/0.3) of decoder SNR over decoded frames from the peer, with the two-reading snap at `SNR_GATE_DB` (`car_on_frame`). **[#545]** The data frames' readings are preferred: a control-mode (DATAC16) reading does not move it while a data frame of the peer's came within `CTL_READING_DATA_MS` (120 s), since on a selective channel the narrow control frame reads low (on NW8L's IONOS MPD ~10 dB under the wide modes at 25-35 dB, #501). The first data frame after 120 s without one sets it to its own reading when that is more than `SNR_GATE_DB / 2` above (`peer_data_heard`): until then it held control readings, the connect hint included. After `S_FALLBACK_MS` with nothing of the peer's decoded the estimate is stale: the first reading counts whatever its mode, and a lower one is taken as it is | 0 / false; seeded from the connect (`car_seed_snr`) |
| `snr_last`, `snr_ms` | the latest reading that moved `snr_ema`, and when (the snap uses `snr_last`; `peer_hears_me_db` needs `snr_ms` newer than the peer's report) | — |
| `peer_data_ms` | when a data frame of the peer's last came: both ends (`m_on_data`, `s_on_data`) **[#545: S too]**; read by the estimate above and by M's `offer_both` (`OFFER_RECENT_MS`) | 0 |
| `peer_snr_db`, `peer_snr_mine` | the peer's last report of how it hears me, and my `snr_ema` when it came; `peer_hears_me_db` = report + how far my estimate has moved since. **[#545]** The step in `peer_data_heard` corrects the estimate, not the channel, so it moves `peer_snr_mine` with it; otherwise it read as the channel risen both ways (sim, `stepa:0:-9:20:12`, control mode 8 dB low: polls put back on a DATAC16 the peer could not decode) | NAN; the connect's (`car_seed_snr`) |
| `deadline[4]` | CAR_T_POLL, CAR_T_SEND, CAR_T_WAIT, CAR_T_SENSE; 0 = disarmed (H:92) | all 0 |
| `last_carrier_ms` | last time the peer was decoded, a pattern heard, or `peer_keyed()` returned true (C:363-368, C:1606, C:1683) | 0 |
| `tx_busy` | my keydown/pattern is on the air | false |
| `after_tx` | AFTER_NONE/POLL/ROUND/PATTERN: what `car_on_tx_done` arms (C:127) | NONE |
| `txbuf[17]` | frames of the current keydown | — |

### 2.2 Control-deafness (floor control plane)

| Field | Meaning | Init |
|---|---|---|
| `ctl_deaf` | I hear the peer below the control mode (hysteresis: on if the estimate `< -7.5`, off if `>= -6.0`, C:1610-1614; **[#545]** the estimate as this reading would have moved it, control readings included, even where they leave `snr_ema` alone: the test asks whether the control mode gets through; an MFSK frame's own reading, when lower than `snr_ema`, decides going deaf alone, #431); reported in every frame I send. `CAR_DEAF_HARD`: deaf at connect though the SNR says the control mode works (the CALL or ACCEPT came only on MFSK); no MFSK or PSK3 reading clears it (PSK3, differential, gets through a Doppler spread DATAC16 does not, #628 review), only a decoded OFDM frame or the peer reporting it hears me; while HARD a poll may name the ladder's rung for one frame (`deaf_rung`), else the floor. `CAR_DEAF_LOSS`: the caller still hears the callee (within `SILENT_MS`) but its answers are missing. With patterns and a valid reading, set at `reqs >= 2` (including the ask about to be sent) below -3 dB (`CTL_LOSS_OFF_DB`). **[#863]** At BW500 only, also set at -3 dB or above: PSKC is too wide, so a good data reading cannot rule out DATAC16 loss. If DATAC16 control itself was decoded within `S_FALLBACK_MS`, require `reqs >= 5` at those readings. `datac16_ms` starts at zero; a poll carried in a data frame or on the floor does not refresh it. Outside BW500, at -3.0 to below +3.0 dB, probe the return on ask 3 only if the last keydown was a REQ and the peer has not reported deafness. After hearing payload, do not probe while the peer is still streaming on the floor. Before any reply since ACCEPT, probe only if one above-floor frame has covered the only open block, the block used fewer pieces than its full size on that rung, and no bytes remain in the compression buffer. A later write does not cancel the probe. After the entire reply slot, if still unanswered, clear just that probe's LOSS on the next ask unless a new reading or fallback has taken over. The separate floor-silence rule also sets LOSS after two unanswered floor rounds. Ends after `LOSS_HOLD_MS` (60 s, `CAR_T_F` on the caller, `ctl_loss_expired`), back to what `snr_ema` says, or **outside BW500** sooner on a reading whose estimate (control readings included) is `>= -3.0`. TLA+ `specs/ctldeaf/CtlDeaf.tla` (ask path; `LossEnds`, `LossNeedsAsks`, `NarrowRecovers`, `OpeningRecovers`, `OneSlot`, `OtherHolds`, `NarrowHolds`, `HardNeedsOfdm`); `deaf_rung` as for HARD | seeded at connect (C:1594-1600; HARD in `car_seed_snr`) |
| `peer_ctl_deaf` | the peer reports it hears me below the control mode; overwritten by the bit in every decoded frame (C:1583-1590, 1617, 1621, 1625). `CAR_DEAF_MFSK_TX` (in either field): that end transmits only MFSK (`arq:mfsk_tx_only`, the connect's TXMFSK bit); nothing clears it, so that direction's rounds and control stay on the floor for the session | seeded at connect |

### 2.3 Sender side

| Field | Meaning | Init |
|---|---|---|
| `sb[8]`, `nsb` | open (unretired) blocks, oldest first; `car_sblock_t` (H:94-101): `id` (uint8), `K` (data pieces), `len` (bytes), `next` (next piece index to send, wraps mod 256), `need` (pieces receiver still needs, last report), `resend` (data piece the receiver's stream waits on, -1), `sent` (distinct pieces sent, capped at 256), `round_sent` (fresh pieces in my last round), `data[96][24]` (rows of the session's piece size) | 0 |
| `next_blk_id` | uint8 id of the next block to open | 0 |
| `tx_level`, `tx_n` | rung / frame count the last poll directed (-1: never polled) | -1, 0 → set by start (C:1572) |
| `tx_poll_id` | 4-bit poll id my frames answer | 0 → 1 at start |
| `tx_loss` | receiver's reported loss (loss16/15) for the repair margin | 0.1 |
| `handover_unconfirmed` | my handover (or first) round is out, no poll/pattern yet | false |
| `floor_waiting` | a floor round of mine is out: pattern/poll/silence may come | false |
| `pat_waiting` | a round above the floor is out: an ACK pattern may come | false |
| `floor_silent` | floor rounds in a row with no answer | 0 |
| `floor_blk` | id of the block my last floor round carried | 0 |
| `floor_tx_end`, `floor_delay_ms` | end of my last floor round; learned answer delay (EMA 3/4) | 0 |
| `peer_snr_level` | start rung the peer measured for me (from every frame's snr_level field) | tx_level arg, or rx_level if -1 |
| `peer_has_data` | the peer's last poll/handover had has_data | false |
| `send_start_ms` | when my current sending turn began | 0 |
| `floor_yielded` | I held (did not continue) because the peer's handover is due | false |
| `floor_pats_heard` | patterns heard since the peer's last poll | 0 |
| `heard_poll_id` | id of the last poll I heard (echoed in my handovers) | 0 |

### 2.4 Receiver / driver side

| Field | Meaning | Init |
|---|---|---|
| `rb[8]`, `rbase` | receive window: slot `id % 8`, ids `rbase..rbase+7`; `car_rblock_t` (H:103-109): `known`, `done`, `K`, `len`, `have`, `delivered` (bytes already handed up), `got[256]`, `piece[256][24]` | 0 |
| `poll_id` | 4-bit id of my current poll (the round I expect) | 0 → 1 (callee) |
| `my_poll_id` | id of the last poll I actually sent with n>0 | 0 |
| `poll_level`, `poll_n` | rung/size I asked for (what I expect) | — |
| `drove_peer` | `poll_level` is a rung I have polled the peer on (never reset) | false |
| `round_seen`, `round_frames` | frames of the expected round decoded / announced total | 0 |
| `round_heard` | anything of the round heard (frame, status, or carrier during sense) | false |
| `status_seen` | STATUS answering my current poll id | false |
| `silent_polls` | bit 0 (`ASKED`): this round's poll was asked again, cleared at each round start; above it, +2 per scored round in a row with nothing of the peer heard (the `dark` run, capped at 4), cleared when anything of the peer is heard (frame, control, pattern) | 0 |
| `peer_unopened` | the peer has data not yet cut into blocks | false |
| `peer_hi`, `peer_hi_known` | highest block id the peer has opened (resolved) | — |
| `drive_start` | when I started driving this turn | — |
| `done_in_round` | blocks decoded since the last poll/pattern | 0 |
| `rx_break` | a segment of a delivered/done block arrived, or a block completed, since my last poll/pattern | false |
| `loss_est` | EMA (0.5) of round loss | 0.1 |
| `polls` | counter of measured rounds | 0 |
| `floor_patterns` | patterns sent since my last poll | 0 |
| `polled_since_handover`, `polls_unheard` | a poll of mine is out since the peer's last handover; handovers in a row that did not echo my poll id | false, 0 |
| `pattern_for_lost_polls` | my last above-floor pattern stood in for unheard polls | false |
| `floor_streaming` | a floor round came since my last poll | false |
| `probe_off_floor`, `probe_lv`, `probe_n`, `probe_after_ms` | my last poll asked a floor-streaming sender for a higher rung | false |
| `floor_fallback` | that probe went unanswered: I listen at the floor | false |
| `floor_hold`, `floor_round_end` | empty floor window: waiting out the sender's own continuation | false, 0 |
| `peer_round_end`, `peer_round_lv`, `peer_round_n` | the peer's last round heard above the floor (for its 90 s repeat) | 0 |

### 2.5 Link adaptation (receiver measures the peer's direction)

Per rung `lv`: `rung[lv].sent`, `rung[lv].lost` (decayed frame counts), `rung[lv].rounds`,
`rung[lv].dead_run`, `rung[lv].probe_fails`, `rung[lv].round_at` (value of `polls` when last
measured), `rung[lv].probe_at` (ms), `rung[lv].backoff_ms` (H:145-149). All 0 at init.
The dark run (scored rounds in a row with nothing of the peer heard, the "one loss, not the
round's" case) is kept in `silent_polls` above bit 0, not in a field of its own (§2.4).

---

## 3. Messages (wire formats)

All carousel frames ride the session-seeded CRC (A3). The modem appends CRC16
(2 bytes) to the mode's payload; the carousel sees exactly `payload` bytes
(M:1181-1194, M:2036-2037).

### 3.1 DATA (payload mode `LADDER[lv]`, length = full payload of that mode)

Encoder: `build_round` (C:479-586), `put_seg_hdr` (C:324-330). Decoder: `decode_data` (C:293-322).

| Byte/bits | Field | Semantics |
|---|---|---|
| b0[7:4] | `left` | frames after this one in the round (`nf-1-i`, C:581) |
| b0[3] | `unopened` | sender has app bytes not yet cut into blocks (C:407-410) |
| b0[2:0] | `snr_level` | start rung the sender's SNR gives the receiver's direction; value 7 → frame rejected (C:303) |
| b1[7:4] | `poll_id` | id of the poll this round answers (`tx_poll_id`, C:582) |
| b1[3:0] | `hi` | `(next_blk_id-1) mod 16` (C:582) |
| then ≤ 8 segments, each 4-byte header + pieces | | stop at count 0, at < 4 bytes left, or after 8 segments (C:306-320) |
| the room after the segments | | a zero segment header (count 0, where 4 bytes are left), then bytes that look random: a fixed hash of each byte's place in the frame (`fill_room`). Zeros there put one symbol on every carrier: a mostly empty OFDM frame clipped into peaks, sent less power at the same peak and read ~3 dB low (bench: lone DATAC17W 11.9 against 15.0 dB). The receiver reads nothing past the zero header, so older peers parse it as before. |
| block bytes | | **[since 2c07bf4]** a block is the application's bytes followed by a 4-byte check, `len = app_len + 4`; K, pad and the pieces cover both. Check = CRC-32 (IEEE, reflected, init and final XOR 0xFFFFFFFF) over `seed` (4 bytes LE) ‖ `id` (the block's 8-bit id) ‖ `K` ‖ the application's bytes, stored LE. The receiver delivers only `app_len` bytes. |
| hdr[31:28] | block id mod 16 | |
| hdr[27:21] | K-1 | K ≤ 96 enforced on RX (C:316) |
| hdr[20:15] | count | pieces following (1..63); 0 terminates |
| hdr[14:7] | first | index of first piece; piece p has index `(first+p) mod 256` |
| hdr[6:2] | pad | `K*24 - len` (< 24 enforced, C:316) |
| hdr[1] | 0 | |
| hdr[0] | ctl_deaf | **first segment only** (byte 5 of the frame) = sender's `ctl_deaf` (C:583, C:304) |

Invariant: every DATA frame has ≥ 1 segment (C:550-574 always writes one; the
"top-up" break at C:556 requires `nseg > 0`). A frame failing a bounds check is
dropped whole (C:316).

Sent by: the sender (rounds), and by the receiver taking the turn (handover
round, after its HANDOVER frame in the same keydown).

### 3.2 Control: POLL / HANDOVER / STATUS (14 bytes)

Encoder `encode_ctl` (C:225-241); decoder `decode_ctl` (C:262-291).

| Byte | Bits | Field |
|---|---|---|
| b0 | [7:6] type (0 POLL, 1 HANDOVER, 2 STATUS, 3 M_END: a POLL whose sender's application has hung up -- the callee's, while its DISCONNECT waits for its own data to drain; see E10), [5] has_data, [4:1] poll_id, [0] ctl_deaf |
| b1 | [7:5] level, [4:1] n (frames asked for), [0] 0 |
| b2 | [7:4] loss16 = round(loss_est*15), [3:0] base = rbase mod 16 |
| b3..b9 | 8 × 7-bit `need[o]` for blocks base+o, first block in the high bits; 127 = not seen (FB_UNSEEN) |
| b10 | gap = first missing **data** piece of the base block; 255 = none |
| b11 | [7:5] snr_level, [4:2] h_level, [1:0] 0 |
| b12 | [7:4] h_n, [3:0] h_id |
| b13 | [7:4] hi, [3] unopened, [2] short_rung, [1:0] backlog (0 none, 1 ≤ 90 B, 2 ≤ 460 B, 3 more) |

Reject if `level` or `h_level` is above the session's top rung (`ladder_top`: 7, or 6 on BW500). Both fields are 3 bits and rung 7 now uses their last value: a rung above it needs a wire change. Reserved bits are not checked.

Field use per type:

| Field | POLL (receiver → sender) | HANDOVER (receiver taking the turn) | STATUS (sender, polled, nothing to send) |
|---|---|---|---|
| poll_id | new id (or same id on a repeat) (C:1131-1132) | `heard_poll_id`: last poll **I heard** from the peer (C:1113) | the poll it answers (C:680) |
| level, n | rung and frame count asked; n=0 = "ack only, done", where `level` > 0 with `short_rung` names the rung I listen on next (`s_idle_rung`), or else the one I listen on now: every ack to a peer that speaks the hint names one (`specs/rungs`) | 0 (unset) | 0 |
| base, need[], gap, loss16 | my receive window (`fill_poll`, C:1042-1062) | same | 0 (unset) |
| has_data | I have data to send (C:1059) | same (true) | 0 |
| snr_level | my `snr_level` | same | sender's `snr_level` |
| ctl_deaf | my `ctl_deaf` | same | same |
| h_level, h_n, h_id | 0 | rung, frames and poll id of my round that follows in this keydown (C:1108) | 0 |
| hi, unopened | 0 | my `next_blk_id-1`, `unopened()` (C:1109-1110) | `next_blk_id-1`, 0 (C:681) |
| short_rung, backlog | `stamp_hint`: 1 and `my_backlog()`, or 0 and 0 with `MERCURY_SHORT_RUNG=0` | same | same |

**Backlog hint [since #386].** A station that sets `short_rung` sizes a poll
for a small backlog on the rung at or below the chosen one whose round
carrying it is shortest (`short_rung()`), never the floor; so is the
caller's idle poll, for a reply the size of the callee's last message.  A
rung an ack names becomes the callee's `s_prev_lv`, where its fallback
(`CAR_T_W`) returns, as the caller's (`ok_lv`) does -- except from the floor
when the callee fell back there on its silence or asked for it (the silence
row in the rules table). Bits 0-2 are zero
from 1.9.19 and older, which never read them: such a peer is never asked for
anything new, and a peer that sends zeros gets the old behaviour.

Carrier: `put_ctl` (C:245-260): if `ctl_on_floor(c)` (pattern-capable and the
peer reported `ctl_deaf`), the frame goes on **MFSK**, full 98-byte payload:
`b0 = CTL_FLOOR_MARK (0x07)`, `b1..b14 = encode_ctl`, rest 0. Otherwise DATAC16, 14 bytes.
The caller sends that frame on the callee's rung instead, padded to its payload, while the
callee's last answer put its decoder there (the caller's `s_prev_lv`, `my_ctl_mode`).

RX demux (`car_on_frame`, C:1602-1626):
1. Always: `last_carrier_ms = now`; if `snr_db != 0` update `snr_ema`, `snr_valid`, `ctl_deaf` (C:1606-1615). **[#545]** A control-mode reading with a data frame of the peer's within 120 s updates `ctl_deaf` only, not `snr_ema`; after `S_FALLBACK_MS` of silence the reading counts whatever its mode, a lower one taken as it is (§2.1).
2. From the control decoder → `decode_ctl` → `note_peer_ctl_deaf(m.ctl_deaf)`; `on_ctl` (C:1616-1619).
3. Else if `len ≥ 15 && bytes[0] == 0x07` → control on the floor, same as 2 (C:1620-1623). (0x07 is unambiguous: a DATA b0's low three bits are its slot, at most `K_FLOOR` = 2.)
4. Else `lv = level_of_mode(mode)`; if `lv ≥ 0` and `decode_data` ok → `note_peer_ctl_deaf`; `on_data(lv)` (C:1624-1625).

### 3.3 Patterns (no frame)

`io.pattern(kind)` → `ARQ_ACTION_TX_PATTERN` (F:1413-1418, A:232-241).
`CAR_PATTERN_ACK = 0`, `CAR_PATTERN_BREAK = 1` (H:90). RX: `arq_post_pattern_ack(is_break)` →
`ARQ_EV_RX_PATTERN` with `HAS_DATA` flag = BREAK (A:1148-1154) → `car_on_pattern` (F:2315-2319).

| Pattern | Sent by | Meaning |
|---|---|---|
| ACK (floor) | receiver, `poll_level == 0` | "keep going" (silence means the same at the floor, H:19-23) |
| BREAK (floor) | receiver | "the block your round carried is delivered" (`rx_break`). **[since 2c07bf4]** Advisory: the sender stops sending that block but holds it until a POLL retires it; a finished direction is acknowledged by an ack-only POLL at the floor too (T11). |
| ACK (above floor) | receiver, round came whole | "everything you sent of each block is in; the same again" (C:1347-1352, C:1689-1693) |
| BREAK (above floor) | receiver, round lost frames | **[carousel-nvis]** "the round lost no more than my last poll said (`loss16`); the same again". The sender goes on as after an ACK, and the next poll names the pieces still missing (before, it credited each block with what it sent less that loss, and repeated pieces that were in). Like the ACK it retires nothing: a wrong guess costs pieces until the next poll, never data. A round that lost more is polled. |

### 3.4 Connect frames (generic FSM, carousel-relevant fields only)

**[2.0]** Their own packet type, CALL2 (see §18; 1.9.x carried a 2-bit
version, 3 its last value: §16, §17); the byte layout is in
docs/CAROUSEL-ARQ.md, "Wire formats".

- Both frames: packet type CALL2, framer extension = bandwidth token (2
  bits), 2.x minor revision (2 bits; 1.9.20 sent 0 in 3), "the sender
  transmits only MFSK" (1 bit, minor 1). A frame of another type is dropped
  (`arq_protocol_connect_version_ok`); a 1.9.x CALL addressed to this
  station is logged, not answered. 1.9.x therefore does not connect to
  this one.  **[1.9.25]** Minor 2: a CALL or ACCEPT of minor 0 or 1
  (1.9.20-1.9.24) is logged and ignored too (`arq_protocol_connect_compatible`),
  since minor 2 maps the ladder's levels to other modes (§ the per-bandwidth
  ladders); specs/connect `SameLadder`.  Minor 3 (PSK3 at rung 2, the short
  control frame): a CALL or ACCEPT of minor 0-2 is ignored the same way;
  3 is the last value the two bits hold.  **[2.0]** The minor wraps to 0 and
  a station takes the minors from its lowest to its own counted round the
  wrap: minor 0 only, so 1.9.21-1.9.27 are refused both ways; 1.9.20, also
  minor 0, is the accepted exception (docs/CAROUSEL-ARQ.md, "Wire formats";
  specs/connect `ConnectHandshake_old20`, `Mut_nowindow`).
- CALL: session id, CRC16 of the called callsign, the caller's callsign
  (arithmetic-coded).  Byte 13 carries offers when the callsign's code ends
  before it: bit 0 payload compression, **[fsk-ladder]** bit 2
  (`ARQ_CALL_FSK_OFFER`) the FSK ladder (§24).
- ACCEPT (callee → caller) **is the first POLL**: session id, CRC16 of the
  caller, CRC16 of the called callsign, the callee's 16-bit session nonce,
  the caller's start rung (3 bits), **whether the callee hears the caller
  below the control mode** (1 bit; the rung is then the floor) and the SNR
  it read the CALL at (dB); byte 8's bits 4, 5 and **[fsk-ladder]** 6
  (`ARQ_ACCEPT_FSK_BIT`) answer the CALL's offers (encryption, compression,
  the FSK ladder), each only to a CALL that offered. Reserved bits must be zero. The caller takes it only if session id, its own CRC and the called
  CRC all match. Plain CRC.
- DISCONNECT: plain CRC, session-id bound (7 bits, F:3929-3937); on MFSK to a peer the carousel last saw as control-deaf (`session_ctl_mode`, F:963-969). Bytes 8 through 13 of DISCONNECT (zero-based, immediately after the 8-byte header) are reserved: send zero, ignore on receipt. They do not acknowledge data.

---

## 4. Timers

Timer service: `car_on_time` fires, repeatedly, the armed timer with the
smallest deadline ≤ now (ties: lowest index POLL < SEND < WAIT < SENSE), clearing
it first (C:1740-1749). The FSM deadline is `min(car_next_deadline, car_lost_at, disconnect_deadline if pending)` (F:4010-4021; `car_lost_at` in E2).

`arm_poll(x)` ≡ `T_POLL := x + G` (C:1064).

### 4.1 CAR_T_POLL (receiver/driver: "the round is over or never came")

| Armed at | Value | Cite |
|---|---|---|
| `start_driving(…, lv, n, round_start, now)` | `round_start + H + round_air(lv,n) + T + WM + G` | C:1085 |
| `on_data` (each frame of the round) | `now + left*(A(lv)+gap(lv)) + T + G` | C:1461 |
| `on_ctl` STATUS (not sending) | `now + G` | C:1473 |
| `on_sense_timer`, carrier dropped after being seen | `now + G` | C:1399 |
| `car_on_tx_done` AFTER_POLL / AFTER_PATTERN | `floor_round_end + WM + (floor ? 9000 : 0) + G`, where `start = now - T + IG`, `floor_round_end = start + H + round_air(poll_level, poll_n) + T` | C:1657-1677 |
| `clear_of_peer_nudge` | `end + G` (end of the peer's predicted 90 s repeat) | C:1203 |
| floor fallback | `max(now + 13500 + 200, probe_after_ms + peer_floor_wait_max + H) + 3000` | C:1233-1241 |
| floor hold | `floor_round_end + peer_floor_wait_max + 3000` | C:1257-1260 |
| `defer_if_busy` | `now + 250` (busy) or `last_carrier_ms + 700` | C:372-380 |

Disarmed by: `send_handover` (C:1117), `send_poll_as` (C:1149), `send_pattern` (C:1176), `on_ctl` POLL (C:1494), `take_turn_if_idle` (C:1637).
Firing → `on_poll_timer` (5.6).

### 4.2 CAR_T_SEND (sender: key the round)

| Armed at | Value | Cite |
|---|---|---|
| `car_start_sender` (caller, on carousel ACCEPT) | **[mercuryv2]** `CAR_T_M := now + CC` (sample before first decision, S5) | C:1574 superseded by `car_start_sender` |
| `on_ctl` POLL with n>0 | `now + IG (900)` | C:1521 |
| `on_ctl` POLL with n=0 and own data | `now + 900` (with `tx_n = 1`) | C:1506-1507 |
| `car_on_pattern` accepted (floor or above) | `now + 900` | C:1703, C:1727 |
| `defer_if_busy` | as 4.1 | C:1757 |

Disarmed by `start_driving` (C:1084), `take_turn_if_idle` (C:1637).
Firing (C:1756-1760): if `defer_if_busy` → return; else `sending = true; send_round()`.

### 4.3 CAR_T_WAIT (sender: no poll came)

Armed by `arm_sender_wait(tx_end)` on every AFTER_ROUND `tx_done` (C:1651-1652), C:592-659:

```
answer = tx_end + G + H + peer_ctl_air + T + WM                         (5750 / 15510)
if peer_ctl_on_floor: bind_rx(0)                                         (C:596)
if drove_peer && poll_level == 0 && io.pattern:
    answer += S + FLOOR_SENSE + H + peer_ctl_air + T                     (C:605-606)
floor_waiting = (tx_level == 0 && io.pattern)                            (C:610)
pat_waiting   = (tx_level >  0 && io.pattern)                            (C:613)
if floor_waiting:
    ctl_answer = answer; answer += FLOOR_ANSWER (4000); floor_tx_end = tx_end
    if floor_delay_ms && tx_end + floor_delay_ms + 2000 < answer:
        answer = tx_end + floor_delay_ms + 2000                          (C:624-625)
    ctl_audible = snr_valid && snr_ema >= -7
    if ctl_audible && answer < ctl_answer: answer = ctl_answer           (C:631-632)
    if !ctl_audible && peer_ctl_on_floor && !peer_has_data
       && floor_pats_heard >= 4 && answer < ctl_answer: answer = ctl_answer   (C:643-645)
    if peer_has_data && tx_end + 5000 >= send_start_ms + 30000:
       answer = max(answer, tx_end + G + H + peer_ctl_air + T + 4000)    (C:652-655)
T_WAIT := (handover_unconfirmed || floor_waiting) ? answer : tx_end + 90000   (C:657-658)
```

Also armed: `take_turn_if_idle` → `now` (C:1638); yield → `now + 90000` (C:1782); floor silent max → `now + 90000` (C:1788); `defer_if_busy`.
Disarmed by: `start_driving` (C:1084), `on_ctl` POLL (C:1494), `car_on_pattern` accepted (C:1696, C:1714).
Firing → rule W (5.8).

### 4.4 CAR_T_SENSE (receiver: follow the answering carrier)

| Armed at | Value | Cite |
|---|---|---|
| `tx_done` AFTER_POLL | `start + S + (floor ? 3000 : 0)`, `start = now - T + IG` (i.e. tx_end + 2100 [+3000]) | C:1669-1675 |
| `tx_done` AFTER_PATTERN, above floor and `!pattern_for_lost_polls` | `start + S + 2000` (tx_end + 4100) | C:1657-1663 |
| `on_sense_timer` while peer keyed | `now + 250` | C:1396 |

Disarmed by `start_driving`, `send_handover`, `send_poll_as`, `send_pattern`, `on_ctl` POLL, `take_turn_if_idle`, floor fallback (C:1240).
Firing → `on_sense_timer` (5.7). It never keys; it can only pull T_POLL forward.

---

## 5. Transitions

Each rule: **guard → actions**. "Bind(lv)" = `bind_rx(lv)`: `rx_level = lv` and
the runtime rebinds the payload decoder to `LADDER[lv]` (C:389-393, F:1411).

### 5.1 Helper procedures

**P1 `has_data`** = `nsb > 0 || tx_pending() > 0` (C:402-405). **`unopened`** = `tx_pending() > 0` (C:407-410).

**P2 `open_block(max_k)`** (C:430-445): read ≤ `max_k*24` bytes from the app; if 0 → nothing. Else
`sb[nsb++] = {id = next_blk_id++, len, K = ceil(len/24), next 0, need K, resend -1, sent 0, data zero-padded}`.

**P3 `apply_need(m)`** (retire, C:457-475): for each open block b, `off = (b.id - m.base) & 15`;
`need = off ≥ 8 ? 0 : m.need[off] == UNSEEN ? b.K : m.need[off]`. need 0 → **retire** (drop, add len to
`retired`). Else `b.need = need`; `b.resend = (off == 0 && 0 ≤ m.gap < b.K) ? m.gap : -1`. Compact.
If `retired > 0` → `io.tx_confirmed(retired)` (F:1450-1456 updates BUFFER).

**P4 `build_round(lv, n, poll_id)`** (C:479-586), returns frame count nf (0 = nothing):
1. `margin = tx_loss*1.3 + 0.05`; `floor = (lv == 0 && io.pattern)`.
2. `queued = Σ ceil(need_b*(1+margin))`. While `queued < n*ppf(lv) && nsb < 8 && unopened && !(floor && nsb > 0) && (nsb == 0 || (uint8)(next_blk_id - sb[0].id) < 8)`: `open_block(block_k_for(lv))`, add its want (C:498-503).
3. If `nsb == 0 || n < 1` → return 0.
4. `round_sent = 0` for all; if floor: **only sb[0] is used** (`nsb` temporarily 1) and `floor_blk = sb[0].id` (C:507).
5. `want[b] = ceil(need_b*(1+margin))`; `frames = clamp(ceil(Σwant/ppf), 1, n)`.
6. Per frame: (a) in **frame 0 only**, the first block with `resend ≥ 0` gets a segment of `min(2, K-resend)` data pieces starting at `resend`, then `resend = -1` (these do **not** advance `next`, `sent`, `round_sent`) (C:535-547). (b) Fill oldest-block-first: each segment takes pieces `next, next+1, …` (`next = (next+1) mod 256`, `sent = min(sent+1, 256)`, `round_sent++`), up to its want; once every want is met the frame is topped up with further pieces of `sb[0]` (stop if the last segment already was sb[0]) (C:550-574). Max 8 segments, ≤ 63 pieces per segment.
7. Stop when all wants are met or `frames` frames built. Restore `nsb`. Write headers (b0, b1, ctl_deaf bit) (C:579-584).

**P5 `deliver_in_order`** (C:1009-1034): loop at `r = rb[rbase % 8]`: if `!known` stop. `upto = done ? len : min(j*24, len)` with j = length of the contiguous run `got[0..j-1]`. Deliver bytes `[delivered, upto)` from `piece[]` (data pieces are systematic); `delivered = upto`. If `!done` stop; else clear the slot, `rbase++`, continue.

**P6 `take_pieces(m)`** (C:1402-1428): per segment: `off = (blk - rbase) & 15`; `off ≥ 8` → `rx_break = true`, skip ("delivered already"). Slot `r = rb[(rbase+off) % 8]`; if `!known` → `known, K = seg.K, len = K*24 - pad` (**first segment wins**; **[since 2c07bf4]** a later segment that disagrees fails the session). If `done` → `rx_break = true`, skip. Each piece `i = (first+p) mod 256`: if `!got[i] && have < K` → store, `have++`. If `have ≥ K` → `decode_block` (RS decode, then `done = true`, `done_in_round++` **regardless of decode result**, C:986-1000; **[since 2c07bf4]** a decode failure or a failed block check fails the session, and nothing more is delivered), `rx_break = true`. After all segments: `peer_unopened = m.unopened; peer_hi = resolve16(rbase, m.hi); peer_hi_known = true; peer_snr_level = m.snr_level`.

**P7 `resolve16(base, v4)`** = `base + d`, `d = (v4 - base) & 15`, `d ≥ 8 → d -= 16` (C:333-338): nearest id in `[base-8, base+7]`.

**P8 `peer_outstanding`** = `!peer_hi_known ? -1 : max(0, (int8)(peer_hi - rbase) + 1)` (C:940-945).
**`peer_direction_done`** = `status_seen || (!peer_unopened && peer_outstanding == 0)` (C:1037-1040).

**P9 `defer_if_busy(t)`** (LBT, C:372-380): if `tx_busy || peer_keyed()` → `t := now + 250`, true. Else if `last_carrier_ms && now < last_carrier_ms + 700` → `t := last_carrier_ms + 700`, true. Else false.

**P10 `start_driving(pid, lv, n, round_start, now)`** (C:1066-1086): `sending = idle = handover_unconfirmed = false`; `poll_id = pid; poll_level = lv; poll_n = n; drove_peer = true`; Bind(lv); `round_seen = 0; round_frames = n; status_seen = false; round_heard = true; done_in_round = 0; drive_start = now; rx_break = false; floor_patterns = 0; floor_streaming = probe_off_floor = floor_fallback = floor_hold = floor_waiting = pat_waiting = false`; disarm SEND, WAIT, SENSE; `T_POLL := round_start + H + round_air(lv,n) + T + WM + G`.

### 5.2 Session start (connect)

| # | Rule | Cite |
|---|---|---|
| S1 | Callee on CALL (LISTENING): new nonce; `car_rx_level = min(car_start_level(CALL SNR), max_level)`; `car_ctl_deaf = CALL SNR < line or the CALL came on MFSK`, where the line is `ARQ_SNR_CTL_DEAF_ON_DB` (-7.5) for a CALL on the control mode and -7 (`ARQ_SNR_MIN_DATAC15_DB`) on any other mode (`arq_protocol_connect_deaf_db`, #711) (then `car_rx_level = 0`); `car_peer_ctl_deaf = false`; ACCEPT after `G`. **[carousel-only]** A repeat of the same session's CALL (same id and caller, in ACCEPTING, or in LISTENING after the ACCEPT-retry fallback) keeps the nonce, rung and deafness and gets the same ACCEPT: on the CALL's carrier, except that a repeat on the control mode is answered on the floor (the session's floor, when it is the caller's too), unless the last ACCEPT already went there (`accept_carrier`, #420; specs/connect/ConnectCarrier.tla); another station's CALL is ignored while ACCEPTING. **[short connect]** A CALL on a short connect frame is answered once on it, 14 bytes unpadded, and the session's floor is that frame's geometry's, but the 500 Hz MFSK after a 1 kHz short frame whose CALL read `ARQ_SC_DEEP_FLOOR_DB` (-11) or below (`session_floor_mode`: both ends go by the whole-dB reading in the ACCEPT, which a callee with `arq:answer_bw500` off keeps above that); the callee decodes the short frames only with its own `arq:short_connect` on (two more MFSK listeners while LISTENING or ACCEPTING, section 24). | `fsm_listening`, `fsm_accepting` |
| S0 | Caller's CALLs (CALLING): CALLs 1 to `ARQ_CALL_FAST_SLOTS` on the control mode (2; `min(max(2, RETRIES/2), 4)` after a host's `RETRIES`, #442), then the floor and the control mode in turn (`arq_call_carrier`); wider than 500 Hz, the floor and then the 500 Hz MFSK twice (the deep floor). From the first repeat on, or an MFSK CALL, the payload decoder is bound to the MFSK carrier an ACCEPT may come on (`call_answer_carrier`: the 500 Hz MFSK after a CALL there, the floor otherwise), and each CALL is due one call interval of that carrier after the last ended (`call_interval_s`: the floor's after a repeat on the control mode, so that a floor ACCEPT no decoder caught is not keyed over; the 500 Hz MFSK's, 37.5 s, after a CALL there). A session whose ACCEPT went on the 500 Hz MFSK takes it as its floor at both ends (`session_floor_mode`). A CALL that comes due while a decoder is on a frame arriving (`decoder_hears_frame`: the energy busy detector does not count) waits, in 500 ms steps; once it has waited, also until `ARQ_CALL_DECODE_WAIT_MS` (5 s) past that frame's last sync, so an ACCEPT decodes first; at most one floor frame (a 500 Hz one after a CALL there) and that wait (`call_must_wait`, #420). Before that, every CALL, the first included (APP_CONNECT enters CALLING with it due: TIMER_RETRY keys it), waits while the station called is taking another caller (`call_held_for_rival`, #677): until `ARQ_CALL_RIVAL_HOLD_MS` (180 s) after the last proof of it, or `ARQ_CALL_RIVAL_MAX_MS` (600 s) into the call if sooner, plus a spread of 0 to 30 s drawn per call. The proof (`arq_protocol_rival_heard`, from the connect frames not for us) is its own ACCEPT or CALL, or an ACCEPT to it, each renewing the hold, or a third station's CALL to it, from the first of that caller's run; no slot is spent while held. **[short connect]** With `arq:short_connect` one CALL goes on the control mode, whatever `ARQ_CALL_FAST_SLOTS`, and the MFSK CALLs after it go first on the short connect frames (`MERCURY_MODE_MFSK_SC`, 5.85 s; `_N32_SC`, 11.65 s: a CALL's 14 bytes on a rate-1/5 code, the floors' geometries): wider than 500 Hz the 1 kHz short frame, the 500 Hz one, the floor, the 500 Hz MFSK; at 500 Hz, or with `arq:call_mfsk500` off, the short frame of the floor's geometry twice, the floor, the control mode. The payload decoder is bound to a short CALL's carrier, and the next CALL is due its frame and 10.5 s after it ends, as for the floor's (section 24). | `send_call_accept`, `fsm_calling`, `call_held_for_rival` |
| S2 | Callee sending the ACCEPT: ACCEPT level = `car_ctl_deaf ? 7 : car_rx_level`; **seed set now**; payload decoder bound to `LADDER[car_rx_level]`. | F:904-918 |
| S3 | Caller on ACCEPT (CALLING, matching session id and called CRC): `car_peer_ctl_deaf = (level == 7)`; `car_tx_level = min(peer_ctl_deaf ? 0 : level, max_level)`; `car_rx_level = min(car_start_level(ACCEPT SNR), max_level)`; `car_ctl_deaf = ACCEPT SNR < line or the ACCEPT came on MFSK to an MFSK CALL`, the line as in S1: `ARQ_SNR_CTL_DEAF_ON_DB` (-7.5) for an ACCEPT on the control mode, -7 on any other (`arq_protocol_connect_deaf_db`, #711) (then `car_rx_level = 0`; an MFSK ACCEPT to a control-mode CALL is the callee's answer to a repeat, #420, and says only that an ACCEPT there was lost); → CONNECTED; seed set; `car_start(is_caller)`. | F:1745-1760 |
| S4 | `car_start`: `car_init(rx_level, tx_level)` (snr_level = rx_level; peer_snr_level = tx_level ≥ 0 ? tx_level : rx_level; tx_level = -1; loss_est = tx_loss = 0.1); seed ctl_deaf/peer_ctl_deaf; `car_last_rx_ms = now`; caller → S5, callee → S6. | F:1495-1513, C:1553-1561 |
| S5 | **[mercuryv2]** `car_start_sender`: the caller is master. Set `last_carrier_ms = now` even if carrier sense missed the ACCEPT. Start in `PH_IDLE`, `MS_WAIT`, with `CAR_T_M := now + CC`. Sample carrier every CC until G from decode, updating `last_carrier_ms` on busy. Decide at G: data queued during the guard can go in the first round; otherwise ask the callee without the idle backoff. | C:1568-1575 superseded by `car_start_sender`, `m_timer`, `m_decide_idle` |
| S6 | Callee: the **first seeded frame of any kind** (ACCEPTING, or LISTENING after the ACCEPT-retry fallback with seed still set) → `car_connect_callee`: `car_tx_level = -1`, → CONNECTED, `car_start(callee)` = `start_driving(1, snr_level, 1, now, now)` (C:1578-1581), then the frame is processed by `car_on_frame`. | F:1869-1893, F:1899-1902, F:1661-1664 |
| S7 | ACCEPT-retry exhaustion: callee → LISTENING with `accept_fallback`, seed kept, decoder kept, until `ARQ_CAR_PEER_LOST_MS` (240 s) after the last ACCEPT left the air (`last_tx_end_ms`: a connected caller's watchdog counts from it); then seed cleared.  The host's `CANCELPENDING` waits until `ARQ_ACCEPT_FALLBACK_HOLD_MS` (90 s) after that ACCEPT (`teardown = ARQ_TD_HOLDING`, PENDING every 20 s meanwhile, `arrival_hold` silent); a connect, the caller's or the host's DISCONNECT, LISTEN OFF or a host CONNECT end the hold first.  TLA+ `specs/notices` (`Settled`, `LateHeld`; mutants `Mut_early`, `Mut_noguard`, `Mut_silent`). | F:2045-2061, F:1666-1674 |
| S8 | **The linger** (#679).  A callee whose DISCONNECT went unanswered (ABORT's one, or its retries spent; not `arq_td_lost`: the watchdog, a hang-up on a quiet caller), listening: → LISTENING with `teardown = ARQ_TD_LINGER`, the seed kept `ARQ_LINGER_MS` (60 s) from `state_enter_ms`, `tx_retries_left = ARQ_LINGER_REPLIES` (2).  A seeded frame of the caller's is answered with the DISCONNECT again only as the session's S would key: a control frame (not one with a round behind it, nor an M_END ack) or a round's last frame (`left == 0`), decoded within its decode bound, in its response slot (`TG_MS` after its end), and only if the DISCONNECT (`car_keydown_ms`, on the floor when the frame's control-deaf bit says so) fits the slot M keeps (`car_linger_slot`: `s_ctl_for`, or the round a poll asks for).  After an answer, the caller's ACK pattern ends the linger (`arq_fsm_expect_pattern`); so do the last answer's end, the caller's DISCONNECT, the 60 s (not under a DISCONNECT still keyed), and any state change (a CALL, LISTEN OFF, a host CONNECT); the seed then goes.  arq.c holds a scanning host on PENDING throughout (`linger_hold`), carried over from the ABORT's hold with no CANCELPENDING between, one CANCELPENDING at the end (none while a frame is arriving: `arrival_hold` has it).  Never resumes the session (`accept_fallback` is not set).  TLA+ `specs/turns` (`LINGER`; `Mut_lingerdecode`, `Mut_lingerfit`) and `specs/teardown` (`LINGER`, `NoRevive`; `Mut_lingerconnect`). | `end_unanswered`, `linger_heard`, `fsm_listening`; `car_linger_slot`; arq.c `linger_hold` |
| S9 | **The caller's DISCONNECT again.**  A callee back in LISTENING on answering the caller's DISCONNECT waits `ARQ_LINGER_MS` (60 s) for a repeat: the caller did not hear the ACK pattern.  It answers with the same pattern, on the session's seed (computed again: id, nonce, start rung, callsigns), `ARQ_CHANNEL_GUARD_MS` after the decode; the seed is set only from the decode to the pattern's `TX_COMPLETE`, and the 60 s start again.  The host gets no further end of the session; the `PENDING` of the repeat's arrival (`arrival_hold`) ends with its `CANCELPENDING` two seconds after the answer (`specs/notices`, `Mut_keyed`).  The wait is LISTENING's own TIMER_RETRY deadline, so a CALL, a LISTEN OFF or a host CONNECT ends it (and drops the seed of an answer still to go), and no other end of a session begins it.  Never a DISCONNECT frame in answer: its CRC is plain and the id 6 random bits, so two stations whose last sessions had the same id would answer each other for ever.  TLA+ `specs/teardown/RepeatEnd.tla`, `RepeatGuard.tla`. | `await_repeat`, `awaiting_repeat`, `answering_repeat`, `fsm_listening` |

### 5.3 DATA frame received — `on_data(m, lv)` (C:1430-1462)

| # | Guard | Actions |
|---|---|---|
| D0 | `lv != rx_level` | drop (only `last_carrier_ms`, SNR, ctl_deaf already updated by `car_on_frame`). |
| D1 | `sending` | the peer took the turn with a handover I missed: `start_driving(m.poll_id, lv, m.left+1, now - A(lv) - H, now)`. My open blocks stay suspended. |
| D2 | always (after D1) | `idle = false; round_heard = true; silent_polls &= ASKED`; `take_pieces(m)` (P6). |
| D3 | `lv == 0 && poll_level == 0 && io.pattern` (floor_frame) | `floor_streaming = true`. |
| D4 | `m.poll_id == my_poll_id && polled_since_handover` | `polls_unheard = 0`. |
| D5 | `m.poll_id == poll_id || floor_frame` | `round_seen++; round_frames = round_seen + m.left`. (At the floor frames keep the id of the last poll the sender heard, so any floor frame counts.) |
| D6 | always | `deliver_in_order()`. |
| D7 | `lv > 0` | `peer_round_end = now + left*(A+gap); peer_round_lv = lv; peer_round_n = max(round_frames,1)`. |
| D8 | always | `T_POLL := now + left*(A(lv)+gap(lv)) + T + G`. |

### 5.4 Control frame received — `on_ctl(m)` (C:1464-1522)

Always first: `peer_snr_level = m.snr_level` (C:1466) (and `peer_ctl_deaf = m.ctl_deaf`, C:1617/1621).

**STATUS** (C:1467-1475)

| # | Guard | Actions |
|---|---|---|
| ST1 | `sending` | ignore. |
| ST2 | else | if `m.poll_id == poll_id` → `status_seen = true`; `round_heard = true; silent_polls &= ASKED; peer_hi = resolve16(rbase, m.hi); peer_hi_known = true; peer_unopened = false`; `T_POLL := now + G`. |

**HANDOVER** (C:1476-1491) — accepted in **any** state (idle, driving, sending)

| # | Actions |
|---|---|
| HO1 | `handover_unconfirmed = false`. |
| HO2 | `polls_unheard = (polled_since_handover && (m.poll_id & 15) != (my_poll_id & 15)) ? polls_unheard + 1 : 0`; `polled_since_handover = false`. |
| HO3 | `peer_has_data = m.has_data`; `apply_need(m)` (P3: retires **my** blocks per the peer's receive window). |
| HO4 | `peer_unopened = m.unopened; peer_hi = resolve16(rbase, m.hi); peer_hi_known = true`. |
| HO5 | `start_driving(m.h_id, m.h_level, m.h_n, now + CG - H, now)` (the handover round follows after the 300 ms chain gap). |

**POLL** (C:1492-1522) — accepted in any state

| # | Guard | Actions |
|---|---|---|
| PL1 | always | `handover_unconfirmed = false`; disarm POLL, SENSE, WAIT; `floor_waiting = pat_waiting = false; floor_silent = 0`; `apply_need(m)`; `peer_has_data = m.has_data; floor_pats_heard = 0`; if `!sending` → `send_start_ms = now`; `tx_poll_id = m.poll_id; heard_poll_id = m.poll_id & 15; tx_loss = m.loss16/15`. |
| PL2 | `m.n == 0` ("ack only, the peer is done with us") | `sending = false`; if `!has_data` → `idle = true`, stop. Else `tx_n = 1; T_SEND := now + 900` (tx_level unchanged). |
| PL3 | `m.n > 0` | `sending = true; idle = false; tx_level = m.level; tx_n = m.n`; Bind(`peer_ctl_on_floor ? 0 : drove_peer ? poll_level : m.level`) — listen for the peer's possible handover round on the rung **I** last polled it on; `T_SEND := now + 900`. |

### 5.5 Pattern received — `car_on_pattern(kind)` (C:1681-1728)

| # | Guard | Actions |
|---|---|---|
| PA0 | always | `last_carrier_ms = now; floor_yielded = false; floor_pats_heard++` (F:2316 also sets `car_last_rx_ms`). |
| PA1 | `!sending || tx_busy || !(floor_waiting || pat_waiting)` | ignore. |
| PA2 | `pat_waiting` (above floor; kind ignored) | `pat_waiting = false; handover_unconfirmed = false`; disarm WAIT; for each open block `need = max(0, need - round_sent); round_sent = 0` (**no retirement**); if `!has_data` → `sending = false; idle = true`; else `T_SEND := now + 900` (same `tx_level`, `tx_n`). |
| PA3 | `floor_waiting` | `floor_waiting = false; floor_silent = 0`; if `floor_tx_end && now > floor_tx_end`: `d = now - floor_tx_end; floor_delay_ms = floor_delay_ms ? (3*floor_delay_ms + d)/4 : d`; `handover_unconfirmed = false; tx_n = keydown_cap(0) (= 2)`; disarm WAIT. |
| PA4 | PA3 and `kind == BREAK`, for the open block with `id == floor_blk` and `sent ≥ K` | **[since 2c07bf4]** **stop it**: `stopped = true; need = 0; resend = -1`. Nothing is retired: only a POLL/HANDOVER does (P3), which also clears `stopped` on a block it still needs. A floor round carries the oldest block not stopped, or, every one stopped, repair for the oldest; a new block opens at the floor only when no open block is unstopped. |
| PA5 | PA3, then | if `!has_data` → `sending = false; idle = true`; else `T_SEND := now + 900`. |

### 5.6 CAR_T_POLL fires — `on_poll_timer` (C:1209-1371), evaluated in order

| # | Guard | Actions |
|---|---|---|
| T0 | `sending || idle` | return. |
| T1 | `(floor_fallback || floor_hold) && peer_keyed()` | `round_heard = true` (continue). |
| T2 | `defer_if_busy(T_POLL)` | return (re-armed). |
| T3 | `clear_of_peer_nudge()` (C:1189-1205): `!sending && peer_round_lv > 0 && peer_round_end && !(last_carrier_ms > peer_round_end + G)`; `start = peer_round_end + 90000; end = start + H + round_air(peer_round_lv, peer_round_n) + T; mine = now + G + H + ctl + T`; true unless `now ≥ end + G || mine + G ≤ start` | Bind(`peer_round_lv`); `peer_round_end = end`; `T_POLL := end + G`; return. |
| T4 | **floor fallback**: `probe_off_floor && !floor_fallback && !round_seen && !status_seen && !round_heard` | `floor_fallback = true; poll_level = 0; poll_n = 2`; Bind(0); `round_seen = 0; round_frames = 2; round_heard = false; done_in_round = 0`; disarm SENSE; `T_POLL := max(now + 13700, probe_after_ms + peer_floor_wait_max + H) + 3000`; return. |
| T5 | **floor hold**: `poll_level == 0 && io.pattern && !floor_hold && !floor_fallback && !peer_ctl_deaf && !round_seen && !status_seen && !round_heard` and `until = floor_round_end + peer_floor_wait_max + 3000 > now` | `floor_hold = true; T_POLL := until`; return. |
| T6 | always | `floor_hold = false`. |
| T7 | **unscored re-poll**: `!floor_fallback && poll_level > 0 && !round_seen && !status_seen && !round_heard && round_frames > 0 && !(silent_polls & ASKED) && rung[lv].sent[poll_level] ≥ 2 && level_delivery(poll_level) ≥ 0.5` | `silent_polls |= ASKED`; `send_poll_as(poll_level, poll_n, repeat = true)` (same poll id); return. |
| T8 | measure | `probe_failed = floor_fallback && !round_seen && !status_seen && !round_heard`; `probe_off_floor = floor_fallback = false`. If probe_failed: `loss_est = 0.5*loss_est + 0.5`; `measure_level(probe_lv, probe_n, 1.0)`. Else if `!status_seen`: `frames = max(round_frames,1)`; `loss = max(0, 1 - round_seen/frames)`; `loss_est = 0.5*loss_est + 0.5*loss`; `measure_level(poll_level, frames, loss)`. |
| T9 | always | `deliver_in_order()`. |
| T10 | **handover**: `has_data && (done || quantum)` where `done = peer_direction_done`, `held = now - drive_start`, `quantum = (done_in_round > 0 && held ≥ 30000) || held ≥ 45000` | `send_start_ms = now; send_handover()`; return. |
| T11 | **done**: `done` (and no own data) | `idle = true`; `send_poll(0, 0)` (ack-only) -- **[since 2c07bf4]** at the floor too (it was a BREAK, which no longer retires). Return. |
| T12 | choose | `lv = choose_level(now)` (5.10); if `floor && lv > 0 && !(snr_valid && snr_ema ≥ -7)` → `lv = 0`. |
| T13 | | if `round_seen > 0 && poll_level == 0` → `floor_streaming = true`. |
| T14 | **floor pattern**: `floor && lv == 0 && floor_streaming && floor_patterns < floor_poll_every()` (12 if `snr_valid && snr_ema < -10 && !has_data`, else 4; C:1157-1164), **[since 2c07bf4]** and not `window_full` (`peer_hi + 1 - polled_base ≥ 6`, polled_base = the base of my last poll/handover) and not `stuck` (two rounds in a row with no piece of a block I lack: the sender holds only stopped blocks) | `floor_patterns++`; `send_pattern(rx_break ? BREAK : ACK, expect_round = true)`; return. |
| T15 | | `n = poll_size(lv, now)` (5.10). |
| T16 | **above-floor pattern**: `io.pattern && lv > 0 && lv == poll_level && (n == poll_n || polls_unheard > 0) && !status_seen && round_seen > 0 && round_seen ≥ round_frames && floor_patterns < 4` | `floor_patterns++; pattern_for_lost_polls = (polls_unheard > 0)`; `send_pattern(ACK, expect_round = true)`; return. |
| T17 | otherwise | `send_poll(lv, n)`. |

**send_poll_as(lv, n, repeat)** (C:1121-1151): `fill_poll`; type POLL; if `!repeat` → `poll_id = (poll_id+1) & 15`; `m.poll_id = poll_id; m.level = lv; m.n = n`. If `!repeat`: `probe_off_floor = (n && lv > 0 && poll_level == 0 && floor_streaming && io.pattern)`; `floor_fallback = false`; if probe_off_floor → `probe_lv = lv; probe_n = n; probe_after_ms = last_carrier_ms`. Then `rx_break = false; floor_patterns = 0; floor_streaming = false`. If `n > 0`: `poll_level = lv; poll_n = n; drove_peer = true`; Bind(lv); `polled_since_handover = true; my_poll_id = poll_id`. `round_seen = 0; round_frames = n; status_seen = false; done_in_round = 0; round_heard = false; floor_hold = false`; disarm POLL, SENSE; keydown(1 control frame, after = n ? AFTER_POLL : AFTER_NONE).

**send_pattern(kind, expect_round)** (C:1166-1180): `rx_break = false`; if expect_round: (if `poll_level == 0` → `poll_n = 2`); `round_seen = 0; round_frames = poll_n; status_seen = false; done_in_round = 0; round_heard = false`. `floor_hold = false`; disarm POLL, SENSE; `tx_busy = true; after_tx = expect_round ? AFTER_PATTERN : AFTER_NONE`; `io.pattern(kind)`.

**send_handover()** (C:1089-1119): `fill_poll`, type HANDOVER; `sending = true; idle = false; tx_poll_id = (tx_poll_id+1) & 15`; `lv = tx_level ≥ 0 ? tx_level : peer_snr_level; n = tx_n > 0 ? tx_n : 1; tx_level = lv; tx_n = n`; `nd = build_round(lv, n, tx_poll_id)` into frames 1..; header `h_level = lv, h_n = nd, h_id = tx_poll_id, hi, unopened, poll_id = heard_poll_id`; frame 0 = control (put_ctl); if `nd` → frame 1 gap = 300; `handover_unconfirmed = true`; disarm POLL, SENSE; keydown(1+nd, AFTER_ROUND).

### 5.7 CAR_T_SENSE fires — `on_sense_timer` (C:1387-1400)

| # | Guard | Actions |
|---|---|---|
| SE1 | `sending || idle || round_seen > 0` | return. |
| SE2 | `poll_level == 0 && io.pattern` | return (never at the floor). |
| SE3 | `peer_keyed()` | `round_heard = true; silent_polls &= ASKED; T_SENSE := now + 250`. |
| SE4 | else if `round_heard` (carrier was seen, now dropped) | `T_POLL := now + G`. |
| SE5 | else | nothing (the window T_POLL decides). |

### 5.8 CAR_T_SEND / CAR_T_WAIT fire (C:1756-1792)

**SEND:** if `defer_if_busy` → return; `sending = true`; `send_round()` (C:672-687): `floor_yielded = false`; `nf = build_round(tx_level, tx_n, tx_poll_id)`; if `nf == 0` → one STATUS control frame (`poll_id = tx_poll_id, hi, snr_level, ctl_deaf`); keydown(AFTER_ROUND).

**WAIT** (rule W):

| # | Guard | Actions |
|---|---|---|
| W0 | `!sending` | nothing. |
| W1 | `defer_if_busy(T_WAIT)` | return. |
| W2 | `handover_unconfirmed` | `send_handover()` (repeat; fresh pieces). |
| W3 | `floor_waiting && peer_has_data && !floor_yielded && now + 5000 ≥ send_start_ms + 30000` | `floor_yielded = true; T_WAIT := now + 90000` (hold for the peer's handover). |
| W4 | `floor_waiting && ++floor_silent > 6` | `floor_waiting = false; T_WAIT := now + 90000` (stop streaming). Note `floor_silent` is reset only by a poll or pattern (C:1495, C:1707), so subsequent silent floor rounds are 90 s apart. |
| W5 | otherwise | `send_round()` — floor: continue on silence; above floor: the 90 s silence nudge. |

### 5.9 Keydown end — `car_on_tx_done` (C:1642-1679)

| # | Guard | Actions |
|---|---|---|
| X0 | always | `tx_busy = false; after = after_tx; after_tx = NONE`; `take_turn_if_idle(now)` (5.11). |
| X1 | `after == AFTER_ROUND` | `arm_sender_wait(now)` (4.3). |
| X2 | `after == AFTER_PATTERN` | `start = now - 200 + 900`; `floor = (poll_level == 0)`; if `!floor && !pattern_for_lost_polls` → `T_SENSE := start + 3400`; `floor_round_end = start + H + round_air(poll_level, poll_n) + T`; `T_POLL := floor_round_end + 1000 + (floor ? 9000 : 0) + G`. |
| X3 | `after == AFTER_POLL` | `start = now + 700`; `floor = poll_level == 0 && io.pattern`; `T_SENSE := start + 1400 + (floor ? 3000 : 0)`; `floor_round_end` as X2; `T_POLL` as X2. |
| X4 | `AFTER_NONE` (ack-only poll, final BREAK) | nothing. |

### 5.10 Link adaptation (receiver side, summarized precisely)

`measure_level(lv, frames, loss, now)` (C:751-768): `rung[lv].sent = 0.8*rung[lv].sent + frames`;
`rung[lv].lost = 0.8*rung[lv].lost + frames*loss`; `rung[lv].dead_run = (loss ≥ 1) ? rung[lv].dead_run + frames : 0`;
`rung[lv].probe_fails = (loss ≥ 0.5) ? +1 : 0`; `rung[lv].rounds++`; `rung[lv].round_at = ++polls`;
`rung[lv].probe_at = now`; `rung[lv].backoff_ms = loss ≥ 0.9 ? (0 → 60000, else ×2 capped 480000) : 0`.

Predicates (`marginal = snr_valid && snr_ema < min_db + 3`, C:797-800):
- `delivery(lv)` = marginal ? `(sent - lost)/(sent + 1)` : `1 - (lost + 0.5)/(sent + 2)` (C:737-742).
- `dark` = `silent_polls ≥ 4`: two scored rounds in a row with nothing of the peer heard,
  each asked again; the SNR and the rungs' scores are then as old as the last frame.
- `dead(lv)` = dark ? `dead_run ≥ 2` : `dead_run ≥ max(marginal ? 2 : 4, ⌈ln 0.02 / ln(1 - min(p_ok, 0.95))⌉)`,
  `p_ok` the delivery the rung showed when it last delivered (0: none, no floor).
- `gated(lv)` = `snr_valid && snr_ema < min_db - 3 && !(sent ≥ 3 && delivery ≥ 0.7)` (C:802-806).
- `allowed(lv)` = `!dead && !gated` and, if any lower rung is dead, `sent - lost ≥ 0.5` (C:808-815).
- `reprobe_due(lv)` = `!(rounds == 0 && gated)` and `now - probe_at ≥ (backoff ? backoff : 60000)` (C:821-829).
- `goodput(lv)` = `rate(lv) * delivery(lv) * air/(air + overhead)` with `rate = ppf*24/A`, frames = `min(1 + (int)(sent - lost), keydown_cap)`, `overhead = (lv == 0 && io.pattern) ? 2550 : 6310` (C:707-710, 848-870). `potential(lv)` uses full keydown_cap and delivery 1 (C:872).
- `probe_every(lv)` = 8 unless `marginal && delivery < 0.5`, then `8 << min(probe_fails, 3)` (C:883-892).

`choose_level(now)` (C:894-936):
1. `best = argmax goodput` over rungs with `rounds > 0 && allowed` (ties → lower rung).
2. None: `snr_level` if never tried; else the highest untried rung in `(0, snr_level)`; else 0.
3. If `best_gp ≤ 0`: highest untried rung below best (≥ 0), if any.
4. If `delivery(best) < 0.5` → best.
5. For `up = best+1 .. 6`: skip if `potential(up) ≤ best_gp`; if `!allowed(up)`: stop (→ best) unless `reprobe_due(up)` → return up; else if `rounds[up] > 0 && polls - round_at[up] < probe_every(up)` → stop (→ best); else return up (a probe).
6. → best. Then T12's floor-exit guard.

`poll_size(lv, now)` (C:952-983): `cap = min(keydown_cap(lv), 1 + (int)(sent - lost))`; if `has_data` (I want the turn): `left = 45000 - (now - drive_start)`, `fit = left > 0 ? left/(A+gap) : 1`, `cap = min(cap, max(fit,1))`; if `peer_outstanding ≥ 0 && !peer_unopened` and every block from rbase up to it is known: `cap = min(cap, ceil(Σ_{not done} ceil((K-have)*(1+loss_est*1.3+0.05)) / ppf))`. Result ≥ 1.

### 5.11 Application data and idle

- `car_on_app_data` → `take_turn_if_idle` (C:1735-1738).
- `take_turn_if_idle(now)` (C:1630-1640): guard `idle && !tx_busy && has_data` → `idle = false; sending = true; send_start_ms = now; handover_unconfirmed = true`; disarm POLL, SENSE, SEND; `T_WAIT := now` → W2 sends a HANDOVER after LBT.
- Also called at every `tx_done` (X0), so data queued during my final ack-only poll is not stranded.
- Otherwise new app data is only noticed (a) by `build_round` (sender opens blocks), (b) by `has_data` in `fill_poll` and T10 (driver hands over).

### 5.12 Session end, watchdogs, FSM glue

| # | Rule | Cite |
|---|---|---|
| E1 | `idle` is set only by: T11 (receiver: peer direction done and no own data), PL2 (sender: ack-only poll and no own data), PA2/PA5 (sender: pattern and no own data). Cleared by on_data, take_turn, start_driving, send_handover, PL3. | C:1320, 1505, 1702, 1726 |
| E2 | Lost peer: on TIMER_CAROUSEL, if `now ≥ car_lost_at` → session ends locally (no DISCONNECT on air), idle or not. **[#547]** `car_lost_at` is the mark, `car_last_rx_ms + 240000`, or, on the caller, the end of the answer slot (`mslot_hi + TURN_G_MS`, as `car_on_tx_done` arms CAR_T_M) of a keydown of its own that ended by the mark and whose answer has not been heard (`car_answer_due_ms`), whichever is later: at most one answer slot past the mark, and a keydown keyed after the mark is not waited for. **[#623]** On the caller the mark is no earlier than `car_recover_by_ms`, kept with no state, whether its control is on the floor yet or not (held back until the move, the mark stayed at 240 s when the move had not come by then, as with `silence_fallback_s` at ~230 or more: TLA+ `FloorSilence_Late.cfg`, mutant `Mut_fs_floorgate`): the move is over by `heard_ms + SILENT_MS` plus one floor exchange (poll, `TG_MS`, `D_MFSK_MS`, answer, two `TURN_G_MS`, the 3 s ask again: M keys at least that often in silence), and `SILENT_MS` even with two asks unanswered, since `reqs` may reach 2 only after `heard_ms + S_FALLBACK_MS` and the move then comes on the `SILENT_MS` branch; to that the callee's decode bound (`D_MFSK_MS`), its own fallback (`S_FALLBACK_MS`), one floor exchange and one floor poll, so a floor poll keyed once the callee listens there is answered or waited out. A poll held by listen-before-talk, or one behind continuation slots, may fall outside the window. TLA+ `specs/rungs/FloorSilence.tla` (`FloorSilence_Lost.cfg`, mutant `Mut_fs_oldmark`). On the callee the mark is no earlier than its own `car_recover_by_ms`: the caller's silence counts from the callee's last keydown (`s_tx_end`, plus `D_MFSK_MS` for the caller's decode), which may end a whole MFSK keydown (27 s at BW500) after the last frame the callee heard, so the caller's control is on the floor by `s_tx_end + D_MFSK_MS + SILENT_MS` plus one floor exchange; the callee listens there by `heard_ms + S_FALLBACK_MS`; to the later of the two, one floor exchange, one floor poll and the callee's decode. Before, the callee's 240 s ended BW500 sessions 1.2-7.4 s into the caller's first floor poll (sim, fade:-5). TLA+ `FloorSilence_SLost.cfg`, mutant `Mut_fs_soldmark`. Idle sessions are not exempt (an idle session hears the peer once per idle poll, and the caller asks again 3 s after it decides one went unanswered; exempting it polled a vanished peer for ever, #384). `car_last_rx_ms` is refreshed only by seeded frames and patterns, not carrier. The log line reports the silence measured, not the constant. | F:2323-2332, F:2308, F:2316 |
| E3 | APP_DISCONNECT (not abort): if `!car_drained || tx_active` → `teardown = ARQ_TD_DRAINING`, deadline `now + max(45 s, car_drain_budget_ms)`; `car_drained` = delivered both ways (no open block of mine, `peer_direction_done`) `&& tx backlog == 0` -- not the caller's `idle`, which waits for an ack and an idle poll (#384: 41 s after a Winlink FQ, past the B2 client's 30 s). After every carousel event, if pending && drained && !tx_active → DISCONNECTING. Abort → DISCONNECTING immediately.  Peer quiet (nothing heard in 120 s): no drain; the caller sends one DISCONNECT (no retries), the callee ends at once (#384). | F:2335-2365, F:2373-2379, F:1524-1527 |
| E4 | `car_drain_budget_ms` = `3 × (G + H + ctl + CG + round_air(lv, keydown_cap(lv)) + T + 4000)`, `lv = min(tx_level (or 0), poll_level if drove_peer)`, `ctl = 13500` if either end is control-deaf (and MFSK longer) else 3740. | C:1801-1810 |
| E5 | Drain deadline elapsed → forced DISCONNECTING (data may be undelivered). | F:2391-2405 |
| E6 | Leaving CONNECTED: `car_active = false`, `ctl_floor_at_stop` remembered for the DISCONNECT carrier; seed cleared only on DISCONNECTED/LISTENING (but see A4: the reply still owed, and S8's linger). Carousel frames in DISCONNECTING are ignored. | F:191-203, F:3953 |
| E7 | RX DISCONNECT (session id matches) in CONNECTED → DISCONNECTED immediately (reply after G: an ACK pattern, keyed by the session seed, which the replying end keeps until it is out; only an end whose own DISCONNECT is out takes one, as the answer); whatever the carousel held is dropped, and the count is logged. Draining it would deliver nothing: the peer sends DISCONNECT when its application has hung up (its end then delivers nothing, `host_released`) or when its carousel has stopped trusting the session (`car_fail_closed`). | F:2508-2522 |
| E8 | LISTEN OFF in CONNECTED → idle immediately, no DISCONNECT on air. | F:2413-2428 |
| E9 | KEEPALIVE and late ACCEPT are swallowed while the carousel runs. | F:2366-2368 |
| E10 | The callee's E3 deferral sets `end_req = CAR_END_WISH` (`car_wish_end`): its polls go as type 3 (M_END). The caller, hearing one and holding all of the callee's data as that poll says it (its latest block, no bytes unopened: `peer_ended`, then `car_on_frame` returns true), with `!tx_active`, begins its own DISCONNECT (as on APP_DISCONNECT), dropping what it still has for the callee; still missing some of the callee's data, it ignores it, and the callee's own DISCONNECT ends the session later. An end whose application has hung up (the callee's `end_req`, the caller's `hung_up`) no longer waits for the peer's data: `peer_direction_unread` makes `rx_next` answer with the done ack (the caller's says M_END, #585) and `car_is_drained` true once its own data is out. Until 2026-12 the M_END went only with all of the caller's data, and either end held its DISCONNECT for all of the peer's, unread, up to the drain budget; a caller at the floor answered each round with a pattern, which cannot say it has hung up (on air, 13 Dec 2026, 149 s; the callee, 8, 10 and 11 Dec). Sim, 3 kB one way, hang-up mid-stream: the caller's 234/165/52 s → 31/12/12 s at -10/-5/+10 dB, the callee's 178/166/49 → 30/11/9 s (`test_car_caller_hangup_mid_stream_ends_soon`, `test_car_callee_hangup_mid_stream_ends_soon`). Below the inline poll this saves the exchange that acknowledged the callee's last data and the poll that gave its DISCONNECT a slot (sim, the callee hanging up: -5 dB 16 → 11 s, the floor 45 → 30 s). From the hang-up that end takes in none of the peer's blocks and acknowledges only what its application read (`take_pieces`, `fill_poll`); up to 1.9.29 it acknowledged what it then dropped, and the peer's `BUFFER` went to 0. A caller that has heard an M_END sends no more data and does not wait for its own (`has_data`, `car_drained`): repeated, it took the turns of the callee's last data. Sim, 17999 sessions with a random hang-up: `BUFFER 0` with bytes unread 987 → 0, the callee hanging up 48.3 → 45.5 s from hang-up to end, 7 % more of its last data delivered (`test_car_hangup_acknowledges_nothing_unread`). Judged on `status_seen` instead, the caller ended without the callee's last word, written just before its hang-up (on air, 2026-10-18). specs/teardown, `NoUnasked`, `NoLostWord`, and `HangupAck.tla`. | F:fsm_connected_carousel, C:send_poll_ex, C:peer_ended, C:peer_direction_unread |
| E11 | The teardown's step is one field, `arq_session_t.teardown` (`ARQ_TD_LISTEN_OFF` in ACCEPTING, `DRAINING` in CONNECTED, `SENT` in DISCONNECTING, `REPLYING`/`NOTIFYING` in DISCONNECTED); every state change resets it (`sess_enter_td`), so no step reaches the next session. The reply owed to the peer's DISCONNECT ends only with the reply's own TX_COMPLETE (REPLYING → NOTIFYING when it is keyed). specs/teardown `NoInherited`, `Mut_staleteardown`, `Mut_skipreply`. | F:sess_enter_td, send_disconnect_reply |

---

## 6. Keydown origins: response vs blind

"Response" = keyed because of a frame/pattern just decoded from the peer (the
peer is known to be listening now). "Blind" = keyed on a timer whose last arm did
not come from hearing the peer's current transmission end. Every keydown is
timer-initiated and passes `defer_if_busy` (LBT) first — T2, SEND, W1 — **except none**:
there is no direct keying from an RX handler (C:1213, 1757, 1766; send_* only called from those paths).

| # | Keydown | Origin | Class |
|---|---|---|---|
| K1 | caller's first round or poll | S5: first decision at G on carousel ACCEPT | response to ACCEPT; **[mercuryv2]** wait at least G from decode, even without carrier sense. LBT also requires G from the last sensed carrier (`m_try`, `defer_if_busy`). |
| K2 | round after POLL | PL3 → SEND +900 | response |
| K3 | STATUS | SEND after POLL with nothing to send (C:677-685) | response |
| K4 | round after floor ACK/BREAK | PA5 → SEND +900 | response |
| K5 | round after above-floor ACK | PA2 → SEND +900 | response |
| K6 | 1-frame round after ack-only POLL while I have new data | PL2 → SEND +900 | response, but unsolicited: the receiver is idle; heard only because its decoder is still bound to that rung |
| K7 | floor round on silence | W5 with `floor_waiting` | **blind** (silence = "keep going"; up to 6 in a row) |
| K8 | above-floor silence nudge | W5, `T_WAIT = tx_end + 90000` | **blind** |
| K9 | HANDOVER repeat | W2, `handover_unconfirmed` (includes the caller's unconfirmed first round) | **blind** |
| K10 | HANDOVER to take the turn from idle | take_turn_if_idle → `T_WAIT := now` → W2 | **blind / unsolicited** (both idle ends can do this simultaneously, R10) |
| K11 | HANDOVER at round end | T10 | response if `T_POLL` was last armed by D8/ST2/SE4; **blind** if it fired from a window (X2/X3/P10/T4/T5) with nothing heard |
| K12 | POLL | T17 | same split as K11 |
| K13 | repeat POLL | T7 (nothing heard in the window) | **blind** |
| K14 | floor ACK/BREAK pattern | T14 | response, or **blind** when the round was lost (a stream is answered regardless, C:1332-1338) |
| K15 | above-floor ACK pattern | T16 (requires `round_seen ≥ round_frames > 0`) | response |
| K16 | final ack-only POLL / final BREAK | T11 | response to the round/STATUS that completed the direction (window-timed) |
| K17 | DISCONNECT (FSM) | DISCONNECTING after G and `disconnect_must_wait` | blind w.r.t. the carousel (F:2132-2167) |

Precision note for modelling: whether K11/K12/K14 are responses depends on
which rule last set `T_POLL`. A model should carry a ghost variable
`poll_armed_by ∈ {FRAME, STATUS, CARRIER_DROP, WINDOW, NUDGE_AVOID, FALLBACK, HOLD, DEFER}`.

---

## 7. Invariants and timing assumptions

### 7.1 Invariants the code maintains or relies on

| # | Invariant | Maintained / relied on at |
|---|---|---|
| I1 | **Sender id span**: `(uint8)(next_blk_id - sb[0].id) ≤ 8` (a block is opened only while the span is < 8). | C:498-499, comment C:481-486 |
| I2 | **Receiver/sender window alignment**: absent a wrong BREAK, `sb[0].id ≤ rbase ≤ sb[0].id + 8` (sender retires only what the receiver reports need 0 or behind base; rbase only slides over done blocks). With I1 every in-flight id lies in `[rbase-8, rbase+7]`, so mod-16 resolution (P7, apply_need, take_pieces) is exact. | C:457-475, 1009-1034, 1406-1407 |
| I3 | Ids and `rbase` are uint8 and wrap at 256; 256 is a multiple of 16 and of 8, so `id mod 16` and slot `id % 8` are consistent across the wrap. | H:130, H:163, C:1013 |
| I4 | Piece indices are mod 256; K ≤ 96 ⇒ ≥ 160 distinct repair indices before `next` wraps to already-sent indices. `sent` counts distinct pieces up to 256; resend-gap pieces are not counted (repeats). | C:563-565, C:46-50 |
| I5 | **Floor rounds carry only `sb[0]`**, so a BREAK can only name it; the sender records `floor_blk`. | C:494-496, 507 |
| I6 | **[since 2c07bf4]** **BREAK never retires**: it stops the block `floor_blk` if `sent ≥ K`. Retirement is by POLL/HANDOVER only, so I2 holds whatever patterns arrive. | PA4 |
| I7 | Above-floor ACK pattern never retires; it only lowers `need` (a wrong ACK costs pieces, not data). Retirement otherwise only via a POLL/HANDOVER `need`/`base` (P3). | C:1689-1701 |
| I8 | Data is delivered to the app strictly in order and exactly once: `delivered` is monotone per block; slot cleared only when `done` and fully delivered; `rbase` advances by one. | C:1009-1034 |
| I9 | A receiver accepts DATA only on its bound rung (`lv == rx_level`); counts a frame toward the round only if its poll id matches (or at the floor). | C:1432, 1451 |
| I10 | At most one own transmission at a time (`tx_busy`), and every keydown passes LBT (P9) — guard 700 ms after the last decoded frame/pattern/carrier. | C:372-387 |
| I11 | Exactly one of: `sending` (sender), driving (`!sending && !idle`), `idle`. Handover makes the receiver the sender **before** the peer knows (`sending = true` at C:1095); the peer becomes driver on HO5 or D1. | — |
| I12 | `handover_unconfirmed` ⇒ the WAIT timer is the short answer window and its firing repeats the HANDOVER; cleared by any POLL, HANDOVER, or accepted pattern. | C:657, 1767, 1476, 1695, 1712 |
| I13 | A poll repeat keeps its id, so frames of a round answering the first ask still count. | C:1127-1131 |
| I14 | At the floor a sender continues on silence at most `FLOOR_SILENT_MAX` rounds, then only every 90 s; a receiver polls at least every 4 (12 deep) floor rounds. | C:1785-1789, C:1157-1164 |
| I15 | Control frames go on MFSK iff the peer reports `ctl_deaf` (both ends act on the same reported bit). | C:169-192 |
| I-BW | **[bw500-cap]** No rung above `max_level` (the session bandwidth's cap, 1.3) is chosen (`choose_level` searches only up to it), started on (`snr_level`, `peer_snr_level`, the ACCEPT's level) or keyed (`tx_level` from a peer's poll is clamped).  Both ends hold the same cap. | `car_set_max_level`, `cap_level`; tested by `test_car_bandwidth_caps_the_rungs` |

### 7.2 Where correctness/liveness depends on timing

| # | Dependency | Cite |
|---|---|---|
| TA1 | `HEAD_MS = 110` models TX delay + head silence; `T = 200` the tail; all windows assume the peer keys `IG = 900` (or `CG = 300` chained) after the event. | C:67-71 |
| TA2 | Frame airtimes from `arq_mode_table` must match the modem (rounds are predicted, not observed). | P:91-105 |
| TA3 | Carrier sense latency: OFDM rounds must be sensed by `S = 1400 ms` (+2000 after a pattern; +3000 MFSK), else the receiver relies on the window; MFSK decode ends ~3.7 s after unkey (FLOOR_ANSWER 4000). | C:98-121 |
| TA4 | Rebinding the payload decoder (`bind_rx`) completes within the 300 ms chain gap after a HANDOVER decodes. | C:1514-1519 |
| TA5 | The floor windows (`FLOOR_LATE_MS 9000`, `peer_floor_wait_max`) must exceed the peer's `arm_sender_wait` answer, i.e. the two ends' formulas are designed as a pair; the receiver uses **its own** view of `ctl_on_floor` to compute the sender's wait (C:665-670 vs C:594). | C:661-670 |
| TA6 | Clear-of-nudge: the receiver predicts the sender's 90 s repeat from the last round heard (assumes identical constants on both ends). | C:1182-1205 |
| TA7 | Turn quantum (30/45 s) must stay well under application silence timeouts (NNCP 120 s). | C:55-65 |
| TA8 | Lost-peer mark ≫ longest exchange (~40-50 s at the floor): 240 s, and on either end not before `car_recover_by_ms` (#623, E2). Not enough alone: what ends a live session is an answer on the air at the mark, not the exchange's length -- NW8L's IONOS MPD at -10 dB (1.9.23, BW500): the callee's floor answer, a 27 s keydown, was 6 s short of through when the caller's 240 s ran out. So the caller waits out the answer slot of a keydown that ended by the mark (E2, #547). | F:1391 |
| TA9 | **[mercuryv2]** Without carrier sense the callee must finish the ACCEPT and be ready to receive within G (700 ms from decode, not from PTT-off). The caller uses the same turnaround guard as for a decoded data frame. | K1, `ARQ_CHANNEL_GUARD_MS`, `car_start_sender` |

---

## 8. Known gaps and risks

| # | Risk | Detail | Cite |
|---|---|---|---|
| R1 | **Integrity = one CRC16 per frame** — **fixed [since 2c07bf4]**: a CRC-32 per block, checked after decode; a failure ends the session (fail closed) | Seeded CRC16 is the only check; an undetected corrupted frame (~2^-16 per synced bad frame) puts a wrong piece into a block. No per-block or end-to-end checksum; RS decode does not verify. | M:1192, C:986-1000 |
| R2 | **Streaming delivery before block decode** | Data pieces are handed to the app as soon as the contiguous prefix arrives (P5); a bad piece is delivered irrevocably, and a later RS decode (which overwrites `piece[0..K-1]`) cannot correct what was already delivered — the delivered prefix and the decoded block may silently disagree. | C:1015-1029 |
| R3 | `decode_block` ignores `rs_decode` failure — **fixed**: it fails the session | `done = true` and the block is delivered even if `rs_decode` returned -1 (slots never filled stay zero). Unreachable for distinct indices in theory, but reachable with an inconsistent K (R4). | C:996-998 |
| R4 | Block metadata from the first segment — **fixed**: two segments that disagree on K or length fail the session (the first may be the bad one) | `K` and `len` (pad) are taken from the first segment seen for a slot and never cross-checked against later segments; a mis-resolved id (R6/R7) mixes two blocks' pieces with the wrong K. | C:1409-1412 |
| R5 | **Patterns are unauthenticated** — **fixed for data [since 2c07bf4]**: a BREAK no longer retires (PA4); see R23 for what a spurious pattern can still do | A pattern carries no seed/session; any station's pattern or a detector false alarm while `floor_waiting` with `sb[0].sent ≥ K` retires `sb[0]` (PA4). That block is then never resent: the receiver's base stalls forever; worse, once the sender retires the rest it answers a poll with STATUS and the receiver declares the direction done (`status_seen`) with the block missing → **silent truncation reported as success**. | C:1719-1725, C:1037-1040, C:1469 |
| R6 | Wrong BREAK breaks I2 — **fixed** with R5 | After a premature retirement `sb[0].id > rbase`, the sender may open `id = rbase + 8`, which the receiver resolves as "behind base, delivered" (off ≥ 8) → `rx_break = true` → more BREAKs → cascading retirement of undelivered blocks. | C:498-499, C:1406-1407 |
| R7 | mod-16 ids everywhere | Block ids (4 bits) in DATA/POLL/HANDOVER/STATUS rely on I1/I2; poll ids (4 bits) rely on rounds not being heard 16 polls late. `hi` resolution (`resolve16`) assumes `hi ∈ [rbase-8, rbase+7]`. | C:333-338, 1425, 1449-1451 |
| R8 | `rx_break` is round-scoped, not block-scoped | Set by any segment of a delivered/done block or any completion since the last poll/pattern; correct only because floor rounds carry one block (I5) and `send_poll`/`send_pattern`/`start_driving` reset it. A floor ACK/BREAK sent for a **lost** round (K14) reuses whatever `rx_break` remains. | C:1080, 1141, 1168, 1343, 1407, 1413, 1422 |
| R9 | Caller's first round without channel guard: **fixed [mercuryv2]** | The old immediate SEND could rely on the 250 ms sync hold alone. A decoded ACCEPT now starts the guard and delays the first decision (S5, K1, TA9). | `test_car_first_keydown_guards_unsensed_accept`; `test_carousel_first_turn_keeps_the_sensed_guard`; `ConnectCarrier` property `FirstGuard` |
| R10 | Symmetric blind handovers — **reduced [step 3]**: below 0 dB a blind keydown is heard by its NAV header ~1 s after it starts; two inside that second still meet (R24) | Two idle ends that both get app data near-simultaneously both run K10; if keyed within carrier-sense latency they collide, and their WAIT repeats are computed by the same formula from similar tx_end → can repeat in lockstep. Escape: hearing each other (HANDOVER is accepted in any state) or E2's 240 s watchdog. The same holds between a sender's 90 s silence repeat (K8) and the receiver's handover repeat: `tests/sim/car_explore.c` finds them 0.3 s apart with four frames lost (specs/carousel/README.md). | C:1630-1640, 592-658, 1767 |
| R11 | Hidden-terminal collisions remain possible — **mostly fixed [step 3]**: the NAV header is heard ~10 dB below DATAC16 and needs no decoder bound to a mode; sim overlaps 57 → 2 | LBT is decoder sync; a peer below sync threshold, or in a mode not bound, is invisible (A6). Many timing heuristics (T3-T5, W3, arm_sender_wait floor branch) are collision patches tuned in sim/on-air. | F:1220-1244 |
| R12 | Data on an unbound rung is lost and scored | D0 drops frames on another rung; a round sent on a rung the receiver is no longer bound to (lost poll, fallback) costs a full round and is measured as loss. | C:1432, 1282-1293 |
| R13 | SNR estimate mixes carriers — **mostly fixed [#545]**: while data frames come, the rungs' gates go by their readings; control readings only seed the estimate (at connect, after 120 s without data) and feed `ctl_deaf` | `snr_ema` averages control (DATAC16), MFSK and payload-mode estimates; per-mode estimator bias feeds `ctl_deaf`, `marginal`, `gated`, the floor-exit guard. Left: the start rung follows the connect hint, a control reading; with no data frame for 120 s the estimate is the control mode's again; MFSK and the payload modes still share it. | C:1607-1615, `car_on_frame`, `peer_data_heard` |
| R14 | STATUS trust | `status_seen` alone ends a direction; it requires only a matching 4-bit poll id. | C:1469, 1039 |
| R15 | Loss under-estimate | `round_frames = round_seen + left` comes from the last frame decoded; losing the tail of a round makes it look shorter (loss under-counted). | C:1453, 1289 |
| R16 | Idle with peer still holding blocks | The final ack-only POLL / BREAK (K16) is unacknowledged; if lost, the sender keeps its blocks unconfirmed and nudges every 90 s (K8) — harmless for data but delays `car_drained` on the sender and its BUFFER never reaches 0. | C:1318-1323, 657 |
| R17 | Seed collisions — **fixed [since 2c07bf4]**: the callee's 16-bit nonce goes into the seed (p ≈ 2^-16, and a stale frame that passes still fails its block's check) | `session_id = (ms & 0x7F) | 1` (64 values); a redial between the same two callsigns reuses the same seed with p = 1/64, so late frames of the old session are accepted as the new one's (block ids restart at 0 → aliasing into the new window). Seeds of unrelated sessions collide with p ≈ 2^-16. | F:1561, F:1461-1480 |
| R18 | Callee connects on any seeded frame | Including a stale frame of a previous same-seed session (R17); and in LISTENING fallback for 240 s. | F:1661-1664, 2053-2061 |
| R19 | `decode_ctl` field validation — **partly fixed**: `need[o] > 96` and `gap ≥ 96` drop the frame | Only type, level, h_level, snr_level ranges are checked; `need[o] > K`, `n > keydown_cap`, reserved bits are accepted. | C:262-291 |
| R20 | After FLOOR_SILENT_MAX, floor sender sends one round per 90 s until a poll/pattern; `floor_silent` never decays. | C:1785-1789 |
| R21 | `drove_peer` never resets | After the first poll it permanently selects `poll_level` (possibly stale) for binding while sending (PL3) and the extra floor wait in `arm_sender_wait`. | C:1072, 1143, 605, 1520 |
| R22 | Runtime clamps silently | `car_io_keydown` clamps frame count to 17 and frame length to 1280 without telling the carousel (fits today's constants). | F:1393-1409 |
| R23 | **[found since]** Two senders after a spurious pattern — **reduced [step 3]**: another station's patterns no longer read as the peer's; a detector false alarm (session ACK/BREAK) still could | A handover keydown lost whole, and a pattern nobody sent heard just after it: the station takes it as the peer's answer (`handover_unconfirmed = false`) and streams, while the peer, which never heard the handover, keeps sending too. Each sends on a rung the other's payload decoder is not bound to, nobody polls, and the session never completes; the 240 s lost-peer watchdog (E2) ends it. Data stays intact. `test_car_explore brkreplay 1 cliff:-5 3 4`. | PA3 |
| R24 | **[found since]** Blind timers coincide — **open**: the 2 sim overlaps left after NAV are this (0.9 s apart, inside a header's detection time) | A sender's 90 s silence repeat and the receiver's handover repeat keyed 0.3 s apart, under carrier-sense latency (four frames lost). Data intact. `test_car_explore replay 1 5 9 10 11` on cliff:-5. Generalises R10. | K8, W-repeat |
| R25 | **[found since]** Piece size disagreement — **fixed**: the size is in the session seed | Both ends take the session's piece size from the ACCEPT's start rung (rung 0 → 23 bytes, else 24). A callee re-measures on a repeated CALL, so a caller decoding ACCEPT k just as it re-CALLs can read another rung than the callee's last ACCEPT; across the -3 dB DATAC15 start that is another piece size, and the stream (delivered ahead of the block check) would hand up pieces read at the wrong size. `car_seed` hashes the size with the session id, nonce and callsigns, so such ends decode none of each other's frames and the session dies of silence. | `car_piece_for_start`, F:`car_seed` |

---

## 9. Code vs `docs/CAROUSEL-ARQ.md` (code is normative)

Corrected in CAROUSEL-ARQ.md together with this spec.

| Topic | Doc says | Code does |
|---|---|---|
| Re-poll on silence | "poll again at once, and do not score the mode" | No immediate re-poll; T_SENSE only follows carrier (C:1373-1386). One unscored repeat after the window, only on a rung that has delivered (T7); otherwise silence is scored (T8). |
| Turn length | "at most 120 s" | 30 s quantum after a completed block, 45 s cap (C:60-65); poll sizes are also trimmed to fit the cap (C:957-966). |
| POLL need field | bytes 3-10, 255 = none seen | 8 × 7 bits in b3..b9, 127 = none; b10 = in-order gap; b0 bit 0 = ctl_deaf (C:19-29, 233-237). |
| Floor | not described | MFSK rung 0, patterns, MFSK control behind 0x07, ctl_deaf reporting (C:169-192, sections 5.5-5.8). |

---

## 10. Modelling notes (for a TLA+ abstraction)

- State per station = section 2 fields; channel = at most one transmission per station at a time, frames each independently {delivered, erased}; a frame is only decodable by the peer if `frame.mode ∈ {DATAC16, LADDER[peer.rx_level]}` at its start (A2) and the peer is not itself transmitting (A1).
- Patterns: separate channel symbol, observable only while `car_expect_pattern(peer)`; to check R5, allow a nondeterministic spurious pattern action.
- Timers: model deadlines symbolically (ordering only) or with a discrete clock using the constants of 1.3/1.4; the timing-dependent rules (T3-T5, W3, arm_sender_wait floor branch, X2/X3) can be first abstracted as nondeterministic "window expired" actions to check safety (I2, I6, I8, no wrong retirement), then refined to check liveness/collision freedom.
- Safety properties worth stating: (a) delivered stream is a prefix of the sent stream (falsifiable via R2/R5/R6/R17); (b) a block is retired at the sender only if `rb.done` at the receiver; (c) at most one end `sending` after quiescence; (d) `idle` on both ends ⇒ both app queues empty and all retired.
- Liveness: under fair, eventually-reliable channels both directions complete; the 240 s watchdog and drain deadline are the only progress guarantees independent of the channel.

---

## 11. Changes since 2c07bf4 (integrity, branch carousel-integrity)

| Change | Rules | Risks |
|---|---|---|
| A floor BREAK stops a block instead of retiring it; a floor round carries the oldest unstopped block; the receiver acknowledges a finished direction with an ack-only POLL at the floor, polls before the sender's held blocks span the window, and polls when two rounds in a row brought nothing new. | PA4, T11, T14, I6, 3.3 | R5, R6 fixed |
| Every block ends in a 4-byte CRC-32 keyed by the session seed; a block that fails it, or fails to decode, or two segments that disagree on its K/length, fail the session (`car_failed`); the FSM then ends it as ABORT does. The check bytes are never delivered. | 3.1, P6, A3 | R1, R3, R4 fixed |
| The callee's 16-bit nonce in the carousel ACCEPT, hashed into the seed. | 3.4, A4 | R17, R18 fixed (to ≈2^-16) |
| POLL `need`/`gap` range checks. | 3.2 | R19 partly |
| CALL mark `0xA7` → `0xA8` (the block format changed); `0xA9` in step 3 (section 12). | 3.4 | — |

What the stream delivers before a block's check is in can already be wrong when
the check fails: the session ends, so the error is never silent, but those
bytes are with the application.  An application that cannot tolerate that needs
its own check -- or a keyed session (#306), whose AEAD records fail closed the
same way.

---

## 12. Step 3: control signals (branch carousel-signals)

| Change | Where | Risks |
|---|---|---|
| A streaming pattern detector (`mfsk_stream_det`): one FFT per 5 ms step, per-tone energies and peak in a ring one pattern long, every list scored by lookup; bit-identical to the batch detector on the same grid. Cost 8.3 % → about 1 % of an x86 core with 14 lists; on the gateway's Pi 4 the modem used 9-13 % of a core during a 3 % session, as trunk did. | `modem/mfsk/mfsk_sync.c` | makes the rest affordable |
| Session-bound ACK and BREAK: tone lists from a deterministic search keyed by the CRC seed, set by `modem_apply_crc_seed`, so only the session's two stations read each other's patterns. Global lists with no session. | `mfsk_session_patterns`, `mfsk_pattern_set_session` | R5's source (another station's BREAK), R23 |
| NAV header: below 0 dB (`car_wants_nav`) a keydown opens with a 0.64 s pattern of class k = the smallest whose `mfsk_nav_class_ms(k)` (2-32 s, ×1.287) covers the keydown from the header's start, then 60 ms. A station that hears it sets `nav_busy_until_ms` = start + class, OR'd into `peer_is_transmitting`. The carousel's `HEAD_MS` carries the 700 ms lead when it heads its keydowns. `MERCURY_NAV=0` turns it off. | `modem.c` (`send_modulated_keydown`, rx loop), `arq_note_rx_nav`, `carousel.c` | R10, R11 |
| The pattern window runs throughout a carousel session; ACK/BREAK count only while due and from bursts that began after; it is reset after the station's own keydown. Of overlapping events only the strongest is reported, after a two-symbol hold. NAV needs 9 of 16 symbols (ACK/BREAK 8). | `modem_mfsk.c`, `modem.c` | false holds |
| CALL mark `0xA9`: `0xA8` carousels send the global ACK/BREAK. | `arq_protocol.h` | — |

Measured (details in the commit messages):
- carousel_bench, 15 channels × both ways × 20 seeds, pattern cliff at the
  real detector's −14 dB: overlapping keydowns 57 → 2; up to 4 % slower at
  the fringe, nothing above 0 dB.
- pattern_probe: NAV classes and session lists detect like the global ACK
  (NAV at 9 of 16: about 0.7 dB later at −14 dB); 0 false headers in 10 h of
  noise and on every data mode's bursts; 0 cross-reads in 2048 clean session
  ACK/BREAK bursts.
- harness, two-way at −4/−7 dB `mpp`, NAV vs `MERCURY_NAV=0`: 6/6 runs
  passed with no overlaps, against 5/6 (the failure had 2 overlaps).
- on air, gateway ⇄ estacao2 at 3 %: the gateway heard estacao2's headers,
  each as the class sent, about 675 ms after they began.  Threshold 8 let one
  session ACK cross-read as a 32 s NAV (the run lost 150 s), which led to 9.
  At 9, against trunk deab316, interleaved: 2 KB at 3 % in 693/703/740 s vs
  689/653/718 s; 8 KB both ways at 20 % in 362/351 s vs 418/370 s; every
  header heard, none false, no overlaps; the gateway's modem at 9 % of a
  Pi 4 core either way.

Open: R24 (blind timers inside a header's detection time); NAV headers are
not yet sent or honoured outside a session (third-party listen-before-talk).

## 13. Step 4: optimisation against a bound (branch carousel-optimise)

`tests/carousel_bound <channel> [bidir]` gives what the carousel could do
on a sim channel at best, using the carousel's own round geometry
(`car_rung_geometry`: bytes per frame, frames per full keydown, its
airtime, a round's fixed overhead).  It reports two numbers:

- `bound_s`: an oracle that knows each second's frame loss on every rung
  (`sim_channel_frame_per`, no random draw) and is always on the best rung.
  It never probes, never loses a poll and never waits on a timer.  Below a
  mode's cliff it counts frames as lost.  The sim's 10 % survival there is
  an artefact. NVIS is the exception, because its loss table is measured.
- `fixed_s`: the best single rung held throughout.  The oracle follows
  0.5 Hz fades that no round can, so on fades the target lies between the
  two numbers.

Efficiency before this step (8 KB one way, bound / bench):
- cliff channels: 62–93 %;
- fades: 72–95 % of `fixed_s`;
- flat loss (`awgn:`): 32–48 %. Its polls are lost too, which the bound
  ignores;
- NVIS: 29 % of an oracle that picks QAM16C2 at 5 % success. The table is
  synthetic and was not chased.

| Change | Where | Effect (sim, 20 seeds) |
|---|---|---|
| No pattern ACK above the floor to a sender whose window is full. Only a poll retires blocks, so until one came the sender had nothing new to open and sent one-frame repair rounds. | end of round | 64 KB cliff:20 357 → 295 s; cliff:10 674 → 612 s |
| A probe that came whole earns a second (two-frame) round before the argmax judges it. Near its threshold, one good frame scores 1/2, below the rung beneath it. Not used below threshold − 1.5 dB. | `choose_level` | awgn:0.1 90 → 79 s one way, 179 → 154 s both ways; 64 KB 563 → 447 s |
| The receiver keeps its blind polls off the sender's handover repeats: they are predicted from the heard handover with the sender's NAV lead. A ±`SENSE_MS` window applies around the first repeat. Every repeat is waited out only before a turn-cap handover in a turn where nothing of the peer was heard. | `clear_of_peer_handover_repeat` | car_explore cliff:−5 bidir {11,47,48} fixed; collisions over 120 seeds both ways: fade:−3 6 → 1; asym:−9:3 without NAV 28 → 0 |
| Rounds double from a probe (earned = 1 + 2 × delivered) where the SNR has room; near the threshold they still grow by one frame. | `level_earned` | nvis 2217 → 2030 s one way, 4259 → 3506 s both ways; step both ways 579 → 484 s; cliff:20 −10 % |

Rejected after measuring:
- Waiting out every predicted repeat before any poll cost 10–20 % both ways
  at 0..10 dB. Silence after a poll means a lost round as often as a lost
  poll.
- Gating the turn-cap handover on having heard the peer gained little and
  cost 1–2 %.
- Requiring a delivery before probing up: fades −2..−6 %, but flat loss
  +6–8 % and NVIS +3.7 %.

On air (gateway ⇄ estacao2, 7.050 MHz, against trunk de900c3, interleaved):
- without the round doubling:
  - 8 KB both ways at 20 %: calls of 375/315 s against 350/319 s;
  - 2 KB at 3 %: 709/647/787 s against 714/728/685 s;
- with it, 8 KB both ways at 20 %: 330/307 s against 307/353 s;
- every file intact; the gateway's modem at 8–10 % of a core either way.

In short, a tie.  UUCP's turns keep most rounds at 1–4 frames, and the
station side sits near DATAC17's threshold (about 6.5 dB), where rounds
still grow by one, so the gains the sim shows on long transfers and on
lossy or NVIS channels have little to act on here.  The confirmation fired twice at 20 %: once QAM16C2
delivered 2/2, once it lost both and was declared dead.  Its effect on air is
not shown either way.

Finding: on this link QAM16C2 frames read 4–5 dB below DATAC17 frames
(10–13 against 15–17 dB).  A reading of 9.9 dB on QAM16C2 shut the rung by
its own gate.  The per-mode lines in `freedv_snr_calib` were fitted over
5..11 dB, and DATAC17's slope (1.6) likely over-reads above that.  The
calibration needs points above 12 dB.

---

## 14. Carousel only (branch carousel-only)

| Change | Where | Risks |
|---|---|---|
| Connect frames carry protocol version 1 and the carousel bit; the ACCEPT's start rung, nonce and called CRC are explicit fields (no CALL mark, no nonce in the callsign slot, no rung in the CRC field). 1.9.x does not connect. | 3.4, `arq_protocol.[ch]` | none new; R17/R18 as before |
| The callee answers every repeat of a session's CALL with the same ACCEPT. Before, it re-measured the rung on a repeat, which R25's seed fix made safe but costly (the session died of silence). | S1 | R25 now fixed at the source too |
| The stop-and-wait plane, its frames, MERCURY_CAROUSEL and its tunables are gone; DISCONNECT is the one plain session frame. | `arq_fsm.c`, `arq.c` | — |

---

## 15. Bandwidth caps the ladder (branch bw500-cap)

| Change | Rules | Risks |
|---|---|---|
| The session's negotiated bandwidth caps both directions' rungs: BW500 at DATAC3 (MFSK, DATAC15, DATAC4, DATAC3), BW2300 and BW2750 at QAM16C2.  Since the stop-and-wait plane's mode ladder went, nothing enforced BW500, and a narrow session climbed to DATAC1, DATAC17 and QAM16C2. | 1.3, S1, S3, I-BW | none to the TLA+ models: `CarouselBlocks` abstracts rungs away, and `CarouselTurns` proves no overlap for every keydown length, which a cap only restricts |

---

## 16. MFSK centred on 1500 Hz (branch mfsk-centre-1500)

| Change | Where | Risks |
|---|---|---|
| MFSK's carrier moves from 2000 Hz to 1484.375 Hz, so its tones sit at 1015.6-1984.4 Hz, centred on 1500 Hz like the codec2 modes (they were at 1531-2500 Hz).  Connect frames carry protocol version 2: a 1.9.18 station (version 1) and a later one would connect on DATAC16 and then never hear each other at the floor. | 3.4, `modem_mfsk.c`, `arq_protocol.h` | none to the rules or the TLA+ models: the floor's timing and frames are unchanged |

---

## 17. The BW500 floor (branch mfsk-narrow)

| Change | Where | Risks |
|---|---|---|
| A BW500 session's rung 0 is the 500 Hz MFSK (mode 103, 26.2 s frames, one a keydown); BW2300 and BW2750 keep the 1 kHz floor.  Each end takes the floor from the negotiated bandwidth when the session's seed is set (`arq_floor_mode`), and everything at the floor follows it: data rounds, control frames to a control-deaf peer and their `CTL_FLOOR_MARK` frame, the session's DISCONNECT, ACK/BREAK patterns and NAV headers.  A caller's MFSK CALLs go on the floor of its own bandwidth; the idle MFSK listener decodes both floors (a second listen worker for the other one, #442), so a caller at another bandwidth is heard, and the callee answers on the CALL's floor.  Connect frames carry protocol version 3: a 1.9.19 station (version 2) at BW500 would sit on the 1 kHz floor. | 1.3, 3.4, S1, I-BW, `carousel.c` (`lmode`), `arq_fsm.c`, `modem.c` | timing: the floor's keydown and the callee's ACCEPT window grow by 13.5 s, and a decode on a Pi 4 ends ~0.25 s later, inside `D_MFSK_MS`; the turn model is re-checked at the longer frame (`specs/turns/CarouselTurns_mfsk500.cfg`).  `CarouselBlocks` abstracts rungs away |

---

## 18. Mercury 2.0: the wire, silence, direct probes (branch arch-2.0)

| Change | Where | Risks |
|---|---|---|
| Connect frames take their own packet type, CALL2 (0x06), with a 3-bit minor revision; the ACCEPT says apart whether the callee hears the caller below the control mode (1.9.x: "rung 7") and carries the SNR it read the CALL at.  Control frames carry the SNR their sender hears the peer at now (6 bits, dB) where 1.9.x carried the connect's start rung; the peer starts its own direction on the rung that SNR would start a session on. | 3.4, `arq_protocol.[ch]`, `encode_ctl`/`decode_ctl` | none measured: the sim set was byte-identical |
| Silence: a keydown that ends with nothing of the peer's decoded for 150 s (`SILENT_MS`; `arq:silence_fallback_s`, 110..600 s, with `S_FALLBACK_MS` at 60 % of it, #442) takes both directions below the control mode, so control goes on the floor, where the peer listens after `S_FALLBACK_MS`; a receiver so fallen back stays at the floor through its round timer (CAR_T_W). **[#548]** So does a receiver that asked for the floor, when the round it asked for does not come (pattern-capable peer): first only while it read the caller below the control mode (sim, step:0:-10:60: first floor round after the drop 167 s -> 127 s mean), now whatever it reads, with the round still scored lost.  It leaves when a poll of its own names another rung. | `car_on_tx_done`, `car_on_time`; TLA+ `specs/rungs/FloorSilence.tla` (Delivered with the channel down for good; mutants without the silence rule or the stay fail) | at 30 s NVIS went to a floor it did not need; at 90 s NVIS 50 KB +1.9 %, BW500 fade:-5 +1.3 %, and nvis both ways +10.5 % against trunk (3813 s, 3451); at 150 s nvis both ways 3347 s, and after step:10:-12 the floor is reached in 155 s (917) |
| A receiver does not probe a rung above one that has delivered nothing (`sent - lost < 0.5`): the optimistic prior alone made a lost first round score 0.5, `PROBE_UP_DELIVERY` itself, and K7EK asked for DATAC1 at 3.1 dB after losing its one DATAC3 round (2026-11-23). | `choose_level` | carousel_bench, 5 workloads on 6-7 channels, 30 seeds: -0.56 % (seeds 1-30), -0.85 % (31-60); worst +3.9 % / +2.4 %, best -6.9 % / -13.0 %; no collision or corruption |
| The pattern detectors search around the peer's carrier offset, as its session MFSK frames measured it (`mfsk_pattern_set_rx_offset`), not around nominal: centred they held to ~90 Hz, the MFSK frame decoder to ~100 (it searches +/-94 Hz), and between the two a link moved data and lost every ACK and BREAK (N3JXB and KG9NI, 2026-11-23, ~100 Hz apart: 0 of 13 heard).  The same +/-2.5-bin search, so the same false-alarm rate and cost; cleared at each session's seed, and taken only from seeded MFSK frames. | `mfsk_pattern_window_events`, `note_peer_pattern_offset` | `test_pattern_ack_detection`, `test_mfsk_modem`: patterns 100-130 Hz off heard either side, at the decoder's own measurement; none centred |
| A pattern counts as in time 200 ms sooner (`PAT_LATE_END_MS`), at both ends: an end dates its own keydown's end from TX_COMPLETE, late on the air by its playback latency, where the peer dates it from its decode, and the bound had only the detector's ~0.24 s for that.  On air (N3JXB to KG9NI, 2026-11-23) KG9NI ignored 6 of 12 patterns keyed on time, detected 1.41-1.45 s after its PTT OFF against 1.45 s.  The earliest taken is still 1.25 s, above the explorer's spurious BREAK at 1.2 s. | `pattern_in_time` | carousel_bench, 4 workloads on 5 channels, 20 seeds: identical with no latency; with each end's TX end 300 ms late, -24 % overall (8 KB one-way at the floor: unfinished in 1 h before, 1795 s after); `CAR_TXEND_LATE_MS` added to the sim |
| A receiver answers with a pattern only a round that came on the rung it asked for: a sender that missed the poll kept on at the floor, answered "for" the faster rung. | `rx_next` | none |
| Above the best rung, the receiver probes where the SNR would start a session (`car_start_level`), not the next rung: the floor to DATAC17 took four probes. | `choose_level`; TLA+ `RungAgreement` (a sized poll names any rung) | 90th percentile to DATAC1 after step:-12:10 86 s (219); every other run identical but NVIS (-3.6 % .. +1.0 %) |
| A poll carries what its sender holds, as a STATUS does (highest block opened, data not yet cut), and the caller takes it: an ack of its last round from a callee with nothing lets the DISCONNECT go at once, where an idle poll for a status cost an exchange more. | `fill_poll`, `m_on_ctl` | the drain decision is in no model, before or after: it is the same check on the same fields, from the callee's last frame either way.  Go harness, the peer hears the DISCONNECT after 18.3 s at +10 dB (29.7), 19.4 s at 0 dB (27.1), 43.8 s at -10 dB (74.6) |

---

## 19. After 1.9.20 (#434, #435)

| Change | Where | Risks |
|---|---|---|
| A drop below the control mode mid-session reaches the floor (#431, Pat stalling at `FF>`).  An MFSK frame's reading alone takes `ctl_deaf` on (a smoothed -2.7 dB after one -9 dB frame put the peer's control back on DATAC16); after two unanswered asks the caller's silence is `S_FALLBACK_MS` (90 s), not `SILENT_MS`, since the callee listens at the floor from then; at the silence the caller's rounds go to the floor with its control (`tx_level = 0`). | `car_on_frame`, `car_on_tx_done`; TLA+ `specs/rungs/FloorSilence.tla` (`FloorHolds`, mutant `Mut_fs_lagread`) | sim: the #431 exchange's 74 B 213-432 s -> 123-172 s; nvis 50 KB median +0.9 % (3 of 30 runs moved); conn_bench 4 of 660 rows |
| `arq:mfsk_tx_only`: a station whose radio keys only FSK sends everything on the floor.  The connect extension's minor revision shrinks to 2 bits (= 1) and its bit 4 says "I transmit only MFSK"; 1.9.20 reads any minor, so stations without the option connect to 1.9.20 both ways, and a station with it ignores minor 0.  The flag is `CAR_DEAF_MFSK_TX` in `ctl_deaf` (the peer's) or `peer_ctl_deaf` (mine): it caps my rounds at the floor (`cap_tx`) and is never cleared.  Such a callee answers a CALL only where its ACCEPT goes on the floor (`accept_keys`); such a caller's first CALL waits the floor's interval; CQ goes on the floor. | `arq_protocol.[ch]`, `arq_fsm.c`, `arq.c`, `carousel.c`; TLA+ `specs/connect/ConnectCarrier.tla` (`MfskTx`, `FloorOnly`; mutants `Mut_loud`, `Mut_firstiv`) | option off: P0, nvisa, conn_bench and bidir identical; not yet keyed on a real FSK-only radio |

---

## 20. After 1.9.21 (#448, #449)

#443 (the fast CALL count follows `RETRIES`), #444 (`arq:silence_fallback_s`)
and #451 (the MFSK call listener decodes both floors) changed rules that are
updated where they stand: S0 in §5.2, and the silence and BW500 floor rows of
§17 and §18.

| Change | Where | Risks |
|---|---|---|
| A probe round chained to my poll (`KD_BOTH`) that drew nothing falls back as an unanswered round does: when the turn then passes to me (`m_decide_recv`, "turn: mine") with nothing heard (`!m_heard`), my next round goes on `ok_lv`, the rung S last had my rounds on, once (`fell_back`), as `m_decide_send` already did for a `KD_ROUND`.  Before, that round went out again on the unconfirmed rung, at a peer that had gone back to `ok_lv` (2026-10-27, K7EK-VE4KLM on 10.143 MHz: an 11 s DATAC4 round keyed at a peer back on MFSK, ~30-40 s lost). | `fall_back_unconfirmed`, called from `m_decide_send` and `m_decide_recv`; TLA+ `specs/rungs/RungAgreement.tla` (`KD_BOTH` on any rung, its round lost alone; `WastedF` with `W = 1`, `FallbacksAgree`; mutant `Mut_norecvfb` needs `W = 2`); `tests/sim/test_carousel.c` and `car_explore` (the Oct 27 loss set) | after a silent `KD_BOTH` the caller cannot tell its round lost from the callee's answer lost; with the poll naming the callee's rung lost too (`ok_lv` stale at 0) the fall-back lands on the floor, and `FLOOR_SILENT_MAX` keeps it sending blind (sim: 4 of 360 paired runs fired it, 2 right, 2 wrong, means identical; `specs/rungs/README.md`) |
| `arq:max_keydown_s` (0 or 5..30 s; 0 is `MAX_KEYDOWN_MS`, 30 s): a station holds its own keydowns shorter, for TCP clients that abort when PTT stays on (vARIM, about 20 s, #445).  The cap is on the whole keydown, lead and tail (`kd_frame_extra`) and a control frame before a round (`behind_ctl_n`) included: what the station asks for in its polls (`keydown_cap`, via `level_earned` and `poll_size`) and what it sends.  What it accepts, and how long it waits for a peer's round (`peer_keydown_cap`), stay at 30 s: a peer without the option keys as before, and a receiver learns a round's length from its frames, so a shorter round is not counted as loss.  No wire change.  A BW500 floor frame (27 s) is never split.  Per session from `car_set_max_keydown_ms` at `car_init`, unless `car_io_t.max_keydown_ms` names one. | `keydown_cap`, `behind_ctl_n`, `peer_keydown_cap`, `car_set_max_keydown_ms`; `arq_set_max_keydown_s` (A) | option off: identical; with 16 s at both ends, 8 KiB both ways: 0-6 % slower on fast channels, 13-30 % on slow ones and at BW500 (sim); not in any TLA+ model (it changes round sizes, not turns or rungs) |

---

## 21. After 1.9.22 (#468 to #500)

No connect, poll or data frame changed: 1.9.22 and later connect both ways.
The one addition on the air is a broadcast frame type, below.  #497 (two dark
rounds make a rung dead at two losses) changed rules that are updated where
they stand: `silent_polls` in §2.4, D2, ST2, T7 and SE3, and the `dead(lv)`
predicate.

| Change | Where | Risks |
|---|---|---|
| A callee whose application hangs up while it owes the caller an ack (`car_owes_ack`: it has delivered data of the caller's that no answer of its own has acknowledged, `deliver_seq != seq_at_ask`) hangs up through M_END: an M_END ack answers the caller's last data, then the caller's DISCONNECT and the callee's pattern reply.  Before, the callee's DISCONNECT answered it, and the caller logged its last bytes undelivered (#468). | `car_owes_ack`; `fsm_connected_carousel` (`APP_DISCONNECT`); TLA+ `specs/teardown` (`Confirmed`, mutant `Mut_ackless`) | one more control keydown: `conn_bench` hang-up to both ends idle, cliff:10 6.4 -> 11.5 s, cliff:0 7.2 -> 11.4 s, fade:8:1 9.0 -> 11.2 s, nvis 50.3 -> 53.5 s, the floor unchanged (30.5 s) |
| A drain after the host's DISCONNECT ends at once on a second DISCONNECT or a CONNECT (the redial), dropping what it has not delivered, as ABORT does; before, a second DISCONNECT re-armed the drain and a CONNECT waited behind it.  The drain also ends once the peer has been silent `ARQ_CAR_PEER_QUIET_MS`, and a DISCONNECT to a quiet peer does not wait for its continuation slots (#471, N3JXB; its answer slot it does, #695). | `fsm_connected_carousel` (`ARQ_TD_DRAINING`), `car_disconnect_must_wait`; TLA+ `specs/teardown` (`HostAgain`, `Released`; mutants `Mut_rearm`, `Mut_redialwait`) | a host that sends DISCONNECT twice gives up its undelivered data |
| A caller that has heard M_END in the callee's poll (`end_req = CAR_END_WISH`, read with `car_peer_ending`) ends with one DISCONNECT once the callee has been silent as long as its own drain would last (`max(ARQ_DISCONNECT_DRAIN_TIMEOUT_S, car_drain_budget_ms)`, at most 120 s), counted from the last frame heard.  Before, it polled until the 240 s lost-peer watchdog (#472, N3JXB-KG9NI). | `fsm_connected_carousel`, `car_peer_ending`, `car_peer_end_wait_ms`; TLA+ `specs/teardown` (`NoCut`, mutant `Mut_endsilence`) | only the callee's last frame is at stake, which the watchdog dropped too; a silent peer that sent no M_END is still left to the watchdog |
| LISTEN OFF in CONNECTED (draining) or DISCONNECTING still releases the radio with no drain and no DISCONNECT frame, and now says so (a WRN with the bytes dropped; reason `listen_off`).  In DISCONNECTING it ends through `notify_session_ended`, so the connection's addresses are cleared; an incoming CALL going pending clears them too (#473). | `fsm_connected_carousel`, `fsm_disconnecting`; `arq.c` (`cb_notify_pending`) | none on the air |
| The side a session reports in `CONNECTED` comes from the FSM (`notify_connected(we_called)`: `fsm_calling` true, `car_connect_callee` false), not from `src_addr`; the host's CONNECT source is kept apart (`g_connect_src`), and `arq_protocol_session_calls` builds both callsigns from the side (#483).  A call placed from DISCONNECTED clears the last incoming CALL's dialed callsign (`local_call`), so both ends rank retries from the same callsigns (#485). | `arq_fsm.c`, `arq.c`, `arq_protocol.c` | none on the air |
| `arq:call_max_s` (default 300 s, 0 none, at most 3600): once a call has spent that long in CALLING, no new CALL is keyed; the CALL on the air keeps its ACCEPT window.  A call held for a busy callee (S0, #677) can end at it with no CALL sent.  A host's `RETRIES 20` (BPQ32) no longer means about 8 minutes of CALLs (#476).  `RETRIES=n` and `CALLINT=n` are accepted as well as `RETRIES n` (#479). | `call_over_time` (CALLING); `arq_protocol.[ch]`; `tcp_interfaces.c` | a call that would have connected after 300 s fails (K7EK, Nov 3-6: 20 of 21 connects within 300 s, one at 321 s) |
| `arq:call_mfsk500` (default on): off, a caller wider than 500 Hz keys no 500 Hz MFSK CALLs; after the fast CALLs it alternates the floor and the control mode, as 1.9.24 did and as `ConnectCarrier.tla` checks with `Deep` FALSE.  A scanning callee never catches a 27 s CALL (no stay is that long, and `rx_inflight_call` does not hold a scanner on it). | `arq_call_carrier` | conn_bench, a callee that does not scan, 40 seeds: no connect at cliff -14..-16 dB (40/40 with it on), fade:-11 35/40 (40), fade:-13 15/40 (39); -13 dB and above unchanged |
| `arq:call_scanning` (default off): on, for a callee that scans, CALLs repeat on the control mode 5 and 7 s in turn after the last ends (plus the stagger), every 8th on the bandwidth's floor with the floor's interval before and after it, none of a wider caller's on the 500 Hz MFSK; `RETRIES/2` does not apply.  An MFSK-only caller: the floor and its full interval every time.  At least 15 repeats are allowed, unless the call ends earlier, `arq:call_max_s` included: at its default an MFSK-only caller gets 8 CALLs at BW2300, 5 at BW500 (#807).  An ACCEPT our decoders are on still holds the next CALL; one they miss is keyed over, until the floor CALL. | `arq_call_carrier`, `call_interval_s`; `ConnectCarrier.tla` (`ScanN`, mutant `Mut_scanrush`) | a path only the floor carries connects later: conn_bench, 40 seeds, CONNECT to connected, off -> on: cliff -9 and -13 dB 68 -> 108 s; fade -11 dB 40 -> 38 of 40, -13 dB 37 -> 19; cliff -14 and -16 dB 40 -> 0 of 40; a weak return path whose ACCEPT no decoder catches (asym -4/-9 dB) 30 -> 108 s; -6 dB and above unchanged |
| While ACCEPTING, a repeat of the CALL being answered sends `PENDING` again (`notify_pending_again`), which renews a scanning BPQ32's channel hold (six scan intervals per `PENDING`); another station's CALL sends nothing (#477). | `fsm_accepting` | other VARA hosts get one more `PENDING` per repeated CALL |
| A rung the SNR gates is never re-probed, tried or not (`reprobe_due`); a rung that delivered well stays exempt through `level_gated` (#475, VE4KLM-K7EK). | `reprobe_due` | a rung gated by a low SNR reading waits for the reading to rise |
| The end of a spell of listening for calls (`arq_fsm_dispatch_ends_listening`, now an `arq_listen_end_t`) flushes the MFSK call listeners (#492); one that ends with no session after it (`ARQ_LISTEN_ENDS_RELEASED`: LISTEN OFF, a scanner's hop) also flushes and unsyncs the DATAC16 control and payload decoders (#498).  A CALL partly heard before the hop is not answered on the next channel. | `arq_fsm.c`, `arq.c` (`listen_spells_ended`, `listen_releases`), `modem.c` (`unsync_req`) | a CALL straddling a LISTEN OFF on the same frequency is dropped, and the caller's next CALL (about 12 s later) is answered |
| The DISCONNECT's deferral (`disconnect_must_wait`, 0.5 s steps) counts its 10 s cap (`ARQ_CHANNEL_DEFER_MAX`) from the end of my own keydown: steps while I am keyed have a cap of their own (`ARQ_CHANNEL_DEFER_KEYED_MAX`, 32 s, for a `TX_COMPLETE` that never comes), and `TX_COMPLETE` in DISCONNECTING resets the count.  Before, a 27 s floor round used up the 10 s and the DISCONNECT keyed 22 ms after it, over the peer's ACK (#500, NW8L). | `disconnect_must_wait`, `fsm_disconnecting`; `arq_protocol.h` | none known: it restores what `specs/turns` (`DISC`) already assumes, a DISCONNECT clear of the peer's slots |
| The busy detector stays muted through DISCONNECTING as in CONNECTED (`arq_link_has_peer`), so a teardown's listen-before-talk reads the decoders (#487).  `BUSYDETECT ON\|OFF` switches it while running; `BUSYRESEED ON\|OFF` (ini `busy_reseed_on_hop`, default off) takes a new noise floor at each scan hop (#490). | `modem.c`, `arq.c`; `tcp_interfaces.c` | no `BUSY ON` for a third station during a teardown (a callee's can last 180 s); a re-seed on a channel already carrying a signal wider than about 1.8 kHz misses it until it stops |
| A station message, `PACKET_TYPE_STATION` 0x07 (the HERMES beacon), is sent on the mode the host asks for (DATAC16, MFSK or MFSK500, which every listening Mercury decodes) and delivered from any decoder at its own frame size, after the channel is heard clear (`arq_channel_heard`).  Older releases drop the type (#480). | `framer.h`, `modem.c`, `arq.c`; `host/api_host.c` | the broadcast RX ring holds `[u16 length][frame]` records now |

## 22. After 1.9.23 (#493 to #548)

No connect, poll or data frame changed: 1.9.23 and this release connect both
ways (Go harness, each as station A and B).  #545, #547 and #548 changed
rules that are updated where they stand (`snr_ema` in §2.1, E2, TA8, the
silence row of the rules table); they are listed here too.

| Change | Where | Risks |
|---|---|---|
| After a host DISCONNECT, `DISCONNECTED` goes to the host when the session has closed, as VARA does, not at once; with no session up it is still at once, and an `ABORT`'s immediate answer is the session's only `DISCONNECTED` (#493). | `arq.c` (`cb_notify_disconnected`), `tcp_interfaces.c` | a host that waits for `DISCONNECTED` before its next command waits out the teardown (the drain and the DISCONNECT exchange) |
| A round M asks about (REQ) is scored as the frames the REQ names (`req_n`, through `rx_score`), not raised to a stale `poll_n` (#504, NW8L: one lost frame scored as eight took QAM16C2 out).  After receiving data, S with data sent or waiting and replies on DATAC16 scores only the first REQ for that round. If M fell back to a positive rung S neither listened on nor requested, S updates an existing positive fallback instead of scoring a loss there. A "done" poll (n = 0) keeps the old size negative, so neither tail-lost raise uses it (`asked_n` for every other reader, #511).  A round whose tail is lost is scored as no more than fits between the end of my keydown and the end of the round (`s_round_fit`, `rx_round_size`, #517); a round M carried with its poll (`ANC_BOTH`) keeps its declared size, and M scores S's round the same way (#526). | `rx_measure`, `rx_score`, `rx_round_size`, `s_round_fit`, `send_poll_ex`, `s_on_data` | the cap can only lower a raise, never below `seen + left`; frames lost at a round's head still count (the round's time bounds what M sent) |
| M listens for S's carrier through the first answer slot of each floor poll it logged with continuation slots (`m_watch`, every `WATCH_MS` 1 s, CAR_T_W on M); a slot with no carrier sensed since it opened frees that poll's continuation slots, and a held keydown is tried again (#510, NW8L: 97 s held for two polls S never heard). | `m_watch`, `m_try`; TLA+ `specs/turns` (`MWatch`, its residual risk in the README) | carrier sense that misses S's keydown frees slots S then uses: an overlap; `MWatch` bounds when that can happen |
| While ACCEPTING, a DISCONNECT for the call being answered (same `session_id`) ends it as a host DISCONNECT would: `CANCELPENDING`, `DISCONNECTED`, back to listening; in the accept fallback (LISTENING keyed to the caller's session) it ends that too (`end_accept_fallback`).  Another session's DISCONNECT is ignored (#508). | `fsm_accepting`, `fsm_listening` | none on the air: no reply is sent |
| `ABORT` sends one DISCONNECT and lets go, from a live session and during a teardown (`abort_teardown`, #514).  The callee's goes in its next slot or, if none comes by `abort_key_by` (15 s after the `ABORT`, less the frame and 1 s), out of turn on a channel provably clear (`channel_provably_clear`: the openings nothing senses past -- a PSK round the keydown asked for and a short control frame where the peer may open with one, `car_unsensed_round_ms`, #628 and #629 reviews; the slots it asked for over, `car_answer_due_ms`; the end of a keydown of the caller's whose decoded frame said more of it follows, sensed or not, `car_peer_keydown_until` (on air at the floor, 2026-12-17: the first of two MFSK frames decoded, the second raised no sync, and the DISCONNECT keyed 5.9 s into it); and one whole keydown of the peer's gone by since its own keydown's end, #662: the stale lock was the *previous* round's, and the peer's next, unsensed round had already begun -- `car_peer_keydown_max_ms`), held for two of the peer's keydowns counted from that end (`defer_count`, a `uint8_t`, 132 steps at 2500 Hz), but by a reservation alone (a caught preamble, a NAV header; no live sync) for one, as the carousel's own keydowns (`reservation_outlasted`; on air, KG9NI 2026-12-20 23:06Z: 64 s busy with the caller gone, the DISCONNECT given up unsent); the caller's deferral waits out a keydown it hears past the 10 s cap, up to `ARQ_ABORT_HEARD_MAX` (30 s), instead of keying over it (#531). | `abort_teardown`, `abort_key_by`, `channel_provably_clear`, `channel_clear_at`, `disconnect_must_wait`, `car_io_end`; TLA+ `specs/teardown` (`SessionTeardown_abort`, `_abort_lossy`; mutants `Mut_abortnow`, `Mut_abortsilent`, `Mut_aborttwice`), `specs/turns/AbortKey.tla` (the idle-timer keydown `m2`, the blind bound; mutants `Mut_pskblind`, `Mut_pskcblind`, `Mut_stalesync`; missed bursts `AbortMiss`, mutant `Mut_nodecode`; a reservation alone `AbortRes`, mutant `Mut_researly`) | a callee's out-of-turn DISCONNECT on a channel that reads clear while the caller is keyed but unheard; it is one frame, not retried.  At 0 dB the sweep's worst tell-time is 33.3 s (was 29.6, and lost), every caller told, none keyed over (`test_car_callee_abort_sweep_clean_at_every_snr`: -2 to +15 dB, worst 35.5 s at +12 dB; `test_car_callee_abort_waits_out_a_keydown_it_decoded_a_frame_of`; keydowns missed whole, `test_car_callee_abort_missed_bursts_never_over_a_seen_keydown`) |
| The next CALL after a repeat on the control mode is due one call interval of the carrier the ACCEPT may come back on (`call_answer_carrier`): 24 s, 37.5 s at BW500, not 8 s; the first CALL, floor CALLs and a host's `CALLINT` are unchanged (#536, KG9NI-K7EK: 5 of 6 floor ACCEPTs keyed over). | `call_interval_s`; TLA+ `specs/connect` (`ConnectCarrier_sense`, mutant `Mut_fastiv`) | where the fast CALLs never get through, +16 s before the first floor CALL (F = 2), +48 s (F = 4) |
| M takes itself deaf to the control mode (`CAR_DEAF_LOSS`) on repeated misses while S is still heard (within `SILENT_MS`), below -3 dB or, at BW500, also above the gate (see `ctl_deaf` for the recent DATAC16 exception and the separate third-ask return probe outside BW500); S's control then goes on MFSK.  An unanswered short opening gets one longer slot, not a series (see `ctl_deaf`). Otherwise LOSS ends after `LOSS_HOLD_MS` (60 s, CAR_T_F on M) or outside BW500 on a reading of -3 dB or more (#538, KG9NI-K7EK on 40 m: a third of S's DATAC16 decoded, its ack and DISCONNECTs lost). | `ctl_deaf_on_asks`, `ctl_loss_expired`; TLA+ `specs/ctldeaf` (`CtlDeaf`; mutants `Mut_nohold`, `Mut_fellback`, `Mut_snrgate`, `Mut_earlyclear`, `Mut_noopen`, `Mut_bulk`, `Mut_recheck`, `Mut_sticky`, `Mut_otherloss`) | S's control on the slower mode for up to 60 s after the losses stop; after #545 the set and expiry read `snr_ema` while the clear reads another estimate (a follow-up will make them one) |
| The rung estimate prefers the data frames' readings: a control-mode reading does not move `snr_ema` while a data frame came within `CTL_READING_DATA_MS` (120 s); the first data frame after that sets it to its own reading when more than `SNR_GATE_DB / 2` above (#545, §2.1). | `car_on_frame`, `peer_data_heard` | a control mode that reads right while the data frames read low (not seen) would hold the estimate low |
| The lost-peer watchdog ends the session at `car_lost_at`: the 240 s mark, or on the caller the end of the answer slot of a keydown of its own that ended by the mark and is unanswered (#547, E2, TA8); on the caller the mark is no earlier than `car_recover_by_ms`, the time by which its silence has moved its control to the floor and a floor poll has reached the callee, and on the callee no earlier than its own `car_recover_by_ms` (#623). | `car_lost_at`, `car_recover_by_ms`, FSM deadline | a session to a vanished peer lasts at most one answer slot longer, and on the caller up to `SILENT_MS + S_FALLBACK_MS` plus two floor exchanges and a poll after the last frame heard: idle 336 s at 2300 Hz, 402 s at BW500, 481 s with `silence_fallback_s` 230 and 588 s with 300 (240 s before, the floor never tried); data in flight 331 s; BW500 with `silence_fallback_s` 230, 532 s (sim, every frame lost; 237-276 s before); on the callee up to `SILENT_MS` plus two floor exchanges and a poll after its last keydown: 249 s at 2300 Hz, 316 s at BW500, 299 s with `silence_fallback_s` 200, 396 s at BW500 with 230 (235 s before) |
| S, at the floor it asked for (pattern-capable peer), stays there when the round does not come instead of going back to `s_prev_lv`: first only while it reads M below the control mode (#548), now whatever it reads.  An M that has the poll goes on sending floor rounds, which nothing else of S's decodes in a session; one that never had it asks again on its control.  The round is still scored lost: unscored, S went on asking for the floor on a channel at 0 dB (sim, BW500, `cliff:0:0.2`, seed 153: 1740 s, against 662 s).  On air, N3JXB-1 -> K7EK, 24 Dec 2026, M read at -5.9 dB: S left 9 s into M's second floor round and missed that one, the next and the one after. | `car_on_time` (CAR_T_W on S); TLA+ `specs/rungs/FloorFallback.tla` (`WastedF`, at most 2 rounds sent where S does not listen at any `FS`; up to 7 before), `FloorSilence.tla` (the round timer may stay) | S stays on the floor until a poll of its own names another rung |
| While calling, a `BITRATE` line at least every 20 s (#539); while answering, `PENDING` again every 20 s (#543), so a scanning host keeps the channel. | `arq.c`, `arq_tnc.c`, `tcp_interfaces.c` | none on the air |
| A DISCONNECT that is never retried (ABORT's, or the one a quiet peer gets) goes twice, back to back in one keydown, on the control mode to a peer that hears that mode below -3 dB as it last reported (`car_peer_hears_ctl_marginal`: `peer_hears_me_db`, else its report, below `CTL_LOSS_OFF_DB`); once otherwise, and once on the floor.  The callee's ABORTed one, keyed out of turn, sends one copy when held a deferral step past its key-by time: the time `abort_key_by` set, kept in `abort_key_by_ms`, since each hold moves `teardown_deadline_ms` a step on.  A lost link's keeps both copies, with no scan to fit before.  `abort_key_by`, `abort_fallback` and the caller's answer wait count both copies (on air, 2026-11-15: K7EK's ABORT DISCONNECT to KG9NI at -8 to -9 dB, VE4KLM's to K7EK at -3 to -9 dB, both lost, the peer to its 240 s watchdog). | `unretried_disconnect_copies`, `send_disconnect_frames`; `tests/sim/test_carousel_sim.c` (`test_car_ctl_loss_callee_abort_tells_the_caller` 25 to 28 of 30, `test_car_ctl_loss_caller_abort_tells_the_callee` 17 to 21 of 30, `test_car_callee_abort_held_past_key_by_sends_one_copy`) | 3.7 s more keydown; to a peer that decodes the first copy, its answer can key over the second, and a caller then waits out its retry interval |
| A caller whose application hangs up while it owes the callee an ack (`car_owes_ack`, now on either end: data of the callee's delivered that no poll of its own has acknowledged) acks first, then keys its DISCONNECT.  Its ack is the DONE it already planned, sent at once (no `APP_GRACE_MS` wait for an application that has gone) as poll type 3 (M_END, `hung_up` on M), and its slot is closed as it goes: the callee, reading M_END from the caller, keeps no slot (`anc.on = false`), and the DISCONNECT goes once the ack is off the air (`car_keyed`, so the teardown does not take the ack's `TX_COMPLETE` for its own).  Before, the DISCONNECT went inside the ack's grace and the callee logged "N bytes of ours unconfirmed" with every byte delivered (#585). | `car_owes_ack`, `car_wish_end` (caller), `m_key_plan` (`KD_DONE`), `car_on_tx_done`, `s_on_ctl`; `fsm_connected_carousel` (`APP_DISCONNECT`, the drain's end); TLA+ `specs/teardown` (`SWord`, `MAck`, `SConfirmed`, mutant `Mut_mackless`) | one more control keydown where the caller hangs up on the callee's last data: `conn_bench` (30 seeds) hang-up to both ends idle, cliff:10/0/-5 and fade:8:1 6.1 -> 11.7 s, the floor (cliff:-10) 15.8 -> 31.2 s, nvis 38.0 -> 41.0 s; false warnings 30/30 -> 0/30 (nvis 28/30 -> 13/30, the rest acks lost on the channel); no failures or collisions.  At the floor the caller's DISCONNECTED comes at 31.2 s, past a Winlink client's 30 s; the drain is over at 14.2 s (30 of 30 seeds), so the client's second DISCONNECT finds the teardown under way and lets it carry on, the ack already gone (`test_car_caller_hangup_at_floor_survives_second_disconnect`).  A callee before this reads type 3 from the caller as an ordinary ack and may answer it with data its application wrote after it: that answer can meet the DISCONNECT, which then retries. |
| The answer slot the caller keeps clear after its DISCONNECT (`car_log_disconnect`) is sized for the answer the callee will key: on the control mode, or the floor when my last frames told it I am deaf to the control mode (`s_ctl_for`, as a poll's slot).  It was the longest control answer there is (`s_ctl_ms`), the floor frame: at 500 Hz 26.6 s of MFSK, which held a lost DISCONNECT's retry 30 s after it, past BPQ32's ABORT 30.8-33 s after its DISCONNECT, so it never went (on air, KG9NI and K7EK, 40 m, 2026-11-16 18:32, 2026-11-17 01:02 and 16:55: the callee to its 240 s watchdog each time).  Another keydown of mine that ends in the teardown, before the DISCONNECT is out (an ABORT's cut round), keeps the floor-sized slot (`car_log_ctl`): the callee may answer that round on the floor. | `car_log_disconnect`, `car_log_ctl`, `fsm_disconnecting`; `tests/sim/test_carousel_sim.c` (`test_car_lost_disconnect_retried_before_the_hosts_abort`: at 500 Hz no retry before the ABORT in 12 of 12 seeds, now at 11.2 s; 2300 Hz from 21 s to 11.2 s); integration `TestMercuryARQAbortCutsTheFloorRound` | a callee that still takes me for deaf after my bit has cleared answers on the floor, and my retry can key over it: the same assumption a poll's slot makes |
| A callee answering a CALL (ACCEPTING) that hears its caller CALL in another session (a session id per CONNECT: the caller CONNECTed again) answers the new one, fresh, through LISTENING, as a connected callee does (`fsm_connected`); the old session's seed is dropped, PENDING goes again, no CANCELPENDING.  Before, it ignored that CALL and answered the dead session until its ACCEPTs ran out (on air: K7EK <- N3JXB, 2026-11-18 06:06, three CALLs ignored, 3 min).  Not while the host's LISTEN OFF waits out the grace period, nor a CALL decoded too late -- a stale frame is not a redial (on air, KG9NI <- K7EK, 2026-11-17 21:19, an old session's CALL surfacing after the new CONNECT, answered, cost the attempt) -- nor while its ACCEPT of the one it answers could still be answered: the caller may have taken it and its first frames could be on their way.  The caller's next CALL, outside that window, gets the switch.  Another station's CALL is still ignored. | `fsm_accepting`; `tests/datalink_arq/test_arq_fsm.c` (`test_accepting_same_caller_new_session_is_answered`, `test_accepting_new_session_call_in_accept_window_is_ignored`, `test_accepting_new_session_call_decoded_too_late_is_ignored`, `test_accepting_new_session_waits_for_deferred_listen_off`); TLA+ `specs/connect` (`Mut_ignorenewer` violates `NoDeafRedial`, `Mut_staletake` violates `NoDeadAnswer`) | a new session's CALL inside the ACCEPT's answer window waits for the caller's next one (about one call interval); one of an earlier session decoded late no longer takes the callee off the live session |

---

## 23. Mercury 2.0 (mercuryv2)

Since 1.9.25.  Up to #673 (1.9.26) no connect, poll or data frame changed: 1.9.25 and
1.9.26 connect both ways (Go harness, each as station A and B).  1.9.27 is connect
minor 3 (#628: PSK3 at rung 2, and #629's short control frame), so it refuses
1.9.26 and older both ways and logs both minors (#693, #696).  2.0 wraps the connect
minor to 0 (the two bits ran out at 3), so it refuses 1.9.21-1.9.27 both ways; 1.9.20,
also minor 0, is the one release it cannot tell apart.  With `[crypto] mode =
off` (#410, the default) it sends what a build without encryption sends, on the air
and to the host.  The teardown and
connect changes of the same release are in the TLA+ READMEs: #648 and #665 in
`specs/teardown`, #657 in `specs/notices`, #658 in `specs/connect`.  #646 (the
watchdog cuts the keydown) and #673 (a stale ACCEPT's DISCONNECT waits one reply
guard) change only when a frame goes, which those models leave untimed.

| Change | Where | Risks |
|---|---|---|
| On the rung it already chose, a poll for a small answer is lowered to the frames the hinted bytes need (never raised, so a rung still earning its way up keeps its smaller poll; a large or unknown backlog is unchanged).  Before, a lost poll for 7 DATAC3 frames held the caller 30.5 s through the empty slot, and BPQ32's ABORT dropped the 47-byte goodbye (on air, N3JXB to K7EK, 2026-11-19) (#641). | `short_rung`; `specs/rungs/README.md` | a hint that undercounts the backlog asks for too few frames; the rest goes in the next round |
| The callee's backlog hint, sent in answer to a round of the caller's that carried no poll, leaves out the blocks its last round covered (`round_sent >= need`), when it also has bytes not yet in a block: the caller took its turn, so it has most likely had them, and only a poll retires them.  Before, an 86-byte banner made a 3-byte message a medium backlog; the caller asked for 7 DATAC3 frames, the one sent was lost, and it waited 30.5 s (on air, KG9NI to K7EK, 2026-12-18). | `my_backlog`; `tests/sim/test_car_poll_size.c`; `specs/rungs/HintSize.tla` | a caller that took its turn on its quantum, missing some of them, gets a hint too small: the rest goes in the next round |
| A small message (at most `BL_SMALL_BYTES`) on a rung delivering under 60 % is priced without the loss margin, so it can drop to a rung where it fits in one frame.  Before, a 3-byte BBS command was polled for on a failing DATAC1 and decoded 4 s after BPQ32 had hung up (on air, 2026-11-19) (#642). | `short_rung`; `tests/sim/test_car_short_msg.c`; `specs/rungs/README.md` | without the condition (every small message) NVIS was up to 13 % slower: on a rung that still delivers, the margin's second frame carries the message |
| `choose_level` does not probe above the best rung while that rung has delivered nothing (`sent - lost < 0.5`): the optimistic prior of a rung with one frame sent and lost is 0.50, which met `PROBE_UP_DELIVERY` (on air, KG9NI to K7EK, 2026-11-23: a lost DATAC3 round followed by a poll for DATAC1 at 3 dB) (#656). | `choose_level` | none seen: a rung that has delivered something still climbs on its first round |
| Each pattern window (ACK, BREAK) is rotated by the peer's carrier offset as its last MFSK frame of this session measured it (`get_freq_offset`; CRC-seeded frames only, not a monitor decoder), so a peer past the detector's ±90 Hz, whose frames still decode to ±100 Hz, has its patterns heard; the offset goes back to nominal when a session's seed is set or dropped.  Same search width and hypotheses: false-alarm rate and CPU unchanged (#661). | `mfsk_pattern_set_rx_offset` (`modem_mfsk.c`), `note_peer_pattern_offset`, `modem_apply_crc_seed` (`modem.c`) | an offset measured on a frame decoded off its true offset moves the search the wrong way until the next frame |
| Both ends accept a pattern 200 ms sooner (`PAT_LATE_END_MS`): the sender of a round dates its keydown's end at `TX_COMPLETE`, after the audio left the air by its playback latency, while the station answering dates it from the decode, so a pattern keyed exactly on time was discarded as early.  The earliest pattern taken is 1.25 s after a keydown, still above the 1.2 s spurious BREAK that `car_explore` injects; the upper bounds are unchanged; the sim learns `CAR_TXEND_LATE_MS` (#663). | `pattern_in_time`; `specs/turns/README.md` | a spurious pattern 1.25-1.45 s after a keydown is now taken |
| S's fallback when the round it asked for on a new rung never comes (CAR_T_W, "no round on lv") goes back to `s_prev_lv` as before, but on a rung never tried that the SNR gives room to spare (not `level_marginal`) the lost round is scored when M's next keydown is answered (`s_settle_probe`), not at once.  A REQ about the round S had already answered (`req_mk == rx_mk`) says M never had the poll: the rung stays untried and the next poll may ask for it again.  Anything else scores it lost, as the fallback did; a REQ naming that round scores it itself.  On air (sBitx bench, 12 dB, 2026-11-25) a lost DATAC16 poll scored DATAC17 0 of 1 for the session, and 8 KB went on DATAC1 (file phase 218 s against 76 s); the sim replays it (`car_explore replay 0 7`, `cliff:10`, UUCP-like `CAR_SCRIPT`): 120 s -> 96 s. | `s_settle_probe`, called from `s_answer` and `s_answer_both`; the hold in `car_on_time` (CAR_T_W); `tests/sim/test_car_probe_up.c`; `specs/rungs/README.md` | a lost poll for a rung that does not carry costs one more probe exchange; near a rung's threshold, where that is the likely case, the score is taken at once as before (sim matrix, 17 channels x 3 traffics x 30 seeds: geo-mean 1.000 against mercuryv2) |
| S's fallback deadline for a round on a new rung (CAR_T_W, armed at the end of the poll that asked for it) allows one frame more than it asked for, as M's `round_n` sends when the rest of its data fits in that frame (up to the peer's keydown cap).  Sized as asked, the fallback fired 1.2 s before the end of a two-frame answer to a one-frame probe, S rebound under it and scored the rung dead (sim, `cliff:12`, UUCP-like script). | the `s_asked_new` arm in `car_on_tx_done` | a round that never comes is given up one frame later (a few seconds); S keys nothing at the fallback, so the turn models' no-overlap does not depend on it |
| A callee whose DISCONNECT its caller never heard lingers (S8): its seed kept 60 s, each poll of the caller's heard (at most two) answered with the DISCONNECT again in that poll's response slot, where it fits, the scanning host held meanwhile.  On air (K7EK, 2026-11-26/27) callers that missed the callee's ABORT DISCONNECT polled 70 s to 4 min, the callee's decoders unable to read them without the seed.  Integration test: the caller told 14 s after it heard the callee again (on mercuryv2: not in 2 min). | `end_unanswered`, `linger_heard` (`arq_fsm.c`), `car_linger_slot`, `linger_hold` (`arq.c`); `specs/turns`, `specs/teardown` | a caller that never answers holds a scanning callee's host up to 60 s more; broadcast frames on the payload modes are not decoded meanwhile (the seed) |
| A CALL waits while the station it calls is taking another caller (S0, `call_held_for_rival`, #677): on air (KG9NI calling K7EK, 2026-11-26) KG9NI decoded N3JXB's CALLs to K7EK and then keyed 13.5 s and 27 s MFSK CALLs over their session for 3 minutes.  The hold's release is spread per call, so callers that heard the same exchange do not key together; a third station's repeated CALLs do not extend it; no frame of ours renews it; it ends `ARQ_CALL_RIVAL_MAX_MS` into the call at the latest, `call_max_s = 0` included (`specs/connect/CallHold.tla`).  The first CALL is TIMER_RETRY's, so it waits as the others do. | `call_held_for_rival`, `arq_protocol_rival_heard`, `fsm_disconnected` (APP_CONNECT) | the callee never heard the other caller: up to 210 s lost; a third station calling the callee's secondary callsign is not recognised |
| A start misread low at the connect no longer holds the session down.  Before anything is measured, `choose_level` starts on the higher of the connect's rung and the one the reading would start a session on (the lower of `snr_last` and `snr_ema`, as `fall_level`), never lower than the connect's; and an ack names a short rung up to where the reading, less `SNR_GATE_DB`, would start one (`s_idle_rung`), not only up to the rung M's rounds last came on.  On air (sBitx bench, 2026-11-25) a CALL decoded at -2.6 dB on a 12-17 dB link started the session on MFSK2K and UUCP's short messages stayed there 80 s, the acks naming nothing.  Sim, the start misread (`step:-2.6:15:1`, UUCP-like script, 20 seeds): 109 -> 96 s; `step:-2.6:6:1` 152 -> 135 s; the matrix (17 channels x 5 traffics x 30 seeds) 1.000. | `choose_level` (nothing measured), `s_idle_rung`; `tests/sim/test_car_probe_up.c`; `specs/rungs/README.md` | a reading taken on a fade's peak lifts too high: the gate's margin on the ack's rung (without it, fade:0 chat +8 %), the lower reading on the start; not while the control goes on the floor (`ctl_on_floor`) |
| A DISCONNECT to a peer silent `ARQ_CAR_PEER_QUIET_MS` waits out the answer slot of each keydown of mine the peer has not been heard to finish (`car_answer_due_ms`, a guard after it), and still no continuation slot.  Silent is only what I hear: on a one-way path the callee answers every keydown, and the one unretried DISCONNECT went over that answer (on air, VE4KLM -> K7EK, 2026-11-28 19:01Z: keyed 0.8 s before K7EK's answer to its poll ended; K7EK held the session to its watchdog, 3 min 45 s on).  Sim (#695 review, one-way path, carrier sense off): 4-107 of 300 sessions a point keyed over the answer before, 0 after. | `car_disconnect_must_wait`; TLA+ `specs/turns` (`QUIET`, `NoOverlapAnswer`; mutant `Mut_quietany`) | up to the rest of one answer slot more before the DISCONNECT; it may still go over a continuation of a callee sending data the caller has not heard (`CarouselTurns_quietcont.cfg`), which then ends on its watchdog as before |
| A receiver does not probe a rung above its best measured one when the rung is within half the gate of its threshold (`snr_ema < level_min_db + SNR_GATE_DB / 2`) and the message it is asking for is short (`<= BL_SMALL_BYTES`): the peer's backlog as its frames said, or, with nothing said (`BL_NONE`), its last message's size (`peer_next_guess`).  A large backlog said (`BL_LARGE`) is not guessed short.  It asks on the best rung instead.  This holds for S's polls (`rx_next`) and for M's that ask for S's data (`m_start_recv`, `offer_both`).  From the floor (nothing above it measured) the probe stays.  On air (sBitx bench, 2026-11-25, UUCP at 9-17 dB) short replies were asked on QAM16C2 at 12 dB and lost, 30-40 s each, in 6 sessions of 16. | `no_marginal_probe` (`s_probe_want` for S, `m_peer_expect` for M); `best_level` (choose_level's argmax); `tests/sim/test_car_short_msg.c`; `specs/rungs/README.md` | the size is a guess when the peer has said nothing: after UUCP's short commands comes a file, and that file may then go one rung lower than a probe would have reached.  Sim matrix (17 channels x 5 traffics x 30 seeds, UUCP 2 kB and 8 kB) against mercuryv2 e845be23: geo-mean 0.999, every cell within 3 %, no new failure.  The larger gains first measured (UUCP-like cliff:12 -25 %) came from guessing a peer that had said `BL_LARGE` short, i.e. from skipping a one-frame probe before a file; that is not this rule (review of #667) |
| `arq:answer_bw500` (default on): off, a CALL for a new session that advertises 500 Hz is not answered, for a station that takes only wide sessions (the US ACDS segments; K7EK, #728).  A CALL on the 500 Hz MFSK is not answered either, whatever its bandwidth token (`refuses_narrow_carrier`; its ACCEPT would make MFSK500 the session's floor): a repeat there of a session being answered holds the scanner and gets no ACCEPT, and the caller's CALLs on the other carriers are answered.  Our own call at BW2300 or BW2750 ends when the ACCEPT says 500 Hz (`fsm_calling`; K7EK -> KG9NI, 2026-12-19 16:35Z); one DISCONNECT, a reply guard later and on the control mode, frees the callee, and the host is told when it is out.  One made at BW500 connects, and a host's own BW500 still answers a wide CALL at 500 Hz.  The check is in the FSM, not in `arq_handle_incoming_connect_frame`: `fsm_connected` and `fsm_disconnecting` end the session a redialling peer left, then pass its CALL to LISTENING, which refuses it; `fsm_accepting`, switching to its caller's redial at 500 Hz, ends the answer as a call without a session (`CANCELPENDING`, the session bandwidth cleared) and does not answer it.  A repeat of a session already answered is exempt (`same_session`; unreachable while the setting is ini-only).  `specs/connect/ConnectHandshake.tla`: `NarrowOff`; `Mut_narrowinarq` (the check in arq.c) breaks `NoDeafRedial`, `Mut_narrowanswer` breaks `NarrowOff`. | `refuses_narrow`, `refuses_narrow_carrier`, `fsm_listening`, `fsm_accepting`, `fsm_calling` | the refused caller keeps calling until its call ends (no refusal frame); a callee whose 500 Hz ACCEPT we refuse holds its scanner until its ACCEPTs run out if it misses our one DISCONNECT; a wide caller heard only on MFSK500 does not connect; a wide caller that hears its CALLs holds its own for up to ~210 s (`call_held_for_rival`), for a call the callee will never take; a scanning host is held for the CALL's length plus 2 s (`arrival_hold`) |
| A receiver that hears the sender below the control mode listens at the floor after its last ack, and the sender, on that ack, sends its next round there.  The ack carries `ctl_deaf`, so the sender's next poll goes on MFSK (`ctl_on_floor`), and `s_idle_rung` names the floor by naming nothing, but `send_poll_ex` rebound the decoder only for a rung named above 0: it stayed on the rung of the receiver's last poll, which heard none of those polls until the `S_FALLBACK_MS` fallback.  On air, 2026-12-04: VE4KLM after K7EK's forward (23:09Z) missed four MFSK polls in 85 s, and BPQ32 aborted the session before its 3-byte reply went; KG9NI (19:57Z) missed two in 90 s.  The sender, taking an ack's rung only above 0, kept its own, so a message written after the ack went where the receiver no longer listened (sim, `stepa:-5:-8:T:15`, 47 bytes 28 s after the ack: 16.7 s before, 41.3 s with the receiver's half alone, 20.6 s with both; the receiver's reply 99.4 s before, 55.0 s after). | `send_poll_ex` (an ack, `!master`, `io.pattern`, `ctl_deaf`), `m_on_ctl` (an ack naming nothing, `peer_ctl_deaf`); `specs/rungs` (`FloorFallback_Deaf`, `Mut_deafack*`); `tests/sim/test_car_deaf_ack.c`, `test_carousel_sim.c` (`test_car_deaf_ack_*`) | an ack that is lost leaves the sender on its rung: its next round is not heard, and it falls back to the floor after it (`WastedAck` 1).  A sender with this change and a receiver without it: the receiver stays on its rung while the sender's next round goes on the floor, until the receiver's silence fallback |
| The MFSK SNR reading takes its noise from the median of each stream's own off-tone bins (the strongest tone and its two neighbours left out), not from the bins outside every stream's band; `MFSK_SNR_CAL_DB` -1.3 -> -1.05 keeps the 1 kHz floor's readings where they were.  The 2 kHz geometry's outside bins lie below 470 Hz and above 2470 Hz, past a radio's SSB filter: MFSK2K read 6.6-7.3 dB over DATAC16 at K7EK and KG9NI, 12.3 dB under at VE4KLM.  On air (PU2UIT-4 <-> PU2UIT-7, 2026-12-06, the same frames decoded by both builds) **MFSK2K reads 3.2-3.3 dB lower than before** and lands on DATAC16's scale (+0.1 and +0.2 dB against the mean of the DATAC16 bursts either side, median of 7 rounds each way; single rounds -4.6 to +4.6 dB); DATAC16 and the decode are unchanged.  Field logs from before and after this change differ by that much on MFSK2K.  Real-modem Watterson harness (2 kB, seeds 1-6, CCIR Moderate 0 dB, Poor -3 and +3 dB): session time 0.92 of trunk, all 36 transfers intact. | `mfsk_decode_at`, `MFSK_SNR_MEDIAN`, `MFSK_SNR_CAL_DB`; `tests/modem/test_mfsk_modem.c` (`test_mfsk_modem_snr_reads_the_channel_at_every_geometry`) | `CTL_DEAF_ON_DB` and `ARQ_SNR_MIN_MFSK_W2_DB` (true S/N) now see the MFSK2K frames the old reading lifted above them: on air a single -7.9 dB MFSK2K frame after a lost round put control on the floor, back on the next MFSK frame 43 s later.  The low reading at VE4KLM (something at the passband edges) is not reproduced on the bench; his logs after a release will tell. |
| A callee's teardown with retries (the host hung up while the caller was still heard) ends once the caller has been silent `ARQ_CAR_PEER_QUIET_MS` (120 s), the rule that ends the drain and starts a quiet teardown, not at the end wait's 180 s: its DISCONNECT out, it finalizes (`Disconnect finalized (timeout: nothing from the caller in N s, gone)`, then the linger as before); not out yet, it goes once, out of turn on a clear channel, as the watchdog's does.  The caller's frames and patterns heard during the teardown count as heard (`car_last_rx_ms`), and the carousel's timer wakes at that moment (`callee_quiet_end_at`).  On air (K7EK -> VE4KLM, 5 Dec 2026) the drain gave up 53 s after K7EK's last frame, the DISCONNECT went in a slot, and VE4KLM then waited the whole 180 s for a caller gone since before it: its host heard DISCONNECTED 5.5 min after its own DISCONNECT. | `callee_quiet_end_at`, `fsm_disconnecting` (callee ending, `ARQ_EV_TIMER_CAROUSEL`), `arq_fsm_dispatch`'s deadline; `test_car_callee_teardown_ends_on_a_quiet_caller` (was 256 s from the caller's last frame) | a caller still keying but unheard for 120 s gets no further DISCONNECT from this end and ends on its own watchdog, as it would have after the 180 s; `specs/teardown` models it (`SGiveUp`, `SQuietKey`; mutants `Mut_quietheard`, `Mut_quietunkeyed`) |
| A callee that has heard the caller's M_END ack (no slot, its DISCONNECT follows) and then nothing for `ARQ_CAR_PEER_QUIET_MS` (120 s) ends as on a hang-up of its own with a quiet caller: one DISCONNECT, out of turn on a clear channel, no retries.  Any later frame of the caller's cancels it.  Before, a caller whose DISCONNECT was lost left the callee, its host and a scanner to the 240 s lost-peer watchdog (on air, K7EK -> KG9NI, 7 Dec 2026 09:04Z; K7EK's host ABORTed, so no retry came). | `car_caller_hung_up`, `fsm_connected_carousel`, `arq_fsm_dispatch`'s deadline; `test_car_callee_ends_when_the_callers_disconnect_is_lost` | a caller still retrying its DISCONNECT unheard for 120 s gets one DISCONNECT from this end instead of its answer; `specs/teardown` has the same transition in `SQuietDisc` and `Lost`, time being abstract |
| After a connect on MFSK at a good SNR, the receiver's probe goes straight to the rung its reading starts a session on, as after any connect, though its control is on the floor: `choose_level`'s direct climb is barred only where the peer's reading of me (the connect's included) is under `CTL_DEAF_OFF_DB` + `SNR_GATE_DB` (`climb_direct`).  An MFSK connect leaves both ends deaf by evidence (`CAR_DEAF_HARD`) whatever the SNR, as a scanning callee away for the fast CALLs makes it, and only an OFDM frame clears it; climbing one rung an exchange, on 13.6 s MFSK polls, the first came on the third.  On air (N3JXB → K7EK, 2026-12-04 20:49Z, the receiver reading 14–20 dB, the sender 7–11 dB) the 321-byte banner took 82 s and BPQ32, which drops a new user silent about 110 s (K7EK, 4003 sessions, no first line later than 114 s), hung up before the user's first line.  Sim (`test_car_mfsk_connect_logon_inside_bpq_idle`): banner 82.6 → 35.0 s, the line 96.9 → 49.3 s; `carousel_bench` with `CAR_MFSK_CONNECT`, 14 channels × 3 traffic scripts × 20 seeds: 40–55 % faster from 3 dB up, unchanged with the way back at −5 dB; the regression matrix of normal connects unchanged.  A rung that brings nothing while the control is on the floor, and every rung above it, gets no direct probe and is not `best_level`'s pick on its prior alone until it delivers (`floor_barred`): under a Doppler spread, where the reading is good and no OFDM frame decodes, the probe went straight up again at every re-probe and the lost rung was asked again (Go harness, watterson ccir-flutter and itur-ld at 10 dB: logon 401–437 s against mercuryv2's 228–256 s; with the bar 263–277 s). | `climb_direct`, `floor_barred`, `floor_bar`, `choose_level`, `best_level`; `test_car_mfsk_connect_logon_inside_bpq_idle`, `test_car_mfsk_connect_doppler_one_probe_up`; `carousel_bench` `doppler:S`; `TestMercuryMFSKConnectLogon` (Go, `MERCURY_MFSK_CONNECT_BENCH=1`) | where the channel collapses just after the control leaves the floor (`step:15:-8:30`), 12–18 % slower, the silence fallback a normal connect pays there too; under a Doppler spread one lost probe, about one MFSK exchange (logon +30–40 s) over climbing a rung an exchange; on a good path a probe lost by chance (3 seeds of 20 at 3 % loss) climbs the rest a rung at a time, as mercuryv2 does, about +10 % on the mean |
| The caller's control to a control-deaf callee goes on the rung the callee's payload decoder is on, not on the floor: the rung its last poll or pattern put it on (the caller's `s_prev_lv`, unused there before), until the caller sends a round or a keydown of its goes unanswered.  Marked `CTL_FLOOR_MARK` as on the floor, which every receiver reads on any mode.  Before, a callee that asked for a rung could not hear the MFSK poll the caller sent once its turn quantum was spent (on air, K7EK -> KG9NI, 7 Dec 2026 20:28Z: the poll, then the rounds on the rungs it had left, all unheard at 10-13 dB). | `my_ctl_mode`, `put_ctl`, `m_key_plan`; `tests/sim/test_car_deaf_ack.c`; TLA+ `specs/rungs/DeafPoll` (mutants `Mut_dp_floor`, `Mut_dp_noreset`, `Mut_dp_noround`, `Mut_dp_pollonly`) | the caller's direction only.  `carousel_bench` MFSK connect, both ways, 100 seeds: `awgn:0.25` -52 %, `nvis` -26 %, `cliff:12` -11 %, `fade:5` -6 %, `doppler:12` +0.4 %; default connect unchanged |
| Rung 7 on BW2300 and BW2750: 64-QAM (QAM64C2, 1192 B in 2.37 s; QAM64C2W, 1150 B in 2.05 s: the burst, preamble and postamble included, and the table's ~0.45 s margin, held to the modem's own counts by `test_mode_table`), on QAM16C2's and QAM16C2W's carriers with the DVB-S2 rate-2/3 code.  `CAR_NLEVELS` 8; BW500 keeps rung 6 as its top (`ladder_top`; `LADDER_500[7]` is a filler), and a frame naming a level over the session's top is dropped.  Threshold 18 dB (QAM64C2W 18.5), 2 dB over the white-noise rule: under CCIR Poor the reading is 4-6 dB under Good's at the same channel S/N, and a lost 64-QAM probe costs ~13 s.  The start rung stays at most 6.  **Asked for only with `[arq] rung7` on (default off)**: off, the receiver's choice (`best_level`, the climbs and probes up in `choose_level`) stops at rung 6 (`rx_top`); the sender's cap stays the session's top (`cap_tx`), so a peer with it on is still sent rung 7, nothing on the wire changes, and a mixed pair works (`test_car_rung7`).  `MAX_PAYLOAD` and `BCAST_FILE_MAX_FRAME` 1192, so QAM64C2 also works as a listen and beacon mode.  `MODEM_POOL_MAX` 20. | `LADDER`, `LADDER_2750`, `LADDER_DEEP`, `LADDER_2750_DEEP`, `BW_TOP`, `ladder_top`, `decode_ctl`, `level_min_db`, `burst_gap_ms`, `rx_top`, `car_set_rung7`; `arq_mode_table`; `arq:rung7`; `MAX_PAYLOAD`; `ARQ_SNR_MIN_QAM64C2*_DB`; `modem/freedv` (`ofdm_mode.c`, the SNR maps); `specs/rungs` take the rung count as a parameter (`Rungs`) | needs a 2.0 peer: the level field already holds 7, but an older build drops the frame.  The 3-bit level fields are now full: a rung 8 needs a wire change.  Decoding on a Pi 4 (measured): 3-6 % of a core above the threshold, against 2-3 % on the 16-QAM rungs; 15.8 % on QAM64C2W 1 dB under its 90 % point (`docs/MODES.md`); listening costs the same.  The 200 ms burst gap is QAM16C2's; on 64-QAM 6-frame trains decode as the frames alone (`utils/burst_train_probe`, white noise 20 dB and CCIR Good ~24 dB).  Go harness, Watterson, 32 kB, time with `rung7` on against off: white noise 0.79, CCIR Good 0.80, CCIR Poor 1.04 (0.92-1.22 a cell; repeat noise ±8 %); 0.87 over the 24 cells |
| A round of three or more frames that loses more than half of them, some of it heard, sends the next round one rung lower, on that round alone; never to the floor, and only where the ladder would have stayed on the same rung.  That round is as long as the one lost (`poll_size_of`, within a keydown and the turn), not the one frame a rung not yet measured has earned: on air (PU2UIT-7 <- PU2UIT-4, 6985 kHz, 15 Dec 2026) every drop asked for one frame, and in three of four the next poll went straight back up.  The argmax decides again after it.  Before, the goodput average took several such rounds to leave a rung: on air (N3JXB <- K7EK, 80 m, 10 Dec 2026 05:42Z) DATAC1 was asked for three minutes while most of it was lost, then DATAC3 brought 6 of 7.  The frames lost before the last one heard are counted (`rx_round_size`, next row). | `rx_next`, `poll_size_of`; `tests/sim/test_car_drop_rung.c` | on a slow fade near the rung's threshold the lower rung is not needed once the fade is over: sim, fade:6:0.1, +3-4 %; the lower rung, once scored, can keep the link after the fade (Go harness, CCIR Good 3 dB, one run: 24 kB in 368 s against 252 s); a sender that starts its round late (a busy channel) makes the round's time look longer, so a short round can read as having lost its head |
| The frames a round lost before its last one heard are scored, in the rung's delivery, the loss estimate and the answer.  Before, a round whose last frame came was the size its last frame heard gave, `round_seen + left`: one of 5 read as "1 of 1, whole" and was answered by a pattern ACK (on air, 80 m, 10 Dec 2026).  Now its size is the largest the frames heard gave, or what fits in its time, no more than asked for, as for a round whose tail was lost (#516).  In the sim 27 % of the rounds whose last frame came were scored short; 1.3 % are now off.  **A BREAK above the floor is taken as an ACK is** by the sender: it goes on, and the next poll names what is missing. | `rx_round_size`, `rx_frame`, `rx_next`, `tx_on_pattern`; `tests/sim/test_car_drop_rung.c` | no gain in time, sim: 1.006 +-0.002 of the row above alone, 0.96 (fade:3:0.5) to 1.03 (awgn:0.25, nvis); a round its sender began late can be scored as having lost its head (1 % of rounds in the sim) |
| A callee back in LISTENING answers its caller's repeated DISCONNECT with the ACK pattern again (S9).  Before, the one pattern lost left the caller to its retries and its timeout, though every byte was delivered.  Compatible: the caller takes the pattern as it always did. | `await_repeat`; `test_a_repeated_disconnect_is_answered_again`; `specs/teardown/RepeatEnd.tla` |
| A poll the caller holds for the callee's slots, or for a carrier, is decided again when a keydown of the callee's comes in the hold and leaves it nothing to ask: the callee's direction is done, or the caller's application has hung up.  Before, only a held ack was looked at again (data of the caller's own, `m_try`), and the poll went as planned: it asked for a round the callee did not have, and could not say the caller had hung up (on air, KG9NI -> K7EK, 26 Dec 2026 10:16:51Z: held 98 s, keyed 0.7 s after K7EK's last bytes, answered with a 13.6 s floor frame).  When it keys is still `m_free_from`'s to say. | `m_heard_end`; `tests/sim/test_car_held_poll.c`; `specs/turns/HeldPoll.tla`, mutant `Mut_hp_keep` | with the callee mid-stream the poll goes as planned: decided again there too, 8 KB both ways were no faster in the sim |

## 24. The FSK ladder

Between MFSK2K (15.2 B/s raw) and PSK3 there was no rung, and near 0 dB on a
fading link the session was decided by PSK3 surviving one fade.  `[arq]
fsk_ladder` (off by default; both ends need it) puts a 16-tone MFSK rung
there.  Through the real modem, frames decoded of 300 and B/s (payload over
airtime times delivery), at the same peak:

| SNR3k, dB | MFSK2K | MFSK_W4 | PSK3 |
|---|---|---|---|
| CCIR Poor +3 | 300, 14.9 | 297, 29.8 | 299, 34.3 |
| CCIR Poor 0 | 300, 14.9 | 270, 27.1 | 234, 26.9 |
| CCIR Poor -1 | 297, 14.8 | 234, 23.5 | 170, 19.5 |
| CCIR Poor -2 | 294, 14.6 | 166, 16.7 | 95, 10.9 |
| CCIR Poor -3 | 289, 14.4 | 97, 9.7 | 39, 4.5 |
| white noise -5 | 300, 14.9 | 297, 29.8 | |
| white noise -6 | 300, 14.9 | 287, 28.8 | |
| white noise -7 | 299, 14.9 | 2, 0.2 | |

So it beats MFSK2K down to about -2.3 dB on that fading channel and to -6 dB
on a steady one.  Its 2 ms guard needs the read placed by the payload's own
tone energy (`mfsk_refine_start`, this mode only).

| Change | Where | Risks |
|---|---|---|
| Mode 108 (`MERCURY_MODE_MFSK_W4`): 16 tones at 125 Hz on MFSK2K's band (FFT 64 at 8 kHz, 2 ms guard), `mfsk_ldpc_10_16`, 125 bytes in 4.08 s; a fourth carrier table; the symbol crossfade held inside the guard. | `modem_mfsk.[ch]`, `modem.c` (pool 21), `arq_protocol.c` (4.47 s, 123 B) | `test_mfsk_modem_every_geometry` (offsets 0, +/-62.5, +/-94 Hz; bandwidth, centre, peak), `..._snr_reads_the_channel_at_every_geometry` |
| The negotiation: the caller offers in every CALL (byte 13 bit 2); a callee with its own setting on takes it (ACCEPT byte 8 bit 6), to a CALL that offered only, once for the session as its nonce, and names the start rung on the FSK ladder; the caller ignores an ACCEPT that takes an offer it does not make.  An older callee does not read the bit and an older caller never sends it, so a mixed pair runs the plain ladder.  The short connect frames (`[arq] short_connect`) are the same 14 bytes, so they carry the offer and the answer too; with both settings on at both ends such a session runs the FSK ladder on the floor the short frame gives it. | `arq_protocol_connect_fsk`, `arq_protocol_mark_fsk`, `arq_fsm.c` (`fsk_ladder`), `arq.c`; TLA+ `specs/connect/ConnectHandshake.tla` (`CFsk`, `EFsk`, `SameLadder`; `ConnectHandshake_fskc`, `_fske`; mutant `Mut_fskanyway`), and with the short frames `ShortLadder.tla` (mutants `Mut_slnooffer`, `Mut_slnoanswer`, `Mut_slunasked`); `test_short_connect_frames_carry_the_fsk_ladder`, `test_sim_short_connect_and_the_fsk_ladder` (all 16 settings of the two ends) | a callsign whose code reaches byte 13 cannot offer (any in use: 8 bytes at most) |
| What the climbs are taught there, on a fading link (in-frame spread over `FADE_STEADY_DB`, 0.6 dB): every rung over MFSK2K wants 3.5 dB over its threshold, on one-rung climbs and direct jumps alike; for MFSK_W4 that is a reading of -2.3, about -1 dB SNR3k under CCIR Poor, where it decodes 78 %.  MFSK_W4 is stepped down to, untried, only after the best rung lost a frame; on a steady link it is passed for PSK3 when PSK3 may be tried. | `fade_margin`, `car_rung_gate_db`, `choose_level`; `tests/sim/test_car_probe_up.c` | the thresholds are of the CCIR Poor channel; the plain ladder keeps its own rules |
| A receiver that hears the peer's control only on MFSK keeps an MFSK rung that delivers (`deaf_mfsk_keeps`, there without `[arq] deaf_mfsk_keep`); and where the ladder's choice is a rung it may not ask for (PSK3 and up, after its probe) it asks for the highest MFSK rung below that has delivered and that its reading clears, not the floor.  Only deaf by the connect's mode (`CAR_DEAF_HARD`).  Sim (`carousel_bench`, 1 KiB, 80 seeds, MFSK_W4's cliff at -4 dB on the fading channels, as CCIR Poor measures, and -6 on the steady ones; readings as low as on air, `CAR_SNR_OFFSET` -0.5 on the fading channels and -1.2 on the steady ones; mean s, 300 for a transfer not done by then, plain / FSK ladder), after an MFSK connect: fade:-4:1 281 / 199, fade:-2:1 282 / 207, fade:0:1 276 / 177, fade:2:1 226 / 178, cliff:-5 214 / 214, cliff:-4 277 / 180, cliff:-2 271 / 205.  After a control-mode connect: fade:-6:1 250 / 246, fade:-5:1 225 / 216, fade:-4:1 199 / 177, fade:-3:1 175 / 154, fade:-2:1 170 / 155, fade:-1:1 172 / 127, fade:0:1 147 / 111, fade:1:1 123 / 103, fade:2:1 121 / 123, cliff:-6 204 / 204, cliff:-5 149 / 118, cliff:-4 149 / 118, cliff:-2 103 / 100; equal within 2 s at cliff:-7, -3, -1 and 0. | `deaf_rung`, `deaf_mfsk_keeps`; `tests/sim/test_car_probe_up.c` | fewer transfers done in 300 s at fade:-5:1 (70 of 80 against 74) and fade:-6:1 (65 against 68), though the mean is no worse; a 2 KiB transfer on a link that falls to -7 dB can take longer than on the plain ladder |
