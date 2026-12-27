#!/bin/sh
# Trace validation of SessionTeardown over the two-FSM sim: for each seed,
# tests/sim/teardown_trace writes TraceData.tla and TLC checks that the run is
# a behaviour of the spec (TraceTeardown.tla).
#
#   specs/teardown/trace_check.sh [first_seed] [last_seed] [per who sessions]
#
# Without the last three, each seed picks its own (teardown_trace).
#
# Exit 0: strict matches; 1: rejection; 2: tool error; 3: partial or no
# teardown coverage. A rejection takes precedence over partial coverage.
# Retain the full input for each rejected or partial trace.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
jar=${TLA2TOOLS:-/opt/TLA+Toolbox/tla2tools.jar}
meta=${TLC_METADIR:-${TMPDIR:-$HOME/.cache}/tlc-teardown-trace}
first=${1:-1}; last=${2:-$first}
if [ "$#" -ge 2 ]; then shift 2; else set --; fi
[ "$first" -le "$last" ] || { echo "expected an ascending seed range" >&2; exit 2; }
seeds=$(seq "$first" "$last") || exit 2
[ -n "$seeds" ] || exit 2
make -s -C "$root/tests" teardown_trace || exit 2
mkdir -p "$meta" || exit 2
cd "$here" || exit 2
bad=0 partial=0 joined=0 neither=0 one=0
for seed in $seeds; do
    "$root/tests/teardown_trace" "$seed" "$@" > TraceData.tla || exit 2
    args=$(sed -n 's/^\\\* teardown_trace //p' TraceData.tla)
    out=$(java -XX:+UseParallelGC -cp "$jar" tlc2.TLC -workers 1 -metadir "$meta" \
              -noGenerateSpecTE -config TraceTeardown.cfg TraceTeardown.tla 2>&1)
    status=$?
    furthest=$(echo "$out" | sed -n 's/.*<<"furthest row", \([0-9]*\), "of", \([0-9]*\)>>.*/\1 \2/p' | tail -1)
    if [ "$status" -eq 12 ] && echo "$out" | grep -q "Invariant TraceNotDone is violated"; then
        matched=1
    elif [ "$status" -eq 0 ] && echo "$out" | grep -q "No error has been found"; then
        matched=0
    else
        echo "seed $seed: TLC failed"; echo "$out" | grep -A5 Error | head -20; exit 2
    fi
    [ -n "$furthest" ] || exit 2
    k=${furthest% *} rows=${furthest#* }
    [ "$matched" -eq 0 ] || [ "$k" = "$rows" ] || exit 2

    # Observe the real joins, not the projected "conn" (also ACCEPTING).
    # Only a final, caller-only attempt with a recorded fallback expiry
    # can explain a mismatch. TLC always sees the full, unedited trace.
    counts=$(awk '
        $1 == "TNS" { wanted = $3 }
        $2 == "attempt" {
            if ($3 != ++n || NF != 11) exit 2
            if ($7 && $9) both++
            else if (!$7 && !$9) neither++
            else {
                one++
                if ($7 && n == wanted && $11 > $5) { prefix = $5; expiry = $11 }
            }
        }
        END {
            if (!n || n != wanted) exit 2
            print both+0, neither+0, one+0, prefix+0, expiry+0
        }' TraceData.tla) || exit 2
    read -r j f u prefix expiry <<EOF
$counts
EOF
    joined=$((joined+j)); neither=$((neither+f)); one=$((one+u))
    result="seed $seed ($args):"
    if [ "$matched" = 1 ] && [ "$j" -gt 0 ] && [ "$u" = 0 ]; then
        echo "$result ok, $rows rows ($j joined, $f neither)"
        continue
    elif [ "$matched" = 0 ] && { [ "$u" != 1 ] || [ "$k" != "$expiry" ]; }; then
        echo "$result REJECTED after row $k of $rows"
        bad=1
    elif [ "$prefix" -gt 1 ] && [ "$j" -gt 0 ] && [ "$u" = 1 ]; then
        echo "$result PARTIAL: $prefix rows before the unjoined CALL checked; strict $k/$rows"
        partial=3
    else
        echo "$result teardown not checked ($j joined, $f failed calls, $u one-sided; strict $k/$rows)"
        partial=3
    fi
    cp TraceData.tla "TraceData_$seed.tla" || exit 2
done
rm -f TraceData.tla
echo "attempts: $joined joined, $neither neither, $one one-sided"
[ "$bad" = 0 ] || exit 1
exit $partial
