#!/bin/bash
# softfloat-oracle.sh [cases]   (#2300 T5, docs/design/target-abi.md §6)
#
# The executor's soft x87 engine (src/ir/softfloat.h — pure integer
# arithmetic, so it is exact on every host and under cpplet itself)
# differentially against a host whose `long double` IS x87: builds
# tools/softfloat-oracle.cpp with the host compiler against
# build/target/*.o (make first) and bit-compares every operation,
# conversion and text conversion over random operands of every class (see
# the .cpp's header). A host without an x87 `long double` has no oracle:
# the script says so and passes (it cannot check anything there).
# Env: CXX (g++). Exit: 0 all equal / no oracle; 1 a mismatch or a build
# failure.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cxx=${CXX:-g++}
cases=${1:-300000}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '#include <cfloat>\nstatic_assert(LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384, "x87");\nint main(){}\n' \
    > "$tmp/probe.cpp"
if ! "$cxx" -std=c++17 -fsyntax-only "$tmp/probe.cpp" 2>/dev/null; then
    echo "softfloat oracle: the host long double is not x87 — no oracle on this host"
    exit 0
fi
ls build/target/*.o >/dev/null 2>&1 || { echo "softfloat oracle: build/target/*.o missing — run make"; exit 1; }
if ! "$cxx" -std=c++17 -O2 -I src tools/softfloat-oracle.cpp src/ir/softtrans.cpp src/ir/softmath.cpp build/target/*.o \
        -o "$tmp/oracle" 2> "$tmp/build.log"; then
    echo "softfloat oracle: FAIL — the oracle does not build"
    head -20 "$tmp/build.log"
    exit 1
fi
"$tmp/oracle" "$cases"
