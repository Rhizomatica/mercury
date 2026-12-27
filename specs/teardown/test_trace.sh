#!/bin/sh
# Fixed-seed checks for teardown_trace (Linux/glibc rand, default options).
# Run by hand: sh specs/teardown/test_trace.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
jar=${TLA2TOOLS:-/opt/TLA+Toolbox/tla2tools.jar}
make -s -C "$root/tests" teardown_trace
trace=$root/tests/teardown_trace
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
cp "$here/SessionTeardown.tla" "$here/TraceTeardown.tla" "$here/TraceTeardown.cfg" .

# Count attempts, not distinct session ids (49 and 203 mabort reuse one).
{
    for seed in $(seq 1 160); do "$trace" "$seed"; done
    for who in M S both mabort sabort; do
        for seed in $(seq 201 210); do "$trace" "$seed" 0.5 "$who" 2; done
    done
} > all
awk '
    $2 == "attempt" {
        if ($7 && $9) both++
        else if (!$7 && !$9) neither++
        else if ($7 && !$9 && $11) expired++
        else exit 1
    }
    END {
        print both+0, "joined,", neither+0, "neither,", expired+0, "caller only"
        if (both != 315 || neither != 26 || expired != 1) exit 1
    }' all
"$trace" 201 0.5 mabort 2 > raw
grep -Fxq '\* attempt 1 before 1 caller 1 callee 1 expiry 0' raw
grep -Fxq '\* attempt 2 before 9 caller 1 callee 0 expiry 12' raw

# Positive control: the full first call. Negative control: after both
# actually joined, let S silently disappear while M is still connected.
for trial in first silent; do
    awk -v trial="$trial" '
        /^  \[st / {
            n++
            if (trial == "silent" && n == 4) {
                if ($0 !~ /M \|-> "conn", S \|-> "conn"/) exit 1
                print; sub(/S \|-> "conn"/, "S |-> \"idle\"")
            } else if (n != 9) { print; next }
            sub(/,$/, ""); print; print ">>\n===="; exit
        }
        { print }' raw > TraceData.tla
    rc=0
    java -cp "$jar" tlc2.TLC -workers 1 -metadir "$tmp/meta" -noGenerateSpecTE \
        -config TraceTeardown.cfg TraceTeardown.tla > log 2>&1 || rc=$?
    if [ "$trial" = first ]; then
        [ "$rc" -eq 12 ] && grep -q 'Invariant TraceNotDone is violated' log || exit 1
        grep -F '<<"furthest row", 9, "of", 9>>' log
    else
        [ "$rc" -eq 0 ]
        grep -F '<<"furthest row", 4, "of", 5>>' log
    fi
done
