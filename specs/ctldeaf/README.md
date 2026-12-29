# specs/ctldeaf

When the caller (M) takes itself deaf to the control mode, and when it
stops: `car_t.ctl_deaf` in `datalink_arq/carousel.c` (`car_on_frame`,
`ctl_deaf_on_asks`, `ctl_loss_expired`).  Deaf, M reports it in every frame
it sends, and the callee's control goes on the MFSK floor.
`docs/CAROUSEL-SPEC.md` (the `ctl_deaf` row) has the rules in words.

    java -cp tla2tools.jar tlc2.TLC -workers 4 \
        -metadir /tmp/tlc-ctldeaf -config CtlDeaf.cfg CtlDeaf.tla

The smoothed reading is abstracted to five bands against `CTL_DEAF_ON_DB`
(-7.5), `CTL_DEAF_OFF_DB` (-6.0), `CTL_LOSS_OFF_DB` (-3.0) and
`ARQ_SNR_MIN_CTL_FAST_DB` (+3.0), and any frame
may read any band.  The states are `none`, `snr` (the reading's hysteresis),
`hard` (connect heard only on MFSK: only an OFDM frame clears it, not an
MFSK or a PSK one, PSK3 or the short control frame), `mfsktx`
(for good) and `loss` (#538, #863). Time passes under weak fairness;
nothing else is owed.

The ask path assumes a valid reading and a pattern-capable peer.
`reqs` includes the ask about to be sent. While the callee is heard,
two suffice below -3.0 dB. At BW500 the short control mode is too wide.
At -3.0 dB or more the caller can still set LOSS there, but retries
until the fifth ask if DATAC16 control itself got through recently.
`recent` expires nondeterministically (in the code, after `S_FALLBACK_MS`).
Neither a poll on a data rung nor a floor answer counts as DATAC16.
Outside BW500, a return probe may set LOSS at -3 to below +3 dB
on ask 3 after data. The readiness input abstracts the previous
keydown, the peer report and the peer's floor streaming state.
Before any frame since ACCEPT, the same retry is allowed for a complete
short opening. `RoundUnanswered` abstracts the opening as sent:
`short` means the previous keydown was a request, the peer did not
report deafness, and a single above-floor frame covered the only block
with fewer than a full block of pieces and no more input buffered for
compression. `other` includes partial transfers and full blocks.
A `LateWrite` moves `short` to `queued`, still eligible. `Trial` is a
predicate on the existing state, not a remembered flag. A further
unanswered ask ends the trial and its hold; the
answer slot itself is never shortened. The model abstracts the slot,
not its duration, and leaves the separate silence fallback out.
Even a control-only reply closes this exception (`seen`).

Properties:

- `LossEnds`: LOSS, once set, ends, even if the reading stays in the
  hysteresis band or just above it and every ask goes unanswered.  It may be
  set again; each spell ends.
- `LossNeedsAsks`: LOSS requires the misses, the callee heard, and either
  a reading below -3.0 dB, the wide return probe, or BW500's retry rule.
- `NarrowRecovers`: at BW500 sufficient misses also set LOSS above the gate.
- `OpeningRecovers`: outside BW500, a short opening in the probe band
  still requests the robust answer on ask 3.
- `OneSlot`: the following ask drops a still unanswered opening probe.
- `OtherHolds`: the same ask does not drop an unrelated LOSS hold.
- `NarrowHolds`: at BW500 a reading cannot end LOSS; the hold must expire.
  (The silence rule, not modelled, may turn LOSS into `snr` sooner; control
  stays on MFSK either way.)
- `HardNeedsOfdm`: HARD ends only on an OFDM frame.
- `MfskTxStays`: MFSK_TX is never left.

Not modelled: what the callee does with the report (it only picks the mode
of its control frames), the reading's arithmetic, the rungs (`specs/rungs`),
floor-round misses and the silence rule (`specs/rungs/FloorSilence.tla`).

Results (`Hold = 2` ticks):

- `CtlDeaf.cfg`, both bandwidth cases: no error, 21552 distinct states.
- `Mut_snrgate.cfg`, the old strong-reading veto at BW500:
  `NarrowRecovers` violated.
- `Mut_earlyclear.cfg`, a strong reading cancels LOSS even at BW500:
  `NarrowHolds` violated.
- `Mut_norecent.cfg`, no extra retries after a recent DATAC16 decode:
  `LossNeedsAsks` violated.
- `Mut_early.cfg`, a return probe one ask early: `LossNeedsAsks` violated.
- `Mut_bulk.cfg`, probe even on an incomplete opening: `LossNeedsAsks` violated.
- `Mut_noopen.cfg`, wait for data before probing: `OpeningRecovers` violated.
- `Mut_recheck.cfg`, let a late write cancel it: `OpeningRecovers` violated.
- `Mut_sticky.cfg`, keep the trial on ask 4: `OneSlot` violated.
- `Mut_otherloss.cfg`, clear unrelated LOSS too: `OtherHolds` violated.
- `Mut_nohold.cfg`, LOSS held until a reading of -3.0 dB or more (#538
  before review): `LossEnds` violated.  The counterexample is the sim's
  BW500 `cliff:-5` stall: LOSS set, the reading stays in the hysteresis band,
  asks keep going unanswered, and LOSS never ends.
- `Mut_fellback.cfg`, an unanswered round counted as a missed answer (#538
  before review): `LossNeedsAsks` violated, LOSS set after one ask.  A round
  lost on its way to the callee says nothing about the callee's control.
- `Mut_pskclears.cfg`, a PSK frame's reading ends HARD (#628 before
  review): `HardNeedsOfdm` violated.  A PSK3 probe decoded put control back
  on a DATAC16 the peer still could not decode.  A frame's kind is the mode
  its decoder reports for it (`rx_mode`, `modem_backend.h`): the control
  decoder hears the short control frame too and reports it as PSKC, not as
  DATAC16 (#629 review; before, a PSKC frame counted as OFDM).
