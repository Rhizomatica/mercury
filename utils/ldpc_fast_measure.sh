#!/bin/sh
# ldpc_fast_measure.sh -- what [audio] rx_ldpc_fast costs and saves on this
# machine, stock decoder against the fast one, for the review's request to
# measure CPU and memory on a Raspberry Pi before the default changes.
#
#   1. mercury itself on the null audio backend (no radio, no sound card):
#      resident memory with the persistent mode pool open, and CPU while idle;
#   2. listening: idle_cpu_probe, DATAC16 on noise (false syncs);
#   3. decoding: modem_cpu_probe, every OFDM mode, at +10 dB (frames that
#      decode, a session's cost) and at 0 dB (frames that fail at full
#      iterations, the worst case);
#   4. the decoder alone: ldpc_speed, every code, every kernel this CPU has.
# Each of 1-3 runs with MERCURY_RX_LDPC_FAST=0 and =1 on the same inputs.
#
# From the repository root, on the branch to measure:
#   sh utils/ldpc_fast_measure.sh [output-file]
# Builds what it needs, takes about 10 minutes on a Pi 3B+ (2 on a desktop),
# and writes everything to the output file (default
# ldpc_fast_measure_<host>_<date>.txt), the summary at the end.  Linux only
# (/proc).  Uses TCP ports 18300, 18301 and 18100 for the idle mercury.
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."
OUT=${1:-ldpc_fast_measure_$(hostname)_$(date +%Y%m%d-%H%M).txt}
J=$(nproc)
TCK=$(getconf CLK_TCK)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

say() { echo "$@" | tee -a "$OUT"; }
: > "$OUT"

say "== machine"
say "model:   $(tr -d '\0' < /proc/device-tree/model 2>/dev/null || grep -m1 'model name' /proc/cpuinfo | cut -d: -f2)"
say "arch:    $(uname -m)   cores: $J   kernel: $(uname -r)"
say "memory:  $(grep MemTotal /proc/meminfo | tr -s ' ')"
say "cc:      $(${CC:-cc} --version | head -1)"
say "source:  $(git describe --always --dirty 2>/dev/null || echo unknown)"
case $(uname -m) in
  aarch64|x86_64) ;;
  *) say "NOTE: $(uname -m): no SIMD kernel here (NEON is aarch64 only); the fast decoder runs its plain C loop" ;;
esac

say ""
say "== build"
make -C modem/freedv libfreedvdata.a -j"$J" > "$TMP/build.log" 2>&1
make -j"$J" >> "$TMP/build.log" 2>&1
make -C utils ldpc_speed modem_cpu_probe idle_cpu_probe >> "$TMP/build.log" 2>&1
say "built: mercury, utils/ldpc_speed, utils/modem_cpu_probe, utils/idle_cpu_probe"

# 1. mercury on the null backend: 20 s to settle, then 60 s of CPU.
printf '[main]\n' > "$TMP/m.ini"
idle_mercury() {   # fast(0|1) -> "rss_kB hwm_kB cpu_percent threads"
  MERCURY_RX_LDPC_FAST=$1 ./mercury -x null -C "$TMP/m.ini" -p 18300 -b 18100 \
    > "$TMP/mercury$1.log" 2>&1 &
  pid=$!
  sleep 20
  a=$(awk '{print $14 + $15}' /proc/$pid/stat)
  sleep 60
  b=$(awk '{print $14 + $15}' /proc/$pid/stat)
  rss=$(awk '/^VmRSS/ {print $2}' /proc/$pid/status)
  hwm=$(awk '/^VmHWM/ {print $2}' /proc/$pid/status)
  thr=$(ls /proc/$pid/task | wc -l)
  kill $pid; wait $pid 2>/dev/null || true
  echo "$rss $hwm $(awk -v a="$a" -v b="$b" -v t="$TCK" 'BEGIN {printf "%.1f", 100 * (b - a) / t / 60}') $thr"
}
say ""
say "== 1. mercury -x null (mode pool open, idle, silence)"
set -- $(idle_mercury 0); M0_RSS=$1; M0_HWM=$2; M0_CPU=$3
say "stock: RSS $1 kB, peak $2 kB, CPU $3 % of one core, $4 threads"
set -- $(idle_mercury 1); M1_RSS=$1; M1_HWM=$2; M1_CPU=$3
say "fast:  RSS $1 kB, peak $2 kB, CPU $3 % of one core, $4 threads"
grep -m1 "mode pool" "$TMP/mercury1.log" | sed 's/.*\[modem\] /pool:  /' | tee -a "$OUT" || true

say ""
say "== 2. listening: idle_cpu_probe DATAC16, 300 s of noise"
for v in 0 1; do
  MERCURY_RX_LDPC_FAST=$v utils/idle_cpu_probe DATAC16 300 > "$TMP/idle$v.txt" 2>&1
  cat "$TMP/idle$v.txt" >> "$OUT"
done

say ""
say "== 3. decoding: modem_cpu_probe, 40 frames per mode"
for snr in 10 0; do
  for v in 0 1; do
    MERCURY_RX_LDPC_FAST=$v utils/modem_cpu_probe 40 $snr > "$TMP/dec${snr}_$v.txt" 2>&1
    cat "$TMP/dec${snr}_$v.txt" >> "$OUT"; echo >> "$OUT"
  done
done

say ""
say "== 4. the decoder alone: ldpc_speed 2.5 1 all"
utils/ldpc_speed 2.5 1 all >> "$OUT" 2>&1

# Summary: rx CPU per audio second, stock and fast, from the probe tables
# (column 5 is rx_cpu/x; the last column, delivered frames).
{
  echo ""
  echo "== summary"
  echo "mercury idle, null backend: RSS $M0_RSS -> $M1_RSS kB (+$((M1_RSS - M0_RSS)) kB), peak $M0_HWM -> $M1_HWM kB, CPU $M0_CPU -> $M1_CPU %"
  for snr in 10 0; do
    echo "receive CPU, CPU-s per audio-s, ${snr} dB (stock -> fast; frames delivered of 40, stock / fast):"
    awk 'NF == 7 && $2 ~ /^[0-9]+$/ {
           if (FNR == NR) { s[$1] = $5; d0[$1] = $7; next }
           if ($1 in s) printf "  %-8s %6.3f -> %6.3f   (%s / %s)\n", $1, s[$1], $5, d0[$1], $7
         }' "$TMP/dec${snr}_0.txt" "$TMP/dec${snr}_1.txt"
  done
  echo "listening (DATAC16 on noise), CPU % per threshold, stock / fast:"
  paste "$TMP/idle0.txt" "$TMP/idle1.txt" |
    awk '$1 ~ /^0\.[0-9]+$/ {printf "  thresh %s  %s / %s\n", $1, $2, $9}'
} | tee -a "$OUT"
echo ""
echo "Written: $OUT"
