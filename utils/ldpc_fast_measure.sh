#!/bin/sh
# ldpc_fast_measure.sh -- what [audio] rx_ldpc_fast costs and saves on this
# machine, stock decoder against the fast one, for the review's request to
# measure CPU and memory on a small target board before the default changes.
#
#   1. mercury itself on the null audio backend (no radio, no sound card):
#      resident memory with the persistent mode pool open, and CPU while idle;
#   2. listening control: idle_cpu_probe, DATAC16 on noise (false syncs),
#      with stock and fast alternating three times on shorter spans;
#   3. decoding: modem_cpu_probe, every OFDM mode, at +10 dB (frames that
#      decode, a session's cost) and at 0 dB (frames that fail at full
#      iterations, the worst case);
#   4. the decoder alone: ldpc_speed, every code, every kernel this CPU has.
# Each of 1-3 runs with MERCURY_RX_LDPC_FAST=0 and =1 on the same inputs.
#
# From the repository root, on the branch to measure:
#   sh utils/ldpc_fast_measure.sh [output-file]
# Builds what it needs and writes everything to the output file (default
# ldpc_fast_measure_<host>_<date>.txt), the summary at the end.  With the
# previous, longer stage 2, measured totals were about 4.5 minutes on one
# x86-64 desktop and 12 min 18 s on an i5-8350U laptop; the shorter alternating
# control below changes those totals.  A Pi 3B+ will take several times longer
# and has not been measured there.  Do not stop the run early: later stages can
# be quiet for a long time.  Linux only (/proc).  Uses TCP ports 18300, 18301
# and 18100 for the idle mercury.
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."
OUT=${1:-ldpc_fast_measure_$(hostname)_$(date +%Y%m%d-%H%M).txt}
J=$(nproc)
TCK=$(getconf CLK_TCK)
TMP=$(mktemp -d)
MERCURY_PID=

# A background mercury must not survive an error or an interrupt.  Retain the
# temporary directory on every failure so diagnostics remain available even
# when the failing step did not have a useful message of its own.
cleanup() {
  CLEAN_STATUS=$?
  set +e
  trap - 0 1 2 15
  if [ -n "$MERCURY_PID" ]; then
    kill "$MERCURY_PID" 2>/dev/null || true
    wait "$MERCURY_PID" 2>/dev/null || true
    MERCURY_PID=
  fi
  if [ "$CLEAN_STATUS" -ne 0 ]; then
    printf 'Failure; logs kept in %s (partial output: %s)\n' "$TMP" "$OUT" >&2
  else
    rm -rf "$TMP"
  fi
  exit "$CLEAN_STATUS"
}
trap cleanup 0
trap 'exit 1' 1 2 15

say() { echo "$@" | tee -a "$OUT"; }
: > "$OUT"
START_TIME=$(date +%s)

stage_header() {
  STAGE_NOW=$(date +%s)
  STAGE_ELAPSED=$((STAGE_NOW - START_TIME))
  say ""
  say "== $1 (elapsed ${STAGE_ELAPSED}s)"
}

build_step() {
  if "$@" >> "$TMP/build.log" 2>&1; then
    return 0
  fi

  # The old EXIT trap removed the only useful diagnostics.  Show the end of
  # the build log now, and cleanup keeps the complete log for further inspection.
  printf 'Build step failed:' >&2
  printf ' %s' "$@" >&2
  printf '\nLast 30 lines of %s:\n' "$TMP/build.log" >&2
  tail -n 30 "$TMP/build.log" >&2
  {
    printf 'Build step failed:'
    printf ' %s' "$@"
    printf '\nLast 30 lines of %s:\n' "$TMP/build.log"
    tail -n 30 "$TMP/build.log"
  } >> "$OUT"
  return 1
}

mercury_failure() {
  MF_MESSAGE=$1
  MF_LOG=$2
  # This reaches the terminal directly; idle_mercury is deliberately not run
  # in command substitution, where an error message or status could be hidden.
  printf '%s\n' "$MF_MESSAGE" >&2
  cat "$MF_LOG" >&2
  {
    printf '%s\n' "$MF_MESSAGE"
    cat "$MF_LOG"
  } >> "$OUT"
}

run_probe() {
  RP_FILE=$1
  RP_NAME=$2
  shift 2
  if "$@" > "$RP_FILE" 2>&1; then
    cat "$RP_FILE" >> "$OUT"
    return 0
  fi

  # Probe output often contains the only explanation of a failure.  Preserve
  # it in the report as well as showing it to the person running the script.
  printf 'Probe failed: %s; output follows:\n' "$RP_NAME" >&2
  cat "$RP_FILE" >&2
  {
    printf '\nProbe failed: %s; output follows:\n' "$RP_NAME"
    cat "$RP_FILE"
  } >> "$OUT"
  return 1
}

say "== machine"
if [ -r /proc/device-tree/model ]; then
  MODEL=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null)
else
  MODEL=$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 || true)
fi
say "model:   $MODEL"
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
build_step make -C modem/freedv libfreedvdata.a -j"$J"
build_step make -j"$J"
build_step make -C utils ldpc_speed modem_cpu_probe idle_cpu_probe
say "built: mercury, utils/ldpc_speed, utils/modem_cpu_probe, utils/idle_cpu_probe"

# 1. mercury on the null backend: 20 s to settle, then 60 s of CPU.
printf '[main]\n' > "$TMP/m.ini"
idle_mercury() {   # fast(0|1); writes "rss_kB hwm_kB cpu_percent threads" to its result file
  IM_FAST=$1
  IM_LOG="$TMP/mercury${IM_FAST}.log"
  IM_RESULT="$TMP/mercury${IM_FAST}.result"

  MERCURY_RX_LDPC_FAST=$IM_FAST ./mercury -x null -C "$TMP/m.ini" -p 18300 -b 18100 \
    > "$IM_LOG" 2>&1 &
  MERCURY_PID=$!
  sleep 20

  # A busy TCP port can make mercury exit before the first /proc read.  Check
  # explicitly so the failure reports mercury's log rather than a shell error.
  if ! kill -0 "$MERCURY_PID" 2>/dev/null; then
    wait "$MERCURY_PID" 2>/dev/null || true
    MERCURY_PID=
    mercury_failure "mercury (fast=$IM_FAST) exited during startup; log follows:" "$IM_LOG"
    return 1
  fi
  if ! IM_A=$(awk '{print $14 + $15}' "/proc/$MERCURY_PID/stat" 2>/dev/null); then
    mercury_failure "Cannot read initial CPU statistics for mercury (fast=$IM_FAST); log follows:" "$IM_LOG"
    return 1
  fi

  sleep 60
  if ! kill -0 "$MERCURY_PID" 2>/dev/null; then
    wait "$MERCURY_PID" 2>/dev/null || true
    MERCURY_PID=
    mercury_failure "mercury (fast=$IM_FAST) exited during measurement; log follows:" "$IM_LOG"
    return 1
  fi

  # Take the final process snapshot only after the second liveness check.  A
  # single awk read also avoids reporting a partly collected set of statistics.
  if ! IM_FINAL=$(awk '
    FNR == NR { cpu = $14 + $15; have_cpu = 1; next }
    /^VmRSS:/ { rss = $2; have_rss = 1 }
    /^VmHWM:/ { hwm = $2; have_hwm = 1 }
    /^Threads:/ { threads = $2; have_threads = 1 }
    END {
      if (!have_cpu || !have_rss || !have_hwm || !have_threads) exit 1
      printf "%s %s %s %s\n", cpu, rss, hwm, threads
    }' "/proc/$MERCURY_PID/stat" "/proc/$MERCURY_PID/status" 2>/dev/null); then
    mercury_failure "Cannot read final statistics for mercury (fast=$IM_FAST); log follows:" "$IM_LOG"
    return 1
  fi
  set -- $IM_FINAL
  IM_B=$1
  IM_RSS=$2
  IM_HWM=$3
  IM_THREADS=$4
  IM_CPU=$(awk -v a="$IM_A" -v b="$IM_B" -v t="$TCK" \
    'BEGIN {printf "%.1f", 100 * (b - a) / t / 60}')

  kill "$MERCURY_PID" 2>/dev/null || true
  wait "$MERCURY_PID" 2>/dev/null || true
  MERCURY_PID=
  printf '%s %s %s %s\n' "$IM_RSS" "$IM_HWM" "$IM_CPU" "$IM_THREADS" > "$IM_RESULT"
}

stage_header "1. mercury -x null (mode pool open, idle, silence)"
idle_mercury 0
read M0_RSS M0_HWM M0_CPU M0_THREADS < "$TMP/mercury0.result"
say "stock: RSS $M0_RSS kB, peak $M0_HWM kB, CPU $M0_CPU % of one core, $M0_THREADS threads"
idle_mercury 1
read M1_RSS M1_HWM M1_CPU M1_THREADS < "$TMP/mercury1.result"
say "fast:  RSS $M1_RSS kB, peak $M1_HWM kB, CPU $M1_CPU % of one core, $M1_THREADS threads"
grep -m1 "mode pool" "$TMP/mercury1.log" | sed 's/.*\[modem\] /pool:  /' | tee -a "$OUT" || true

stage_header "2. listening control: idle_cpu_probe DATAC16, 60 s of noise, 3 alternating runs per variant"
say "control: the LDPC decoder barely runs here, differences are noise"
say "Minimum CPU % is reported per threshold; every run's raw output and false-sync counts follow."

# Keep one row per output position, not per threshold value: the probe prints
# its stock threshold first, and that value can occur again in its default list.
: > "$TMP/idle_control.table"
IDLE_RUN=1
while [ "$IDLE_RUN" -le 3 ]; do
  for IDLE_VARIANT in 0 1; do
    if [ "$IDLE_VARIANT" -eq 0 ]; then
      IDLE_NAME=stock
    else
      IDLE_NAME=fast
    fi
    IDLE_FILE="$TMP/idle${IDLE_VARIANT}_$IDLE_RUN.txt"
    printf '\n-- listening control run %s, %s --\n' "$IDLE_RUN" "$IDLE_NAME" >> "$OUT"
    run_probe "$IDLE_FILE" "idle_cpu_probe DATAC16 60, run $IDLE_RUN, $IDLE_NAME" \
      env MERCURY_RX_LDPC_FAST=$IDLE_VARIANT utils/idle_cpu_probe DATAC16 60
    awk -v variant="$IDLE_VARIANT" -v run="$IDLE_RUN" '
      NF == 7 && $1 ~ /^[0-9]+\.[0-9]+$/ {
        row++
        print variant, run, row, $1, $2, $4
      }' "$IDLE_FILE" >> "$TMP/idle_control.table"
  done
  IDLE_RUN=$((IDLE_RUN + 1))
done

stage_header "3. decoding: modem_cpu_probe, 40 frames per mode"
for snr in 10 0; do
  for v in 0 1; do
    run_probe "$TMP/dec${snr}_$v.txt" "modem_cpu_probe 40 $snr, fast=$v" \
      env MERCURY_RX_LDPC_FAST=$v utils/modem_cpu_probe 40 "$snr"
    echo >> "$OUT"
  done
done

stage_header "4. the decoder alone: ldpc_speed 2.5 1 all"
run_probe "$TMP/ldpc_speed.txt" "ldpc_speed 2.5 1 all" \
  utils/ldpc_speed 2.5 1 all

# Summary: rx CPU per audio second, stock and fast, from the probe tables
# (column 5 is rx_cpu/x; the last column, delivered frames).
{
  echo ""
  echo "== summary"
  echo "mercury idle, null backend: whole-process resident memory (RSS) $M0_RSS -> $M1_RSS kB (+$((M1_RSS - M0_RSS)) kB), peak $M0_HWM -> $M1_HWM kB, CPU $M0_CPU -> $M1_CPU %"
  echo "The heap figure in the findings document (ldpc_flat_bytes()) is lower than this RSS growth because of allocator overhead and whole pages touched."
  for snr in 10 0; do
    echo "receive CPU, CPU-s per audio-s, ${snr} dB (stock -> fast; frames delivered of 40, stock / fast):"
    awk 'NF == 7 && $2 ~ /^[0-9]+$/ {
           if (FNR == NR) { s[$1] = $5; d0[$1] = $7; next }
           if ($1 in s) printf "  %-8s %6.3f -> %6.3f   (%s / %s)\n", $1, s[$1], $5, d0[$1], $7
         }' "$TMP/dec${snr}_0.txt" "$TMP/dec${snr}_1.txt"
  done
  echo "listening control, minimum CPU % of 3 alternating runs (stock / fast):"
  echo "control: the LDPC decoder barely runs here, differences are noise"
  echo "  False syncs are from the run that produced each CPU minimum."
  echo "  threshold                 minimum CPU %       false syncs"
  awk '
    {
      # Input: variant, run, output-row, threshold, CPU%, false-sync count.
      # Keying by output-row preserves the stock row and a duplicate threshold.
      key = $1 SUBSEP $3
      cpu = $5 + 0
      if (!(key in min_cpu) || cpu < min_cpu[key]) {
        min_cpu[key] = cpu
        min_syncs[key] = $6
      }
      if (!($3 in seen_row)) {
        seen_row[$3] = 1
        row_order[++row_count] = $3
        row_threshold[$3] = $4
      }
    }
    END {
      for (i = 1; i <= row_count; i++) {
        row = row_order[i]
        label = row_threshold[row]
        if (i == 1) label = label " (stock threshold)"
        stock_key = "0" SUBSEP row
        fast_key = "1" SUBSEP row
        printf "  %-25s %6.1f / %-6.1f   %s / %s\n", \
          label, min_cpu[stock_key], min_cpu[fast_key], \
          min_syncs[stock_key], min_syncs[fast_key]
      }
    }' "$TMP/idle_control.table"
} > "$TMP/summary.txt"
cat "$TMP/summary.txt" >> "$OUT"
cat "$TMP/summary.txt"

END_TIME=$(date +%s)
say ""
say "Total elapsed: $((END_TIME - START_TIME)) s"
echo ""
echo "Written: $OUT"
