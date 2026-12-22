#!/bin/bash
# self-interp-ladder.sh [outdir]
#
# Whole-program ladder: lower ALL of cpplet's own sources to Tree IR in ONE
# process and report how much of the program the lowerer could not build.
#
#     ./cpplet --program --dump-tree-ir -I std -I src $(find src -name '*.cpp' | sort)
#
# Metric, in this order of usefulness:
#   rc            0 = the whole corpus reached Tree IR; 1 = a diagnostic
#                 rejected it and there is NO IR to count (see errbytes)
#   placeholders  count of `(Placeholder …)` nodes — code the lowerer gave up
#                 on.  An UPPER BOUND on remaining work, NOT a distance to
#                 self-interpretation and NOT a correctness measure: a silent
#                 wrong answer removes a Placeholder exactly like a fix does.
#   concrete /    #1179 — that total SPLIT by the `dependent-key` stamp the
#   dependent     dump puts on every Function whose instance's registry key
#                 still contains a dependent argument.  `concrete` is the
#                 DEBT and must not get worse; `dependent` is decoy bodies
#                 clang never instantiates (`reverse_iterator<iterator>`,
#                 `begin<C>`) and may only fall.  Judge a key-moving step on
#                 the PAIR: reading the total alone hides a real regression
#                 inside the order-of-magnitude drop such a step produces,
#                 and makes a step that adds one decoy look like one.
#   histogram     Placeholders by message kind (@line:col stripped)
#   functions     how many IR functions carry at least one Placeholder — the
#                 cut that separates "our own code" from unreached std/
#                 templates, which silence alone cannot
#
# CORPUS CONFOUND: a patch changes both the compiler AND this corpus, so a
# count diff across two trees attributes nothing.  A/B two BINARIES on ONE
# corpus, and compare SITES, not counts.  Re-run after every wave that
# touches src/ — a fix's own new lines are corpus (2026-08-26: #764's own
# new line took the ladder to rc=1).
#
# ~21 min / 72 MB of IR at the first full measurement (2026-08-22); 137 s to
# the rc=1 rejection today.  Run on an IDLE machine.

set -u
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root" || exit 1

outdir=${1:-${TMPDIR:-/tmp}/self-interp-ladder}
[ -x ./cpplet ] || { echo "no ./cpplet — run make first" >&2; exit 2; }
mkdir -p "$outdir" || exit 1

# src/rt/ is the runtime of generated programs, not part of cpplet.
find src -name '*.cpp' -not -path 'src/rt/*' | sort > "$outdir/tu-list.txt"

t0=$(date +%s)
# shellcheck disable=SC2046  # the TU list is deliberately word-split
./cpplet --program --dump-tree-ir -I std -I src $(cat "$outdir/tu-list.txt") \
    > "$outdir/ir.out" 2> "$outdir/ir.err"
rc=$?
t1=$(date +%s)

# The `placeholders=/concrete=/dependent=` triple comes from the census
# itself (`--counts`), so the two instruments cannot drift apart.
if [ "$rc" -eq 0 ]; then
    counts=$(tools/placeholder-census.sh "$outdir/ir.out" --counts)
else
    counts="placeholders=$(grep -c '(Placeholder' "$outdir/ir.out") concrete=? dependent=?"
fi
echo "rc=$rc secs=$((t1 - t0)) tus=$(wc -l < "$outdir/tu-list.txt" | tr -d ' ')" \
     "$counts" \
     "errbytes=$(wc -c < "$outdir/ir.err" | tr -d ' ')" \
     "outdir=$outdir"

if [ "$rc" -ne 0 ]; then
    echo "--- stderr (first 20 lines) ---"
    head -20 "$outdir/ir.err"
    exit $rc
fi

echo "--- Placeholder census (tools/placeholder-census.sh) ---"
tools/placeholder-census.sh "$outdir/ir.out" -n 12
