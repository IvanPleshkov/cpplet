#!/usr/bin/env bash
# Build-system benchmark, stage-1 baseline: time (a) K separate cpplet
# processes vs (b) one multi-input invocation (T2 independent-semantics
# mode) over the corpus from bench/gen.sh. Prints a table, asserts
# NOTHING — today (a) ~= (b) is the EXPECTED result; this is the baseline
# the future header-sharing (L0) and instance-sharing (L2) stages must
# beat. A nonzero exit in the table means a TU miscompiled (each TU
# self-checks its template arithmetic) — investigate before trusting the
# numbers.
#
# usage: bench/run.sh [-k num_tus] [-m num_headers] [-o outdir]
set -euo pipefail

BENCH_DIR="$(cd "$(dirname "$0")" && pwd)"
CPPLET="${CPPLET:-$BENCH_DIR/../cpplet}"
K=20
M=5
OUTDIR="$BENCH_DIR/generated"

while getopts "k:m:o:" opt; do
    case "$opt" in
        k) K="$OPTARG" ;;
        m) M="$OPTARG" ;;
        o) OUTDIR="$OPTARG" ;;
        *) echo "usage: $0 [-k num_tus] [-m num_headers] [-o outdir]" >&2; exit 2 ;;
    esac
done

if [ ! -x "$CPPLET" ]; then
    echo "error: cpplet binary not found at $CPPLET (run make first, or set CPPLET=)" >&2
    exit 1
fi

"$BENCH_DIR/gen.sh" -k "$K" -m "$M" -o "$OUTDIR"

tus=("$OUTDIR"/tu_*.cpp)

now_ms() { echo $(($(date +%s%N) / 1000000)); }

# (a) K separate processes, sequential — the pre-T2 world.
rc_a=0
t0=$(now_ms)
for tu in "${tus[@]}"; do
    rc=0
    "$CPPLET" --execute "$tu" || rc=$?
    [ "$rc" -ne 0 ] && rc_a=$rc
done
t1=$(now_ms)
ms_a=$((t1 - t0))

# (b) one process, N inputs (T2 mode: fresh Compiler per input, first
# nonzero exit stops the run — same contract the table's exit column shows).
rc_b=0
t0=$(now_ms)
"$CPPLET" --execute "${tus[@]}" || rc_b=$?
t1=$(now_ms)
ms_b=$((t1 - t0))

echo
echo "bench: $K TUs x $M shared headers ($CPPLET)"
printf '%-32s %9s %6s\n' "mode" "wall(ms)" "exit"
printf '%-32s %9d %6d\n' "(a) $K separate processes" "$ms_a" "$rc_a"
printf '%-32s %9d %6d\n' "(b) one multi-input process" "$ms_b" "$rc_b"
echo "(a) ~= (b) is expected today; header/instance sharing must beat it."
