#!/bin/bash
# self-interp-sweep.sh [-j N] [tu ...] — per-TU self-interpretation recon.
#
# For each TU (default: every src/**/*.cpp) run `--dump-tree-ir`; a TU that
# lowers cleanly has passed every earlier stage, so the three earlier dumps
# are run ONLY when it fails, to name the FIRST failing stage. Output: TSV to
# stdout, sorted by TU, one line each:
#   <tu> <first-bad-stage|ALL> <exit|0> <signature|clean>
# The signature is the first non-empty stderr line with numbers → N so
# line:col differences cluster. Exit codes: 124 = timeout (hang).
#
#   -j N   run N TUs concurrently (default 1; 4 is safe on an idle laptop —
#          a per-TU dump peaks well under 1 GB; the WHOLE-PROGRAM ladder is
#          the 6 GB one, not this)
#
# Cost: 195 TUs × ~5–15 s sequentially (≈ 20 min at -j1, ≈ 6 min at -j4);
# the old four-stages-per-TU sweep took 28 min.
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
source tests/lib/timeout.sh   # macOS has no coreutils `timeout`
BIN=./cpplet
EARLY=(--dump-ast --dump-symbols --dump-resolved-ast)
LAST=--dump-tree-ir
PER_STAGE=45

stage_sig() {   # $1 = stage; sets $rc and $sig
    local err
    err=$(run_with_timeout $PER_STAGE "$BIN" "$1" -I std -I src "$tu" 2>&1 >/dev/null)
    rc=$?
    sig=$(printf '%s\n' "$err" | grep -v '^$' | head -1 \
          | sed -E 's/[0-9]+/N/g; s/\t/ /g' | cut -c1-160)
    [ $rc -eq 124 ] && sig="TIMEOUT after ${PER_STAGE}s"
}

one_tu() {
    tu=$1
    stage_sig "$LAST"
    if [ $rc -eq 0 ]; then printf '%s\tALL\t0\tclean\n' "$tu"; return; fi
    local last_rc=$rc last_sig=$sig
    for st in "${EARLY[@]}"; do
        stage_sig "$st"
        if [ $rc -ne 0 ]; then
            printf '%s\t%s\t%s\t%s\n' "$tu" "$st" "$rc" "${sig:-<no output>}"
            return
        fi
    done
    printf '%s\t%s\t%s\t%s\n' "$tu" "$LAST" "$last_rc" "${last_sig:-<no output>}"
}

if [ "${1:-}" = --one ]; then one_tu "$2"; exit 0; fi

J=1
while [ $# -gt 0 ]; do
    case "$1" in
        -j) J=$2; shift 2 ;;
        -j*) J=${1#-j}; shift ;;
        *) break ;;
    esac
done
if [ $# -gt 0 ]; then tus=("$@"); else
    tus=(); while IFS= read -r t; do tus+=("$t"); done < <(find src -name '*.cpp' | sort)
fi

if [ "$J" -le 1 ]; then
    for tu in "${tus[@]}"; do one_tu "$tu"; done
else
    printf '%s\n' "${tus[@]}" | xargs -P "$J" -I{} "$0" --one {} | sort -t$'\t' -k1,1
fi
