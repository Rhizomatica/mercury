import sys, re
chan, traffic, seed = sys.argv[1], sys.argv[2], sys.argv[3]
text = sys.stdin.read()
# SIM_STATS lists every mode that carried a frame (sim_channel.c counts all mode ids).  Control: the
# control mode DATAC16 (23) and the short control frame PSKC (111).  Floor: the MFSK geometries (100..104).
# Data: every other listed mode (the OFDM rungs, and PSK3, 110).  The csv's `ofdm_air` column is control
# plus data, as before; `floor_residual` is everything else on the air: the MFSK frames and the patterns,
# which are not frames and are not listed.  Before the sim counted ids above 31 the short control frame and
# PSK3 fell into that residual (and so did every MFSK frame), so rows made then read control and data low.
CONTROL_MODES = {23, 111}
ctl = data = 0
for m in re.finditer(r"mode\s+(\d+):\s+\d+ frames\s+\d+ ok\s+(\d+) s air", text):
    mode, secs = int(m.group(1)), int(m.group(2))
    if mode in CONTROL_MODES: ctl += secs
    elif 100 <= mode <= 104: pass              # floor: counted in the residual below
    else: data += secs
ofdm = ctl + data
seedline = [l for l in text.splitlines() if l.startswith("seed=")][0]
d = dict(kv.split("=", 1) for kv in seedline.split() if "=" in kv)
air_a, air_b = float(d["air"].split("+")[0]), float(d["air"].split("+")[1])
total_air = air_a + air_b
floor = max(total_air - ofdm, 0.0)
done = int(d["done_ms"]) / 1000.0
print(f"{chan},{traffic},{seed},{d['integrity']},{done:.1f},{air_a},{air_b},{d['keys']},{ofdm},{ctl},{data},{floor:.1f}")
