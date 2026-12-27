#!/usr/bin/env bash
# acq_fold_measure.sh -- what the cheaper OFDM burst acquisition search saves
# and costs on this machine.  The search ("the fold") is off by default; compare
# it with the stock search before changing that default on a small target board.
# The measurements cover CPU while listening on noise and memory while idle.
# This script only measures and writes the report on the local machine, with
# nothing uploaded or sent anywhere; on a remote board, run it on the board itself.
#
#   1. ENV: machine, source, compiler and thermal/load health;
#   2. BUILD: the modem library, program, probe and three acquisition tests;
#   3. TEST: the stock acquisition test and the two fold tests;
#   4. PROBE: alternating fold-off/fold-on noise runs for five OFDM modes,
#      each at its stock threshold;
#   5. IDLE: the real program without a radio, alternating off and on, with
#      process CPU, memory, fold logging and the five busiest threads;
#   6. SUMMARY: test results, probe and idle means, memory cost and throttling.
#
# From the repository root, on the branch to measure:
#   bash utils/acq_fold_measure.sh [REPORT_FILE]
# The default report is acq-fold-report.txt.  Everything is echoed to the
# terminal and written to the report; build output goes to REPORT.build.log.
# In the report, the home directory is shown as ~.
#
# ACQ_FOLD_AUDIO_S sets the audio seconds per probe run (default 600).
# ACQ_FOLD_SETTLE_S sets the idle startup delay (default 20), and
# ACQ_FOLD_IDLE_S sets the nominal idle measurement window (default 120).
# ACQ_FOLD_PORT (default 18300) and ACQ_FOLD_BPORT (default 18100) select the
# idle program's ports; it uses TCP ports PORT, PORT+1 and BPORT.
#
# Linux only (/proc).  No root access is needed.  The exit status is non-zero
# when anything was not measured as planned, even if the report reaches its
# final ALL DONE line.  An interrupted run does not print ALL DONE.
set -u

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" 2>/dev/null && pwd)
if [[ -z $SCRIPT_DIR ]] || ! cd -- "$SCRIPT_DIR/.."; then
  printf 'SUMMARY error=repository_root_not_found\n' >&2
  exit 1
fi

REPORT=${1:-acq-fold-report.txt}
BUILD_LOG=${REPORT}.build.log
if ! : > "$REPORT"; then
  printf 'SUMMARY error=cannot_write_report\n' >&2
  exit 1
fi

say() {
  local text="$*"
  local tilde='~'

  if [[ -n ${HOME:-} && ${HOME:-} != / ]]; then
    text=${text//"$HOME"/$tilde}
  fi
  printf '%s\n' "$text" | tee -a "$REPORT"
}

# Program output can contain terminal escapes and other control bytes.
clean_log_text() {
  local esc

  esc=$(printf '\033')
  printf '%s' "$1" | sed "s/${esc}\[[0-9;]*[[:alpha:]]//g" | tr -d '[:cntrl:]'
}

if ! : > "$BUILD_LOG"; then
  say "SUMMARY error=cannot_write_build_log"
  exit 1
fi

TMP_DIR=$(mktemp -d 2>/dev/null) || TMP_DIR=
if [[ -z $TMP_DIR ]]; then
  say "SUMMARY error=cannot_create_temporary_directory"
  exit 1
fi

ACTIVE_PID=
MERCURY_PID=
FINISHED=0
INTERRUPT_SIGNAL=
INCOMPLETE=0

# Signal only the process tree rooted at a child started by this script.
signal_tree() {
  local pid=$1
  local signal=$2
  local child
  local -a children=()

  [[ $pid =~ ^[0-9]+$ ]] || return 0
  kill -0 "$pid" 2>/dev/null || return 0
  if [[ -r /proc/$pid/task/$pid/children ]]; then
    read -r -a children < "/proc/$pid/task/$pid/children" || children=()
  fi
  for child in "${children[@]}"; do
    signal_tree "$child" "$signal"
  done
  kill -s "$signal" "$pid" 2>/dev/null || :
}

stop_active_child() {
  local pid

  [[ -n $ACTIVE_PID ]] || return 0
  pid=$ACTIVE_PID
  ACTIVE_PID=
  signal_tree "$pid" TERM
  signal_tree "$pid" KILL
  wait "$pid" 2>/dev/null || :
}

cleanup() {
  local status=$?

  trap - EXIT INT TERM HUP
  stop_active_child
  if [[ -n $MERCURY_PID ]]; then
    signal_tree "$MERCURY_PID" TERM
    signal_tree "$MERCURY_PID" KILL
    wait "$MERCURY_PID" 2>/dev/null || :
    MERCURY_PID=
  fi
  if [[ $FINISHED -eq 0 ]]; then
    if [[ -n $INTERRUPT_SIGNAL ]]; then
      say "SUMMARY status=interrupted signal=$INTERRUPT_SIGNAL"
    else
      say "SUMMARY status=ended_early rc=$status"
    fi
  fi
  if [[ -n $TMP_DIR ]]; then
    rm -rf "${TMP_DIR:?}"
  fi
  exit "$status"
}

trap cleanup EXIT
trap 'INTERRUPT_SIGNAL=HUP; exit 129' HUP
trap 'INTERRUPT_SIGNAL=INT; exit 130' INT
trap 'INTERRUPT_SIGNAL=TERM; exit 143' TERM

# A foreground sleep delays signal handling.  Every timed wait and every
# long-running command is therefore put in the background and waited for.
sleep_interruptible() {
  local rc

  sleep "$1" &
  ACTIVE_PID=$!
  wait "$ACTIVE_PID"
  rc=$?
  ACTIVE_PID=
  return "$rc"
}

RUN_RC=0
RUN_SECONDS=0
run_capture() {
  local output=$1
  local started finished rc
  shift

  started=$(date +%s)
  "$@" > "$output" 2>&1 &
  ACTIVE_PID=$!
  wait "$ACTIVE_PID"
  rc=$?
  ACTIVE_PID=
  finished=$(date +%s)
  RUN_RC=$rc
  RUN_SECONDS=$((finished - started))
  return "$rc"
}

read_ticks() {
  local stat_file=$1
  local data rest
  local -a fields=()

  IFS= read -r data < "$stat_file" || return 1
  # The rest begins at field 3.  Removing through the last ')' handles any
  # spaces or parentheses in field 2; utime and stime are then indexes 11/12.
  rest=${data##*)}
  read -r -a fields <<< "$rest"
  ((${#fields[@]} > 12)) || return 1
  printf '%s\n' "$((fields[11] + fields[12]))"
}

# Uptime has sub-second resolution and uses the same clock domain on every read.
uptime_seconds() {
  local seconds ignored

  read -r seconds ignored < /proc/uptime || return 1
  [[ $seconds =~ ^[0-9]+([.][0-9]+)?$ ]] || return 1
  printf '%s\n' "$seconds"
}

pid_is_running() {
  local pid=$1
  local data rest state ignored

  kill -0 "$pid" 2>/dev/null || return 1
  if IFS= read -r data < "/proc/$pid/stat" 2>/dev/null; then
    rest=${data##*)}
    read -r state ignored <<< "$rest"
    [[ $state != Z && $state != X && $state != x ]] || return 1
  fi
  return 0
}

STOP_RC=0
STOP_GONE=yes
stop_idle() {
  local pid=$1
  local i

  if pid_is_running "$pid"; then
    kill -TERM "$pid" 2>/dev/null || :
  fi
  for ((i = 0; i < 5; i++)); do
    pid_is_running "$pid" || break
    sleep_interruptible 1 || :
  done
  if pid_is_running "$pid"; then
    kill -KILL "$pid" 2>/dev/null || :
  fi
  wait "$pid" 2>/dev/null
  STOP_RC=$?
  if kill -0 "$pid" 2>/dev/null; then
    STOP_GONE=no
  else
    STOP_GONE=yes
  fi
  MERCURY_PID=
}

idle_log_tail() {
  local log=$1
  local variant=$2
  local pair=$3
  local line

  while IFS= read -r line; do
    line=$(clean_log_text "$line")
    say "IDLE variant=$variant pair=$pair log=\"$line\""
  done < <(tail -n 5 "$log" 2>/dev/null)
}

report_idle_failure() {
  local pid=$1
  local variant=$2
  local pair=$3
  local phase=$4
  local error=$5
  local log=$6
  local status gone

  INCOMPLETE=1
  if pid_is_running "$pid"; then
    stop_idle "$pid"
    status=$STOP_RC
    gone=$STOP_GONE
  else
    wait "$pid" 2>/dev/null
    status=$?
    MERCURY_PID=
    if kill -0 "$pid" 2>/dev/null; then
      gone=no
    else
      gone=yes
    fi
  fi
  say "IDLE variant=$variant pair=$pair phase=$phase error=$error exit_status=$status pid_gone=$gone"
  idle_log_tail "$log" "$variant" "$pair"
}

idle_wait() {
  local pid=$1
  local duration=$2
  local elapsed

  for ((elapsed = 0; elapsed < duration; elapsed++)); do
    pid_is_running "$pid" || return 1
    sleep_interruptible 1 || return 1
  done
  pid_is_running "$pid"
}

snapshot_threads() {
  local pid=$1
  local output=$2
  local stat_file task_dir tid ticks comm
  local count=0

  : > "$output"
  for stat_file in "/proc/$pid/task"/[0-9]*/stat; do
    [[ -r $stat_file ]] || continue
    task_dir=${stat_file%/stat}
    tid=${task_dir##*/}
    ticks=$(read_ticks "$stat_file") || continue
    comm=$(tr -d '\r\n' < "$task_dir/comm" 2>/dev/null) || comm=unknown
    [[ -n $comm ]] || comm=unknown
    comm=${comm//|/_}
    printf '%s|%s|%s\n' "$tid" "$ticks" "$comm" >> "$output"
    count=$((count + 1))
  done
  ((count > 0))
}

file_value() {
  local path=$1
  local value

  if [[ -r $path ]]; then
    value=$(tr -d '\r\n' < "$path" 2>/dev/null)
    [[ -n $value ]] || value=unknown
  else
    value=unknown
  fi
  printf '%s\n' "$value"
}

CPUS=$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || printf '1\n')
[[ $CPUS =~ ^[1-9][0-9]*$ ]] || CPUS=1
CLK_TCK=$(getconf CLK_TCK 2>/dev/null || printf '100\n')
[[ $CLK_TCK =~ ^[1-9][0-9]*$ ]] || CLK_TCK=100

AUDIO_S=${ACQ_FOLD_AUDIO_S:-600}
SETTLE_S=${ACQ_FOLD_SETTLE_S:-20}
IDLE_S=${ACQ_FOLD_IDLE_S:-120}
PORT_TEXT=${ACQ_FOLD_PORT:-18300}
BPORT_TEXT=${ACQ_FOLD_BPORT:-18100}

THROTTLE_AVAILABLE=0
THROTTLE_READ=0
THROTTLE_SEEN=0
if command -v vcgencmd > /dev/null 2>&1; then
  THROTTLE_AVAILABLE=1
fi

health_check() {
  local checkpoint=$1
  local temperature=unavailable
  local throttle=unavailable
  local load value

  if [[ $THROTTLE_AVAILABLE -eq 1 ]]; then
    temperature=$(vcgencmd measure_temp 2>/dev/null || :)
    [[ -n $temperature ]] || temperature=unknown
    throttle=$(vcgencmd get_throttled 2>/dev/null || :)
    [[ -n $throttle ]] || throttle=unknown
    if [[ $throttle == throttled=* ]]; then
      THROTTLE_READ=1
      value=${throttle#throttled=}
      if [[ $value != 0x0 ]]; then
        THROTTLE_SEEN=1
      fi
    fi
  fi
  load=$(file_value /proc/loadavg)
  say "ENV checkpoint=$checkpoint temperature=\"$temperature\" throttle=\"$throttle\" load=\"$load\""
}

BUILD_FAILURES=0
build_step() {
  local name=$1
  local started finished rc
  shift

  {
    printf '\n== %s ==\n' "$name"
    printf 'command:'
    printf ' %q' "$@"
    printf '\n'
  } >> "$BUILD_LOG"
  started=$(date +%s)
  "$@" >> "$BUILD_LOG" 2>&1 &
  ACTIVE_PID=$!
  wait "$ACTIVE_PID"
  rc=$?
  ACTIVE_PID=
  finished=$(date +%s)
  if [[ $rc -eq 0 ]]; then
    say "BUILD step=$name rc=0 seconds=$((finished - started))"
  else
    BUILD_FAILURES=$((BUILD_FAILURES + 1))
    INCOMPLETE=1
    say "BUILD step=$name rc=$rc seconds=$((finished - started)) status=failed log=\"$BUILD_LOG\""
  fi
  return "$rc"
}

skip_build() {
  INCOMPLETE=1
  say "BUILD step=$1 rc=not_run seconds=0 status=skipped reason=$2"
}

# Section 1: machine and source environment.
say "ENV section=machine"
say "ENV date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
say "ENV uname=\"$(uname -srm 2>/dev/null)\""
if [[ -r /proc/device-tree/model ]]; then
  BOARD_MODEL=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null)
  [[ -n $BOARD_MODEL ]] || BOARD_MODEL=unknown
else
  BOARD_MODEL=unknown
fi
say "ENV board_model=\"$BOARD_MODEL\""
say "ENV cpu_count=$CPUS"
TOTAL_RAM=$(awk '/^MemTotal:/ {print $2; exit}' /proc/meminfo 2>/dev/null)
[[ -n $TOTAL_RAM ]] || TOTAL_RAM=unknown
say "ENV total_ram_kb=$TOTAL_RAM"
CC_BIN=${CC:-cc}
CC_VERSION=$("$CC_BIN" --version 2>/dev/null | head -n 1)
[[ -n $CC_VERSION ]] || CC_VERSION=unknown
say "ENV compiler=\"$CC_VERSION\""
if command -v git > /dev/null 2>&1; then
  GIT_COMMIT=$(git rev-parse HEAD 2>/dev/null || :)
  GIT_BRANCH=$(git rev-parse --abbrev-ref HEAD 2>/dev/null || :)
  GIT_DESCRIBE=$(git describe --always --dirty 2>/dev/null || :)
else
  GIT_COMMIT=
  GIT_BRANCH=
  GIT_DESCRIBE=
fi
[[ -n $GIT_COMMIT ]] || GIT_COMMIT=unknown
[[ -n $GIT_BRANCH ]] || GIT_BRANCH=unknown
[[ -n $GIT_DESCRIBE ]] || GIT_DESCRIBE=unknown
say "ENV git_commit=$GIT_COMMIT git_branch=\"$GIT_BRANCH\" git_describe=\"$GIT_DESCRIBE\""
say "ENV cpu_governor=\"$(file_value /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)\""
say "ENV cpu_current_freq=\"$(file_value /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq)\""
health_check initial

# Section 2: each dependency is built separately so failures remain local.
MODEM_OK=0
MERCURY_OK=0
PROBE_OK=0
declare -a TESTS=(test_ofdm_acq test_acq_fold_switch test_ofdm_acq_fold)
declare -A TEST_BUILT=()
for test_name in "${TESTS[@]}"; do
  TEST_BUILT["$test_name"]=0
done

if build_step modem_library make -C modem/freedv libfreedvdata.a -j"$CPUS"; then
  MODEM_OK=1
fi
if [[ $MODEM_OK -eq 1 ]]; then
  if build_step mercury make -j"$CPUS"; then
    if [[ -x ./mercury ]]; then
      MERCURY_OK=1
    else
      BUILD_FAILURES=$((BUILD_FAILURES + 1))
      say "BUILD step=mercury_binary_check rc=1 seconds=0 status=failed reason=binary_missing"
    fi
  fi
  if build_step idle_cpu_probe make -C utils idle_cpu_probe -j"$CPUS"; then
    if [[ -x utils/idle_cpu_probe ]]; then
      PROBE_OK=1
    else
      BUILD_FAILURES=$((BUILD_FAILURES + 1))
      say "BUILD step=idle_cpu_probe_binary_check rc=1 seconds=0 status=failed reason=binary_missing"
    fi
  fi
  for test_name in "${TESTS[@]}"; do
    if build_step "$test_name" make -C tests "$test_name" -j"$CPUS"; then
      TEST_BUILT["$test_name"]=1
    fi
  done
else
  skip_build mercury no_modem_library
  skip_build idle_cpu_probe no_modem_library
  for test_name in "${TESTS[@]}"; do
    skip_build "$test_name" no_modem_library
  done
fi

# Section 3: tests run from their own directory, as their build rules expect.
health_check before_tests
TEST_PASSED=0
TEST_FAILED=0
TEST_NOT_BUILT=0
for test_name in "${TESTS[@]}"; do
  if [[ ${TEST_BUILT[$test_name]} -eq 0 || ! -x tests/$test_name ]]; then
    say "TEST name=$test_name rc=not_run seconds=0 status=not_built summary=not_available"
    TEST_NOT_BUILT=$((TEST_NOT_BUILT + 1))
    INCOMPLETE=1
    continue
  fi

  test_log=$TMP_DIR/${test_name}.log
  test_started=$(date +%s)
  (
    cd tests || exit 125
    "./$test_name"
  ) > "$test_log" 2>&1 &
  ACTIVE_PID=$!
  wait "$ACTIVE_PID"
  test_rc=$?
  ACTIVE_PID=
  test_finished=$(date +%s)
  test_seconds=$((test_finished - test_started))
  test_summary=$(awk '/[0-9]+ Tests [0-9]+ Failures [0-9]+ Ignored/ {line=$0} END {sub(/[[:space:]]+$/, "", line); print line}' "$test_log")
  test_summary=$(clean_log_text "$test_summary")
  [[ -n $test_summary ]] || test_summary=not_found
  skip_text=
  while IFS= read -r skip_line; do
    skip_line=$(clean_log_text "$skip_line")
    skip_text+="${skip_text:+ | }$skip_line"
  done < <(grep 'SKIP' "$test_log" 2>/dev/null || :)
  if [[ -n $skip_text ]]; then
    say "TEST name=$test_name rc=$test_rc seconds=$test_seconds summary=\"$test_summary\" skip=\"$skip_text\""
  else
    say "TEST name=$test_name rc=$test_rc seconds=$test_seconds summary=\"$test_summary\""
  fi
  if [[ $test_rc -eq 0 ]]; then
    TEST_PASSED=$((TEST_PASSED + 1))
  else
    TEST_FAILED=$((TEST_FAILED + 1))
    INCOMPLETE=1
    while IFS= read -r test_log_line; do
      test_log_line=$(clean_log_text "$test_log_line")
      say "TEST name=$test_name log=\"$test_log_line\""
    done < <(tail -n 5 "$test_log" 2>/dev/null)
  fi
done

# Section 4: alternate sides within each pair to reduce thermal bias.
health_check before_probe
PROBE_SUMMARY_FILE=$TMP_DIR/probe_summary.txt
: > "$PROBE_SUMMARY_FILE"

run_probe_mode() {
  local mode=$1
  local pairs=$2
  local threshold=$3
  local mode_table=$TMP_DIR/probe_${mode}.table
  local pair variant log rc wall fold_state row_count line
  local row_threshold tool_cpu_pct cpu_s syncs syncs_per_h frames frames_per_h
  local cpu_pct mean_data off_mean on_mean ratio off_count on_count
  local probe_run_failed=0
  local on_fold_state=
  local unbalanced=0
  local mean_warning=
  local -a probe_args=()

  : > "$mode_table"
  for ((pair = 1; pair <= pairs; pair++)); do
    for variant in off on; do
      log=$TMP_DIR/probe_${mode}_${pair}_${variant}.log
      probe_args=("$mode" "$AUDIO_S" "$threshold")
      if [[ $variant == on ]]; then
        run_capture "$log" env MERCURY_RX_ACQ_FOLD=1 \
          utils/idle_cpu_probe "${probe_args[@]}"
      else
        run_capture "$log" env -u MERCURY_RX_ACQ_FOLD \
          utils/idle_cpu_probe "${probe_args[@]}"
      fi
      rc=$RUN_RC
      wall=$RUN_SECONDS
      if [[ $rc -ne 0 ]]; then
        probe_run_failed=1
        INCOMPLETE=1
        say "PROBE mode=$mode variant=$variant pair=$pair audio_s=$AUDIO_S rc=$rc wall_s=$wall error=probe_failed"
        while IFS= read -r line; do
          line=$(clean_log_text "$line")
          say "PROBE mode=$mode variant=$variant pair=$pair log=\"$line\""
        done < <(tail -n 5 "$log" 2>/dev/null)
        continue
      fi

      fold_state=$(awk -F': ' '/^acquisition fold:/ {print $2; exit}' "$log")
      [[ -n $fold_state ]] || fold_state=not_reported
      fold_state=${fold_state// /_}
      fold_state=${fold_state//,/}
      if [[ $variant == on ]]; then
        if [[ -z $on_fold_state ]]; then
          on_fold_state=$fold_state
        elif [[ $on_fold_state != "$fold_state" ]]; then
          on_fold_state=mixed
        fi
      fi
      row_count=$(awk '
        NF == 7 && $1 ~ /^[0-9]+([.][0-9]+)?$/ {rows++}
        END {print rows + 0}' "$log")
      if [[ $row_count -ne 1 ]]; then
        probe_run_failed=1
        INCOMPLETE=1
        say "PROBE mode=$mode variant=$variant pair=$pair audio_s=$AUDIO_S rc=0 wall_s=$wall error=unexpected_row_count rows=$row_count"
        continue
      fi
      while IFS='|' read -r row_threshold tool_cpu_pct cpu_s syncs syncs_per_h frames frames_per_h; do
        cpu_pct=$(awk -v cpu="$cpu_s" -v audio="$AUDIO_S" 'BEGIN {printf "%.2f", 100 * cpu / audio}')
        say "PROBE mode=$mode variant=$variant pair=$pair audio_s=$AUDIO_S threshold=$row_threshold fold=$fold_state rc=0 wall_s=$wall cpu_s=$cpu_s cpu_pct=$cpu_pct tool_cpu_pct=$tool_cpu_pct false_syncs=$syncs syncs_per_h=$syncs_per_h frames=$frames frames_per_h=$frames_per_h"
        printf '%s|%s|%s\n' "$variant" "$cpu_pct" "$cpu_s" >> "$mode_table"
      done < <(awk '
        NF == 7 && $1 ~ /^[0-9]+([.][0-9]+)?$/ {
          printf "%s|%s|%s|%s|%s|%s|%s\n", $1, $2, $3, $4, $5, $6, $7
        }' "$log")
    done
  done

  mean_data=$(awk -F'|' '
    $1 == "off" {off += $2; noff++}
    $1 == "on" {on += $2; non++}
    END {
      if (noff) off_mean = sprintf("%.2f", off / noff); else off_mean = "NA"
      if (non) on_mean = sprintf("%.2f", on / non); else on_mean = "NA"
      if (noff && non && off > 0)
        ratio = sprintf("%.4f", (on / non) / (off / noff))
      else
        ratio = "NA"
      printf "%s|%s|%s|%d|%d", off_mean, on_mean, ratio, noff, non
    }' "$mode_table")
  IFS='|' read -r off_mean on_mean ratio off_count on_count <<< "$mean_data"
  if [[ $probe_run_failed -eq 1 || $off_count -ne $on_count ]]; then
    unbalanced=1
    INCOMPLETE=1
    mean_warning=" warning=unbalanced_samples"
  fi
  [[ -n $on_fold_state ]] || on_fold_state=not_reported
  say "PROBE mean mode=$mode audio_s=$AUDIO_S pairs=$pairs off_cpu_pct=$off_mean on_cpu_pct=$on_mean ratio_on_off=$ratio samples_off=$off_count samples_on=$on_count fold_on_state=$on_fold_state$mean_warning"
  printf '%s|%s|%s|%s|%s|%s|%s|%s\n' "$mode" "$off_mean" "$on_mean" "$ratio" "$off_count" "$on_count" "$on_fold_state" "$unbalanced" >> "$PROBE_SUMMARY_FILE"
}

PROBE_ENABLED=1
if [[ $PROBE_OK -ne 1 ]]; then
  PROBE_ENABLED=0
  INCOMPLETE=1
  say "PROBE status=skipped reason=probe_not_built"
fi
if [[ ! $AUDIO_S =~ ^[0-9]+([.][0-9]+)?$ ]]; then
  PROBE_ENABLED=0
  INCOMPLETE=1
  say "PROBE status=skipped reason=invalid_audio_seconds value=\"$AUDIO_S\""
elif ! awk -v audio="$AUDIO_S" 'BEGIN {exit !(audio >= 10)}'; then
  PROBE_ENABLED=0
  INCOMPLETE=1
  say "PROBE status=skipped reason=audio_seconds_below_10 value=\"$AUDIO_S\""
fi
if [[ $PROBE_ENABLED -eq 1 ]]; then
  run_probe_mode DATAC16 3 0.40
  run_probe_mode DATAC15 1 0.40
  run_probe_mode DATAC1 1 0.10
  run_probe_mode DATAC17 1 0.10
  run_probe_mode DATAC4 1 0.50
fi

# Section 5: the real idle program, with explicit ini state and a clean environment.
health_check before_idle
IDLE_TABLE=$TMP_DIR/idle.table
: > "$IDLE_TABLE"
IDLE_ON_FOLD_LOG=0
IDLE_OFF_FOLD_LOG=0

run_idle() {
  local variant=$1
  local pair=$2
  local fold_value pid log ini start_ticks end_ticks delta cpu_pct
  local start_time end_time window_s
  local start_threads end_threads top_threads status rss vmdata hwm threads
  local fold_line fold_log stop_rc gone
  local pct tid comm ticks

  if [[ $variant == on ]]; then
    fold_value=true
    ini=$TMP_DIR/fold_on.ini
  else
    fold_value=false
    ini=$TMP_DIR/fold_off.ini
  fi
  log=$TMP_DIR/idle_${pair}_${variant}.log
  : > "$log"

  env -u MERCURY_RX_ACQ_FOLD \
    ./mercury -x null -C "$ini" -p "$PORT" -b "$BPORT" > "$log" 2>&1 &
  MERCURY_PID=$!
  pid=$MERCURY_PID

  if ! idle_wait "$pid" "$SETTLE_S"; then
    report_idle_failure "$pid" "$variant" "$pair" settle process_exited "$log"
    return 0
  fi
  if ! start_time=$(uptime_seconds); then
    report_idle_failure "$pid" "$variant" "$pair" start_stats clock_unavailable "$log"
    return 0
  fi
  if ! start_ticks=$(read_ticks "/proc/$pid/stat"); then
    report_idle_failure "$pid" "$variant" "$pair" start_stats stats_unavailable "$log"
    return 0
  fi
  start_threads=$TMP_DIR/idle_${pair}_${variant}.threads.start
  end_threads=$TMP_DIR/idle_${pair}_${variant}.threads.end
  top_threads=$TMP_DIR/idle_${pair}_${variant}.threads.top
  if ! snapshot_threads "$pid" "$start_threads"; then
    report_idle_failure "$pid" "$variant" "$pair" start_stats threads_unavailable "$log"
    return 0
  fi

  if ! idle_wait "$pid" "$IDLE_S"; then
    report_idle_failure "$pid" "$variant" "$pair" measurement_window process_exited "$log"
    return 0
  fi
  if ! end_ticks=$(read_ticks "/proc/$pid/stat"); then
    report_idle_failure "$pid" "$variant" "$pair" end_stats stats_unavailable "$log"
    return 0
  fi
  if ! end_time=$(uptime_seconds); then
    report_idle_failure "$pid" "$variant" "$pair" end_stats clock_unavailable "$log"
    return 0
  fi
  if ! snapshot_threads "$pid" "$end_threads"; then
    report_idle_failure "$pid" "$variant" "$pair" end_stats threads_unavailable "$log"
    return 0
  fi
  if ! status=$(awk '
    /^VmRSS:/ {rss=$2; have_rss=1}
    /^VmData:/ {data=$2; have_data=1}
    /^VmHWM:/ {hwm=$2; have_hwm=1}
    /^Threads:/ {threads=$2; have_threads=1}
    END {
      if (!have_rss || !have_data || !have_hwm || !have_threads) exit 1
      printf "%s %s %s %s\n", rss, data, hwm, threads
    }' "/proc/$pid/status" 2>/dev/null); then
    report_idle_failure "$pid" "$variant" "$pair" end_stats status_unavailable "$log"
    return 0
  fi
  read -r rss vmdata hwm threads <<< "$status"
  delta=$((end_ticks - start_ticks))
  if [[ $delta -lt 0 ]]; then
    report_idle_failure "$pid" "$variant" "$pair" end_stats invalid_cpu_delta "$log"
    return 0
  fi
  if ! window_s=$(awk -v start="$start_time" -v end="$end_time" \
    'BEGIN {elapsed=end-start; if (elapsed <= 0) exit 1; printf "%.3f", elapsed}'); then
    report_idle_failure "$pid" "$variant" "$pair" end_stats invalid_window "$log"
    return 0
  fi
  cpu_pct=$(awk -v ticks="$delta" -v tck="$CLK_TCK" -v seconds="$window_s" \
    'BEGIN {printf "%.2f", 100 * ticks / tck / seconds}')

  # Only threads present in both snapshots have a delta over the full window.
  awk -F'|' -v tck="$CLK_TCK" -v seconds="$window_s" '
    FILENAME == ARGV[1] {
      start[$1]=$2
      start_name[$1]=$3
      next
    }
    ($1 in start) {
      delta=$2-start[$1]
      if (delta < 0) next
      name=$3
      if (name == "") name=start_name[$1]
      printf "%.2f|%s|%s|%d\n", 100 * delta / tck / seconds, $1, name, delta
    }' "$start_threads" "$end_threads" |
    sort -t'|' -k1,1nr | head -n 5 > "$top_threads"

  fold_line=$(grep -m1 'acquisition fold on:' "$log" 2>/dev/null || :)
  fold_line=$(clean_log_text "$fold_line")
  if [[ -n $fold_line ]]; then
    fold_log=yes
    if [[ $variant == on ]]; then
      IDLE_ON_FOLD_LOG=$((IDLE_ON_FOLD_LOG + 1))
    else
      IDLE_OFF_FOLD_LOG=$((IDLE_OFF_FOLD_LOG + 1))
    fi
  else
    fold_log=no
  fi

  stop_idle "$pid"
  stop_rc=$STOP_RC
  gone=$STOP_GONE
  if [[ $fold_log == yes ]]; then
    say "IDLE variant=$variant pair=$pair ini_fold=$fold_value port=$PORT bport=$BPORT settle_s=$SETTLE_S idle_s=$IDLE_S window_s=$window_s cpu_ticks=$delta clk_tck=$CLK_TCK cpu_pct=$cpu_pct rss_kb=$rss vmdata_kb=$vmdata hwm_kb=$hwm threads=$threads fold_log=$fold_log fold_log_text=\"$fold_line\" exit_status=$stop_rc pid_gone=$gone"
  else
    say "IDLE variant=$variant pair=$pair ini_fold=$fold_value port=$PORT bport=$BPORT settle_s=$SETTLE_S idle_s=$IDLE_S window_s=$window_s cpu_ticks=$delta clk_tck=$CLK_TCK cpu_pct=$cpu_pct rss_kb=$rss vmdata_kb=$vmdata hwm_kb=$hwm threads=$threads fold_log=$fold_log exit_status=$stop_rc pid_gone=$gone"
  fi
  while IFS='|' read -r pct tid comm ticks; do
    [[ -n $tid ]] || continue
    say "IDLE thread variant=$variant pair=$pair tid=$tid name=\"$comm\" window_s=$window_s cpu_ticks=$ticks cpu_pct=$pct"
  done < "$top_threads"
  printf '%s|%s|%s|%s|%s\n' "$variant" "$cpu_pct" "$rss" "$vmdata" "$hwm" >> "$IDLE_TABLE"
}

IDLE_ENABLED=1
IDLE_SKIP_REASON=
if [[ $MERCURY_OK -ne 1 ]]; then
  IDLE_ENABLED=0
  IDLE_SKIP_REASON=mercury_not_built
fi
if [[ ! $SETTLE_S =~ ^[0-9]+$ ]]; then
  IDLE_ENABLED=0
  IDLE_SKIP_REASON=invalid_settle_seconds
fi
if [[ ! $IDLE_S =~ ^[1-9][0-9]*$ ]]; then
  IDLE_ENABLED=0
  IDLE_SKIP_REASON=invalid_idle_seconds
fi
if [[ ! $PORT_TEXT =~ ^[0-9]+$ || ! $BPORT_TEXT =~ ^[0-9]+$ ]]; then
  IDLE_ENABLED=0
  IDLE_SKIP_REASON=invalid_port
  PORT=0
  BPORT=0
else
  PORT=$((10#$PORT_TEXT))
  BPORT=$((10#$BPORT_TEXT))
  if ((PORT < 1 || PORT > 65534 || BPORT < 1 || BPORT > 65535)); then
    IDLE_ENABLED=0
    IDLE_SKIP_REASON=port_out_of_range
  elif ((BPORT == PORT || BPORT == PORT + 1)); then
    IDLE_ENABLED=0
    IDLE_SKIP_REASON=ports_not_distinct
  fi
fi
if [[ $IDLE_ENABLED -eq 1 ]]; then
  SETTLE_S=$((10#$SETTLE_S))
  IDLE_S=$((10#$IDLE_S))
  cat > "$TMP_DIR/fold_off.ini" <<'EOF_INI'
[main]

[audio]
rx_acq_fold = false
EOF_INI
  cat > "$TMP_DIR/fold_on.ini" <<'EOF_INI'
[main]

[audio]
rx_acq_fold = true
EOF_INI
  for ((idle_pair = 1; idle_pair <= 3; idle_pair++)); do
    run_idle off "$idle_pair"
    run_idle on "$idle_pair"
  done
else
  INCOMPLETE=1
  say "IDLE status=skipped reason=${IDLE_SKIP_REASON:-configuration_error}"
fi

idle_mean_data=$(awk -F'|' '
  $1 == "off" {
    cpu0 += $2; rss0 += $3; data0 += $4; hwm0 += $5; n0++
  }
  $1 == "on" {
    cpu1 += $2; rss1 += $3; data1 += $4; hwm1 += $5; n1++
  }
  END {
    if (n0) {
      mc0=sprintf("%.2f",cpu0/n0); mr0=sprintf("%.1f",rss0/n0)
      md0=sprintf("%.1f",data0/n0); mh0=sprintf("%.1f",hwm0/n0)
    } else {mc0="NA"; mr0="NA"; md0="NA"; mh0="NA"}
    if (n1) {
      mc1=sprintf("%.2f",cpu1/n1); mr1=sprintf("%.1f",rss1/n1)
      md1=sprintf("%.1f",data1/n1); mh1=sprintf("%.1f",hwm1/n1)
    } else {mc1="NA"; mr1="NA"; md1="NA"; mh1="NA"}
    if (n0 && n1) {
      dc=sprintf("%.2f",cpu1/n1-cpu0/n0)
      dd=sprintf("%.1f",data1/n1-data0/n0)
    } else {dc="NA"; dd="NA"}
    printf "%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%d|%d", \
      mc0,mc1,dc,mr0,mr1,md0,md1,dd,mh0,mh1,n0,n1
  }' "$IDLE_TABLE")
IFS='|' read -r IDLE_OFF_CPU IDLE_ON_CPU IDLE_DELTA_CPU \
  IDLE_OFF_RSS IDLE_ON_RSS IDLE_OFF_DATA IDLE_ON_DATA IDLE_DATA_DELTA \
  IDLE_OFF_HWM IDLE_ON_HWM IDLE_RUNS_OFF IDLE_RUNS_ON <<< "$idle_mean_data"
say "IDLE mean runs_off=$IDLE_RUNS_OFF runs_on=$IDLE_RUNS_ON off_cpu_pct=$IDLE_OFF_CPU on_cpu_pct=$IDLE_ON_CPU delta_cpu_pct=$IDLE_DELTA_CPU off_rss_kb=$IDLE_OFF_RSS on_rss_kb=$IDLE_ON_RSS off_vmdata_kb=$IDLE_OFF_DATA on_vmdata_kb=$IDLE_ON_DATA vmdata_delta_kb=$IDLE_DATA_DELTA off_hwm_kb=$IDLE_OFF_HWM on_hwm_kb=$IDLE_ON_HWM"

# Section 6: repeat the comparison inputs and the health verdict.
health_check end
if [[ $TEST_FAILED -eq 0 && $TEST_NOT_BUILT -eq 0 && $TEST_PASSED -eq 3 ]]; then
  TEST_RESULT=pass
else
  TEST_RESULT=fail
fi
say "SUMMARY build_failures=$BUILD_FAILURES tests_result=$TEST_RESULT tests_passed=$TEST_PASSED tests_failed=$TEST_FAILED tests_not_built=$TEST_NOT_BUILT"
if [[ -s $PROBE_SUMMARY_FILE ]]; then
  while IFS='|' read -r summary_mode summary_off summary_on summary_ratio summary_noff summary_non summary_fold_state summary_unbalanced; do
    summary_warning=
    if [[ $summary_unbalanced -eq 1 ]]; then
      summary_warning=" warning=unbalanced_samples"
    fi
    say "SUMMARY probe_mode=$summary_mode off_cpu_pct=$summary_off on_cpu_pct=$summary_on ratio_on_off=$summary_ratio samples_off=$summary_noff samples_on=$summary_non fold_on_state=$summary_fold_state$summary_warning"
  done < "$PROBE_SUMMARY_FILE"
else
  say "SUMMARY probe=not_measured"
fi
say "SUMMARY idle_runs_off=$IDLE_RUNS_OFF idle_runs_on=$IDLE_RUNS_ON idle_off_cpu_pct=$IDLE_OFF_CPU idle_on_cpu_pct=$IDLE_ON_CPU idle_delta_cpu_pct=$IDLE_DELTA_CPU idle_vmdata_delta_kb=$IDLE_DATA_DELTA"
say "SUMMARY idle_fold_log_on_runs=$IDLE_ON_FOLD_LOG idle_off_runs_with_fold_log=$IDLE_OFF_FOLD_LOG"
if [[ $THROTTLE_AVAILABLE -eq 0 ]]; then
  say "SUMMARY throttling=unknown reason=vcgencmd_not_available"
elif [[ $THROTTLE_SEEN -eq 1 ]]; then
  say "SUMMARY throttling=seen"
elif [[ $THROTTLE_READ -eq 0 ]]; then
  say "SUMMARY throttling=unknown reason=no_valid_reading"
else
  say "SUMMARY throttling=not_seen"
fi
say "SUMMARY report=\"$REPORT\" build_log=\"$BUILD_LOG\""
if [[ $INCOMPLETE -eq 0 && $BUILD_FAILURES -eq 0 && $TEST_RESULT == pass ]]; then
  RESULT=complete
  RESULT_STATUS=0
else
  RESULT=incomplete
  RESULT_STATUS=1
fi
say "SUMMARY result=$RESULT"
say "ALL DONE"
FINISHED=1
exit "$RESULT_STATUS"
