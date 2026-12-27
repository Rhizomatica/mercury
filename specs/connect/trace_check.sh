#!/bin/sh
# Trace validation of ConnectHandshake over the two-FSM sim: for each seed,
# tests/sim/connect_trace writes TraceData.tla and TLC checks that the run is
# a behaviour of the spec (TraceHandshake.tla).
#
#   specs/connect/trace_check.sh [first_seed] [last_seed] [per connects calls]
#
# Without the last three, each seed picks its own (connect_trace).
# TRACE_RECOVERY=1 diagnoses rejected runs without changing the verdict.
#
# Prints a line a seed: "ok" (the whole trace matched) or "REJECTED after
# row k of n" (no behaviour of the spec goes on to row k+1), and keeps a
# rejected trace as TraceData_<seed>.tla.  Exits 1 if any was rejected.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
jar=${TLA2TOOLS:-/opt/TLA+Toolbox/tla2tools.jar}
meta=${TLC_METADIR:-${TMPDIR:-$HOME/.cache}/tlc-trace}
first=${1:-1}; last=${2:-$first}
if [ "$#" -ge 2 ]; then shift 2; else set --; fi

check_trace() {
    java -XX:+UseParallelGC -cp "$jar" tlc2.TLC -workers 1 -metadir "$meta" \
        -noGenerateSpecTE -config "$1" TraceHandshake.tla 2>&1
}

matched() {
    [ "$status" -eq 12 ] && echo "$out" | grep -q "Invariant TraceNotDone is violated"
}
make -s -C "$root/tests" connect_trace || exit 2
mkdir -p "$meta"
cd "$here" || exit 2
bad=0
for seed in $(seq "$first" "$last"); do
    "$root/tests/connect_trace" "$seed" "$@" > TraceData.tla || exit 2
    args=$(sed -n 's/^\\\* connect_trace //p' TraceData.tla)
    out=$(check_trace TraceHandshake.cfg); status=$?
    furthest=$(echo "$out" | sed -n 's/.*<<"furthest row", \([0-9]*\), "of", \([0-9]*\)>>.*/\1 \2/p' | tail -1)
    if matched; then
        echo "seed $seed ($args): ok, ${furthest#* } rows"
    elif [ "$status" -eq 0 ] && [ -n "$furthest" ]; then
        echo "seed $seed ($args): REJECTED after row ${furthest% *} of ${furthest#* }"
        cp TraceData.tla "TraceData_$seed.tla"
        bad=1
        if [ "${TRACE_RECOVERY:-0}" = 1 ]; then
            out=$(check_trace TraceRecovery.cfg); status=$?
            if matched; then
                echo "seed $seed: recovery outlasted fallback (still rejected)"
            elif [ "$status" -ne 0 ]; then
                echo "seed $seed: diagnostic TLC failed"; echo "$out" | grep -A5 Error | head -20; exit 2
            fi
        fi
    else
        echo "seed $seed: TLC failed"; echo "$out" | grep -A5 Error | head -20; exit 2
    fi
done
rm -f TraceData.tla
exit $bad
