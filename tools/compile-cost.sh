#!/bin/bash
# tools/compile-cost.sh [-j N] [--bless] [name…]: what cpplet spends on the programs of tests/compile-cost/.
#
# The measure is the number of instructions under valgrind: unlike seconds it is the same on a busy machine. Each
# program has a pin in tests/compile-cost/pins.txt, in millions. More than 3 % above it is a FAIL (exit 1): find the
# pass with CPPLET_PHASE_TIMING=1 or the function with `valgrind --tool=callgrind`, and raise a pin only for a cost
# that is wanted, with the reason in the commit message. More than 3 % below it: lower the pin with --bless.
# About a minute for each program at -j 1. CPPLET=<binary> measures another one (with the std/ beside it).
set -u
cd "$(dirname "$0")/.." || exit 2
J=3; BLESS=0; names=()
while [ $# -gt 0 ]; do
  case "$1" in
    -j) J=$2; shift 2 ;;
    --bless) BLESS=1; shift ;;
    -*) echo "usage: $0 [-j N] [--bless] [name…]" >&2; exit 2 ;;
    *) names+=("$1"); shift ;;
  esac
done
command -v valgrind > /dev/null || { echo "$0: valgrind is not installed" >&2; exit 2; }
CPPLET=${CPPLET:-./cpplet}; [ -x "$CPPLET" ] || { echo "$0: no $CPPLET" >&2; exit 2; }
PINS=tests/compile-cost/pins.txt; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; export CPPLET T
[ ${#names[@]} -gt 0 ] || names=($(basename -s .cpp tests/compile-cost/*.cpp))
measure() {
  valgrind --tool=cachegrind --cache-sim=no --cachegrind-out-file=/dev/null \
    "$CPPLET" --execute "tests/compile-cost/$1.cpp" > "$T/$1.out" 2> "$T/$1.err"
  local rc=$?
  [ $rc -eq 0 ] || { echo "$1 failed $rc" > "$T/$1.res"; return; }
  awk -v n="$1" '/I +refs:/ {gsub(",", "", $NF); printf "%s %d\n", n, $NF / 1000000}' "$T/$1.err" > "$T/$1.res"
}
export -f measure
printf '%s\n' "${names[@]}" | xargs -P "$J" -I{} bash -c 'measure {}'
bad=0
for n in "${names[@]}"; do
  read -r _ got rc < "$T/$n.res" 2> /dev/null || got=
  if [ -z "$got" ] || [ "$got" = failed ]; then echo "FAIL $n: did not run (exit ${rc:-?})"; head -3 "$T/$n.err"; bad=1; continue; fi
  pin=$(awk -v n="$n" '$1 == n {print $2}' $PINS 2> /dev/null)
  if [ $BLESS -eq 1 ]; then
    { grep -v "^$n " $PINS 2> /dev/null; echo "$n $got"; } | sort > "$T/pins" && cp "$T/pins" $PINS; echo "$n $got (was ${pin:-new})"
  elif [ -z "$pin" ]; then echo "FAIL $n: $got million instructions and no pin"; bad=1
  elif [ $((got * 100)) -gt $((pin * 103)) ]; then echo "FAIL $n: $got million instructions, pinned $pin"; bad=1
  elif [ $((got * 100)) -lt $((pin * 97)) ]; then echo "ok   $n: $got million instructions, pinned $pin — lower the pin"
  else echo "ok   $n: $got million instructions, pinned $pin"; fi
done
exit $bad
