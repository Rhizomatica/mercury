import sys, re
chan, traffic, seed = sys.argv[1], sys.argv[2], sys.argv[3]
text = sys.stdin.read()
# SIM_STATS (tests/sim/sim_channel.c) lists every mode that carried a frame.  Classes:
#   control  the control mode DATAC16 (23) and the short control frame PSKC (111);
#   floor    the MFSK floors: 100 (1 kHz), 103 (500 Hz), and 102 (a measurement-only geometry);
#   pattern  mode 101, the 0.64 s ACK/BREAK pattern (SIM_MODE_PATTERN, not a modem mode).  Its keydowns
#            are NOT in the sim's `air=` total (io_pattern() never adds to air_ms), so pattern air is
#            reported on its own and is not part of total_air or of any residual below;
#   data     every other listed mode: the OFDM rungs, PSK3 (110) and the 2 kHz MFSK (104, rung 1 of the
#            BW2300 and BW2750 ladders).
# Columns (the first twelve are as before, so older rows still parse):
#   ofdm_air        control + data, in seconds (the name is old: it now includes PSK3 and the 2 kHz MFSK)
#   floor_residual  total_air - ofdm_air: the MFSK floor frames PLUS the keying overhead (110 ms head and 200 ms
#                   tail of each keydown, the gaps between frames, and the rounding of SIM_STATS).  With no
#                   MFSK floor frame in the run it is overhead alone.
#   floor_air       the floor frames alone (modes 100, 102, 103)         [new]
#   pattern_air     the patterns' air, which total_air does not hold      [new]
# so keying overhead = floor_residual - floor_air.
CONTROL_MODES = {23, 111}
FLOOR_MODES = {100, 102, 103}
PATTERN_MODE = 101
ctl = data = floor_air = pattern_air = 0.0
for m in re.finditer(r"mode\s+(\d+):\s+\d+ frames\s+\d+ ok\s+(\d+(?:\.\d+)?) s air", text):
    mode, secs = int(m.group(1)), float(m.group(2))
    if mode in CONTROL_MODES: ctl += secs
    elif mode in FLOOR_MODES: floor_air += secs
    elif mode == PATTERN_MODE: pattern_air += secs
    else: data += secs
if re.search(r"^\s*other \(mode id", text, re.M):
    print("warning: SIM_STATS has an 'other' line: a mode id is not counted (SIM_STAT_MODES)", file=sys.stderr)
ofdm = ctl + data
seedline = [l for l in text.splitlines() if l.startswith("seed=")][0]
d = dict(kv.split("=", 1) for kv in seedline.split() if "=" in kv)
air_a, air_b = float(d["air"].split("+")[0]), float(d["air"].split("+")[1])
total_air = air_a + air_b
residual = max(total_air - ofdm, 0.0)
done = int(d["done_ms"]) / 1000.0
print(f"{chan},{traffic},{seed},{d['integrity']},{done:.1f},{air_a},{air_b},{d['keys']},{ofdm:.1f},{ctl:.1f},{data:.1f},{residual:.1f},{floor_air:.1f},{pattern_air:.1f}")
