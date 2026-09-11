#!/bin/bash
# untyped-ratchet.sh [-j N] [binary]
#
# C6′ — the untyped-operand census (CPPLET_DBG_UNTYPED=1, docs/design/
# consolidation/untyped.md) as a RATCHET over cpplet's own src/: every TU's
# NON-EXEMPT count must stay <= the number pinned in tools/untyped-baseline.txt
# (one `<count> <tu>` line per TU that still has debt; a TU absent from the
# file is pinned at 0). A TU above its pin FAILS the run and its NEW site
# lines are printed, so a regression is named at the site, not at a total.
# Lowering the baseline is the fix wave's job (edit the file with the census
# after a landing); raising it is never done by this script.
#
# Runs from the repo root with `-I std -I src` — measure a binary with ITS
# OWN std/ and src/ (a chain binary from inside its worktree, #1486 lesson).
# ~198 TUs, ~5 min at -j 4 on a laptop; exit 0 = every TU at or under its pin.
set -u
J=4; BIN=./cpplet
while [ $# -gt 0 ]; do case "$1" in -j) J=$2; shift 2;; *) BIN=$1; shift;; esac; done
root=$(cd "$(dirname "$0")/.." && pwd); cd "$root" || exit 2
[ -x "$BIN" ] || { echo "untyped-ratchet: no binary $BIN"; exit 2; }
base=tools/untyped-baseline.txt
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
one() {  # <tu>
  local tu=$1 out="$tmp/$(echo "$tu" | tr '/' '_').txt"
  local raw; raw=$(CPPLET_DBG_UNTYPED=1 "$BIN" --dump-tree-ir -I std -I src "$tu" 2>&1 >/dev/null | grep '^\[untyped\]')
  local summary; summary=$(printf '%s\n' "$raw" | grep 'untyped operands' | tail -1)
  [ -z "$summary" ] && { echo "NOCENSUS $tu" >> "$tmp/status"; return; }
  # the site lines: drop the exempt ones, the position rows and the arena row
  printf '%s\n' "$raw" | grep -v 'untyped operands\|exempt\|null=\|arena half\|unlowered-reference' > "$out"
  local ne; ne=$(printf '%s\n' "$summary" | sed -E 's/.*, ([0-9]+) NON-EXEMPT.*/\1/')
  echo "$ne $tu" >> "$tmp/status"
}
export -f one; export BIN tmp
ls src/*.cpp src/*/*.cpp src/*/*/*.cpp 2>/dev/null | sort -u | xargs -P "$J" -I{} bash -c 'one {}'
fail=0; total=0
while read -r ne tu; do
  [ "$ne" = NOCENSUS ] && { echo "RATCHET: no census for $tu (did it compile?)"; fail=1; continue; }
  total=$((total + ne))
  pin=$(awk -v t="$tu" '$2==t {print $1}' "$base" 2>/dev/null); pin=${pin:-0}
  if [ "$ne" -gt "$pin" ]; then
    fail=1; echo "RATCHET FAIL: $tu NON-EXEMPT $ne > pinned $pin — sites:"
    grep -v 'untyped operands' "$tmp/$(echo "$tu" | tr '/' '_').txt" | sed 's/^/    /'
  fi
done < <(sort -k2 "$tmp/status")
pinned=$(awk '{s+=$1} END {print s+0}' "$base" 2>/dev/null)
echo "untyped-ratchet: NON-EXEMPT total $total (pinned $pinned) — $([ $fail = 0 ] && echo OK || echo FAIL)"
exit $fail
