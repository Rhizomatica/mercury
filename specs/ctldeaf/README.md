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
(for good) and `loss` (#538: two asks unanswered while the callee is heard
and the reading is below -3.0 dB; also a return probe on ask 3 after
receiving data in the session, at -3.0 to below +3.0 dB). A reading at
or above -3.0 dB ends either kind of loss. Time passes under weak fairness;
nothing else is owed.

Properties:

- `LossEnds`: LOSS, once set, ends, even if the reading stays in the
  hysteresis band or just above it and every ask goes unanswered.  It may be
  set again; each spell ends.
- `LossNeedsAsks`: LOSS requires at least two asks with the callee heard.
  At or above -3.0 dB only the third ask after data can set it, and
  never at or above the short control threshold.
- `HardNeedsOfdm`: HARD ends only on an OFDM frame.
- `MfskTxStays`: MFSK_TX is never left.

Not modelled: what the callee does with the report (it only picks the mode
of its control frames), the reading's arithmetic, the rungs (`specs/rungs`),
the silence rule (`specs/rungs/FloorSilence.tla`) or the separate trigger
on silent floor rounds. The model explores both outcomes of the return
probe's other guards (last keydown, peer's deaf bit and floor streaming).

Results (`Hold = 2` ticks; `Hold = 5`: 3962 states, no error):

- `CtlDeaf.cfg`, the code: no error, 2810 distinct states.
- `Mut_early.cfg`, a return probe one ask early: `LossNeedsAsks` violated.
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
