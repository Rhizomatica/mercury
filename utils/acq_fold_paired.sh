#!/bin/bash
# Run the deterministic stock/folded acquisition comparison over the nine
# standard stream cases.  Each case prints its differing-window lines and one
# PAIRED summary; the script preserves case order even with parallel jobs and
# finishes with an aggregate TOTAL line.
#
#   usage: utils/acq_fold_paired.sh [--quick] [--jobs N]
#     --quick  : divide NOISE_FRAMES and BURSTS by 40 (integer division)
#     --jobs N : run N cases concurrently (default 1)
#
# Full run measured: --jobs 4: 37 min 41 s wall, 141 min of CPU, 1010642 windows in nine cases, about 33 hours of audio; result: 1 differing window, a near tie, 0 real differences; with --jobs 1: about the CPU time, 2 h 21 min.
# Quick run measured: --quick --jobs 4: 54 s wall, 25243 windows, 0 differing.
# Machine: 4 virtual cores, Intel Xeon at 2.10 GHz, gcc 13.3, Linux x86-64, nothing else running.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
TOOL="$HERE/acq_fold_paired"

usage() {
    echo "usage: $0 [--quick] [--jobs N]" >&2
}

QUICK=0
JOBS=1
while [ "$#" -gt 0 ]; do
    case "$1" in
        --quick)
            QUICK=1
            shift
            ;;
        --jobs)
            if [ "$#" -lt 2 ]; then
                usage
                exit 2
            fi
            JOBS=$2
            shift 2
            ;;
        *)
            usage
            exit 2
            ;;
    esac
done

case "$JOBS" in
    ''|*[!0-9]*)
        usage
        exit 2
        ;;
esac
if [ "$JOBS" -lt 1 ]; then
    usage
    exit 2
fi

# Always run make: both Makefiles know when a target is out of date, and the
# library's knows which FFT backend (FFTW or kiss_fft) it was built with.  A
# "build only if the file is missing" test skips that check, so after a switch
# of FREEDV_FFTW the old tool, still linked to the other backend, would run
# and both comparisons would exercise the same implementation.  The tool's
# Makefile rule supplies the internal OFDM include paths and links the same
# data-modem archive.
make -C "$ROOT/modem/freedv" libfreedvdata.a >/dev/null || exit 1
make -C "$HERE" acq_fold_paired >/dev/null || exit 1

CASES=(
    "DATAC16 20000 3000 101"
    "DATAC15 20000 3000 303"
    "DATAC1 12000 1500 404"
    "DATAC17 12000 1500 505"
    "DATAC16 20000 3000 202"
    "DATAC4 8000 1000 606"
    "DATAC3 8000 1000 707"
    "QAM16C2 8000 1000 808"
    "DATAC13 8000 1000 909"
)
N_CASES=${#CASES[@]}

D=$(mktemp -d) || exit 1
trap 'rm -rf "$D"' EXIT

run_case() {
    local idx=$1
    local mode noise bursts seed
    read -r mode noise bursts seed <<< "${CASES[$idx]}"

    if [ "$QUICK" -eq 1 ]; then
        noise=$((noise / 40))
        bursts=$((bursts / 40))
    fi

    "$TOOL" "$mode" "$noise" "$bursts" "$seed" \
        >"$D/case.$idx.out" 2>&1
    printf '%d\n' "$?" >"$D/case.$idx.rc"
    return 0
}

# Keep at most JOBS workers running, but do not print a case until every
# output file is ready.  Thus --jobs changes wall time, never the order of the
# report.  Each worker's PID is kept and waited on by name ("wait -n" is
# missing from bash 3.2, the /bin/bash of macOS), oldest first: the pool never
# exceeds JOBS, and the second loop joins every worker, so no result file is
# read before its worker has finished writing it.
pids=()
i=0
head=0
while [ "$i" -lt "$N_CASES" ]; do
    if [ $((i - head)) -ge "$JOBS" ]; then
        wait "${pids[$head]}"
        head=$((head + 1))
        continue
    fi
    run_case "$i" &
    pids[$i]=$!
    i=$((i + 1))
done
while [ "$head" -lt "$N_CASES" ]; do
    wait "${pids[$head]}"
    head=$((head + 1))
done

paired_field() {
    printf '%s\n' "$1" | awk -v key="$2" '
        {
            for (i = 1; i <= NF; i++) {
                split($i, a, "=")
                if (a[1] == key) {
                    print a[2]
                    exit
                }
            }
        }'
}

total_windows=0
total_differing=0
total_near_tie=0
total_real_diff=0
total_coarse_chk=0
total_coarse_diff=0
total_coarse_non_tie=0
max_rel="0.000e+00"
failed_cases=0

for ((i = 0; i < N_CASES; i++)); do
    out="$D/case.$i.out"
    cat "$out"

    rc=2
    if [ -f "$D/case.$i.rc" ]; then
        rc=$(cat "$D/case.$i.rc")
    fi
    paired_count=$(grep -c '^PAIRED ' "$out" || true)
    line=$(grep '^PAIRED ' "$out" | tail -n 1)
    case_failed=0
    if [ "$rc" -ne 0 ] || [ "$paired_count" -ne 1 ]; then
        case_failed=1
    fi

    if [ "$paired_count" -eq 1 ]; then
        w=$(paired_field "$line" windows)
        d=$(paired_field "$line" differing)
        nt=$(paired_field "$line" near_tie)
        rd=$(paired_field "$line" real_diff)
        cc=$(paired_field "$line" coarse_chk)
        cd=$(paired_field "$line" coarse_diff)
        cnt=$(paired_field "$line" coarse_non_tie)
        rel=$(paired_field "$line" coarse_max_rel)
        result=$(paired_field "$line" result)

        numeric_ok=1
        for v in "$w" "$d" "$nt" "$rd" "$cc" "$cd" "$cnt"; do
            case "$v" in
                ''|*[!0-9]*) numeric_ok=0 ;;
            esac
        done
        if [ "$numeric_ok" -eq 0 ] || [ -z "$rel" ]; then
            case_failed=1
        else
            if [ "$result" != "PASS" ]; then
                case_failed=1
            fi
            total_windows=$((total_windows + w))
            total_differing=$((total_differing + d))
            total_near_tie=$((total_near_tie + nt))
            total_real_diff=$((total_real_diff + rd))
            total_coarse_chk=$((total_coarse_chk + cc))
            total_coarse_diff=$((total_coarse_diff + cd))
            total_coarse_non_tie=$((total_coarse_non_tie + cnt))
            if awk -v a="$max_rel" -v b="$rel" \
                   'BEGIN { exit !((b + 0) > (a + 0)) }'; then
                max_rel=$rel
            fi
        fi
    fi

    failed_cases=$((failed_cases + case_failed))
done

printf 'TOTAL cases=%d windows=%d differing=%d near_tie=%d real_diff=%d coarse_chk=%d coarse_diff=%d coarse_non_tie=%d coarse_max_rel=%s failed_cases=%d\n' \
    "$N_CASES" "$total_windows" "$total_differing" "$total_near_tie" \
    "$total_real_diff" "$total_coarse_chk" "$total_coarse_diff" \
    "$total_coarse_non_tie" "$max_rel" "$failed_cases"

if [ "$failed_cases" -ne 0 ]; then
    exit 1
fi
exit 0
