#!/bin/bash
# recon-sweep.sh — full self-interpretation recon over src/*.cpp.
# For each TU: run the dump stages in pipeline order, record the FIRST
# failing stage with a normalized one-line signature (numbers → N, so
# line:col differences cluster together). Output: TSV to stdout.
#   <tu> <first-bad-stage|ALL> <exit|0> <signature|clean>
# Exit codes: 124 = timeout (hang), anything else verbatim.
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
source tests/lib/timeout.sh   # macOS has no coreutils `timeout`
BIN=./cpplet
STAGES=(--dump-ast --dump-symbols --dump-resolved-ast --dump-tree-ir)
while IFS= read -r tu; do
    verdict=clean
    for st in "${STAGES[@]}"; do
        err=$(run_with_timeout 45 "$BIN" "$st" -I std -I src "$tu" 2>&1 >/dev/null)
        rc=$?
        if [ $rc -ne 0 ]; then
            sig=$(printf '%s\n' "$err" | grep -v '^$' | head -1 \
                  | sed -E 's/[0-9]+/N/g; s/\t/ /g' | cut -c1-160)
            [ $rc -eq 124 ] && sig="TIMEOUT after 45s"
            printf '%s\t%s\t%s\t%s\n' "$tu" "$st" "$rc" "${sig:-<no output>}"
            verdict=fail
            break
        fi
    done
    [ "$verdict" = clean ] && printf '%s\tALL\t0\tclean\n' "$tu"
done < <(find src -name '*.cpp' | sort)
