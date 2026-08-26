#!/bin/bash
# self-interp-tu.sh <tu> [--save <tag>] [--vs <tag>]
#
# The per-TU confirmation step of a self-interpretation fix: lower ONE of
# cpplet's own TUs (seconds) instead of re-running the 20-minute
# whole-program ladder, print its Placeholder census, and — when a saved
# baseline exists — the exact sites added and removed. The whole-program
# ladder (tools/self-interp-ladder.sh) stays the once-per-wave measurement;
# this is the inner loop.
#
#   --save <tag>   store this run's site list as baseline <tag> (default: "last")
#   --vs <tag>     compare against baseline <tag> (default: "last" if present)
#
# Baselines live under run/local/ph/<tu-slug>/<tag>.sites (run/ is
# gitignored). Site coordinates are `@line:col` inside the TU, so a diff
# is only meaningful across runs on the SAME source text — edit the TU and
# every site below the edit shifts (see feedback: attribute deltas on one
# corpus).
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
tu=${1:?usage: $0 <tu> [--save tag] [--vs tag]}; shift
save=last; vs=""
while [ $# -gt 0 ]; do
    case "$1" in
        --save) save=$2; shift 2 ;;
        --vs) vs=$2; shift 2 ;;
        *) echo "unknown arg $1" >&2; exit 2 ;;
    esac
done
slug=$(printf '%s' "$tu" | sed 's#^src/##; s#[/.]#_#g')
dir=run/local/ph/$slug; mkdir -p "$dir"
out=$dir/ir.out; err=$dir/ir.err
start=$(date +%s)
./cpplet --dump-tree-ir -I std -I src "$tu" >"$out" 2>"$err"; rc=$?
secs=$(( $(date +%s) - start ))
if [ $rc -ne 0 ]; then
    echo "tu=$tu rc=$rc secs=$secs — did not lower; first stderr lines:"
    head -5 "$err"; exit $rc
fi
grep -o '(Placeholder "[^"]*" @[^) ]*' "$out" | sed -E 's/^\(Placeholder //' | sort > "$dir/cur.sites"
n=$(grep -c . "$dir/cur.sites")
[ -z "$vs" ] && [ -f "$dir/last.sites" ] && vs=last
# The delta keys on the COORDINATE (a multiset: template instances repeat
# one site), not on the reason text — a reason that merely got reworded
# (#979) is not a site that got fixed. The reason is printed alongside.
locs() { sed -E 's/^"[^"]*" @//' "$1" | sort; }
if [ -n "$vs" ] && [ -f "$dir/$vs.sites" ]; then
    m=$(grep -c . "$dir/$vs.sites")
    locs "$dir/$vs.sites" > "$dir/.base.locs"; locs "$dir/cur.sites" > "$dir/.cur.locs"
    added=$(comm -13 "$dir/.base.locs" "$dir/.cur.locs"); removed=$(comm -23 "$dir/.base.locs" "$dir/.cur.locs")
    na=$(printf '%s\n' "$added" | grep -c .); nr=$(printf '%s\n' "$removed" | grep -c .)
    echo "tu=$tu rc=0 secs=$secs placeholders=$n (baseline '$vs': $m, +$na -$nr sites by coordinate)"
    show() { sort -u | head -20 | while IFS= read -r loc; do
                 r=$(grep -m1 -F "@$loc" "$1" | sed -E 's/^"([^"]*)".*/\1/')
                 printf '    @%s  %s\n' "$loc" "$r"; done; }
    [ $nr -gt 0 ] && { echo "--- removed (fixed) sites:"; printf '%s\n' "$removed" | show "$dir/$vs.sites"; }
    [ $na -gt 0 ] && { echo "--- ADDED sites:"; printf '%s\n' "$added" | show "$dir/cur.sites"; }
else
    echo "tu=$tu rc=0 secs=$secs placeholders=$n (no baseline)"
fi
cp "$dir/cur.sites" "$dir/$save.sites"
echo "--- census:"; tools/placeholder-census.sh "$out" -n 8 | sed -n '1,12p'
echo "(saved as baseline '$save'; dump: $out)"
