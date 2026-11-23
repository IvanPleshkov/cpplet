#!/bin/bash
# softmath-oracle.sh [glibc-cases] [mpmath-cases] [-j N]
#                         (#2300 T5 review round 1, B1; docs/design/target-abi.md §6)
#
# The soft <cmath> of src/ir/softmath.cpp and its extended-precision
# evaluator src/ir/softtrans.cpp, tested in their own right
# (tools/softmath-oracle.cpp builds against them with the host compiler):
#   1. selftest — the evaluator's constants and exactness;
#   2. glibc    — on a host whose `long double` is x87: every EXACT op bit
#                 for bit against glibc, every transcendental's special
#                 values (infinities, NaNs, signed zeros, poles, domain
#                 errors) bit for bit, and the finite results' distance
#                 from glibc (informational: glibc is not correctly rounded);
#   3. mpmath   — every transcendental's error in ulps against mpmath at
#                 320 bits over random and hard arguments
#                 (tools/softmath-oracle.py), held to the documented bound.
# Formats: x87, binary64, binary32 and (the host's std::float128_t, T6 S3)
# binary128, plus lgamma's hardest arguments (a few ulps around its zeros).
# Defaults: 20000 glibc cases per op, 400 mpmath cases per function.
# A host without x87 long double skips 2. Without mpmath, 3 is a FAILURE
# when $CI is set (CI installs it, pinned) and a loud SKIPPED otherwise.
# Env: CXX (g++), PYTHON (python3). Exit 0 all pass; 1 a failure.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cxx=${CXX:-g++}
py=${PYTHON:-python3}
gcases=${1:-20000}
mcases=${2:-400}
jobs=4
[ "${3:-}" = "-j" ] && jobs=${4:-4}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ls build/target/*.o >/dev/null 2>&1 || { echo "softmath oracle: build/target/*.o missing — run make"; exit 1; }
if ! "$cxx" -std=gnu++23 -O2 -I src tools/softmath-oracle.cpp src/ir/softmath.cpp \
        src/ir/softtrans.cpp build/target/*.o -o "$tmp/oracle" 2> "$tmp/build.log"; then
    echo "softmath oracle: FAIL — the oracle does not build"
    head -20 "$tmp/build.log"
    exit 1
fi
rc=0
"$tmp/oracle" selftest || rc=1
printf '#include <cfloat>\nstatic_assert(LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384, "x87");\nint main(){}\n' \
    > "$tmp/probe.cpp"
if "$cxx" -std=c++17 -fsyntax-only "$tmp/probe.cpp" 2>/dev/null; then
    "$tmp/oracle" glibc "$gcases" || rc=1
else
    echo "softmath oracle: the host long double is not x87 — no glibc comparison on this host"
fi
if "$py" -c 'import mpmath' 2>/dev/null; then
    "$tmp/oracle" dump "$mcases" > "$tmp/dump.txt"
    "$py" tools/softmath-oracle.py -j "$jobs" < "$tmp/dump.txt" || rc=1
    # binary128 (#2300 T6 S3): the host's std::float128_t (glibc's *f128,
    # aarch64's long double code). A host compiler without it is loud.
    if ! grep -q ' q128 ' "$tmp/dump.txt"; then
        if [ -n "${CI:-}" ]; then
            echo "softmath oracle: FAIL — no binary128 leg: $cxx has no std::float128_t (<stdfloat>, GCC 13+)"
            rc=1
        else
            echo "softmath oracle: binary128 leg NOT CHECKED — $cxx has no std::float128_t (<stdfloat>, GCC 13+)"
        fi
    fi
elif [ -n "${CI:-}" ]; then
    echo "softmath oracle: FAIL — mpmath is not installed, and under \$CI the 0.501-ulp bound must be checked (pip install mpmath==1.4.1)"
    rc=1
else
    echo "softmath oracle: mpmath pass SKIPPED — NOT CHECKED: mpmath is not installed (pip install mpmath==1.4.1); the ulp bound was not measured"
fi
exit $rc
