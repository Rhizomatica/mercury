#!/bin/bash
# Phase 2: airtime accounting.  Run from anywhere in the repo.
# CSV: chan,traffic,seed,intact,done_s,air_a,air_b,keys,ofdm_air,ctl_air,data_air,floor_residual,floor_air,pattern_air
# (floor_residual is floor frames plus keying overhead; floor_air the floor frames alone; pattern_air is
# not in air_a/air_b.  See airtime_parse.py.  Rows from before these two columns have twelve.)
ROOT="$(git rev-parse --show-toplevel)"
cd "$ROOT/tests" || exit 1
B=./carousel_bench
# A new file, not efficiency_airtime.csv: that one keeps its twelve-column header and rows, and fourteen-
# column rows appended under it would not match.  Name the output for the build (OUT=.../x_<commit>.csv).
OUT="${OUT:-$ROOT/docs/channel-figures/efficiency_airtime_sweep.csv}"
if [ ! -s "$OUT" ]; then
  echo "chan,traffic,seed,intact,done_s,air_a,air_b,keys,ofdm_air,ctl_air,data_air,floor_residual,floor_air,pattern_air" > "$OUT"
fi
PARSE="$ROOT/docs/channel-figures/airtime_parse.py"
SC_SPARSE='A30+0,B30+9000,A30+18000,B30+27000,A30+36000'
SC_DENSE='A2500+1000,B300+2000,A2000+4000,B300+6000,A2000+8000,B300+10000,A1000+12000,B300+14000'
for chan in awgn:0.02 cliff:8 cliff:3 fade:8:0.5 fade:3:0.5 nvis; do
  for traffic in bulk sparse dense; do
    for seed in $(seq 1 10); do
      case $traffic in
        bulk)   OUTL=$(SIM_STATS=1 CAR_LIMIT_S=7200 $B $seed $chan 2>&1);;
        sparse) OUTL=$(SIM_STATS=1 CAR_LIMIT_S=7200 CAR_SCRIPT="$SC_SPARSE" $B $seed $chan 2>&1);;
        dense)  OUTL=$(SIM_STATS=1 CAR_LIMIT_S=7200 CAR_SCRIPT="$SC_DENSE" $B $seed $chan 2>&1);;
      esac
      python3 "$PARSE" "$chan" "$traffic" "$seed" <<< "$OUTL" >> $OUT
    done
  done
done
echo "ACCOUNTING COMPLETE"
