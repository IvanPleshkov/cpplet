#!/bin/bash
# quad-oracle.sh [cases]   (#2300 T6 S3, docs/design/target-abi.md §8.1)
#
# The soft engine's IEEE binary128 (src/ir/softfloat.h, softmath.cpp,
# softtrans.cpp — exact integer arithmetic, the same on every host and
# under cpplet) differentially against the host's binary128: GCC's
# `__float128` arithmetic (libgcc soft-fp), glibc's *f128 <cmath> and
# libquadmath's text conversions and *q functions. Builds
# tools/quad-oracle.cpp with the host compiler against build/target/*.o
# (make first) and runs its four modes — arith, conv, math, text — each
# bit for bit (string for string), see the .cpp's header for what each
# covers and the two documented libquadmath differences math mode checks.
#
# The oracle needs `__float128` with libquadmath and glibc's _Float128
# functions (x86_64 / i386 GCC with glibc >= 2.26). A host without them
# has no oracle: under CI ($CI / $GITHUB_ACTIONS) that FAILS — CI's
# runners have them — elsewhere it is a loud NOT CHECKED.
# Env: CXX (g++). Exit: 0 all equal; 1 a mismatch, a build failure, or
# (under CI) no oracle.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cxx=${CXX:-g++}
cases=${1:-100000}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
in_ci=0
{ [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ]; } && in_ci=1
printf '#include <quadmath.h>\n#include <math.h>\nint main(){ __float128 q = 2; _Float128 g = 2;\n  return (int)(sqrtq(q) + (__float128)sqrtf128(g)); }\n' \
    > "$tmp/probe.cpp"
if ! "$cxx" -std=gnu++23 "$tmp/probe.cpp" -lquadmath -o "$tmp/probe" 2>/dev/null; then
    if [ $in_ci -eq 1 ]; then
        echo "quad oracle: FAIL — $cxx has no __float128 + libquadmath + glibc _Float128 here; binary128 is not checked"
        exit 1
    fi
    echo "quad oracle: NOT CHECKED — $cxx has no __float128 + libquadmath + glibc _Float128 on this host"
    exit 0
fi
ls build/target/*.o >/dev/null 2>&1 || { echo "quad oracle: build/target/*.o missing — run make"; exit 1; }
if ! "$cxx" -std=gnu++23 -O2 -I src tools/quad-oracle.cpp src/ir/softmath.cpp src/ir/softtrans.cpp \
        build/target/*.o -lquadmath -o "$tmp/oracle" 2> "$tmp/build.log"; then
    echo "quad oracle: FAIL — the oracle does not build"
    head -20 "$tmp/build.log"
    exit 1
fi
rc=0
for mode in arith conv math text; do
    "$tmp/oracle" "$mode" "$cases" || rc=1
done
exit $rc
