#!/bin/bash
# nan-oracle.sh   (#2300 T6 S2, docs/design/target-abi.md §8.1)
#
# The NaN rules of every target (target::NanRules: which NaN an operation
# returns, its sign, the C library's choices) held to the target's own
# hardware and C library, bit for bit. ONE probe,
# tools/nan-oracle-probe.cpp — the operators, fma, the conversions and the
# <cmath> functions over quiet and signalling NaNs, infinities, zeros —
# for every triple of tools/target-oracles.txt:
#
#   oracle  built by the triple's g++ and RUN on the target: natively
#           (x86_64; i386 through its sysroot's loader — qemu-i386's x87
#           is not the hardware's), under qemu-aarch64 (aarch64);
#   cpplet  `cpplet --target=<t> --execute` of the same probe, for every
#           triple the registry knows — the executor itself;
#   model   tools/nan-oracle.cpp: the probe with every operation routed
#           to the executor's float code (ir/nan_result.h, the soft engine)
#           under the triple's rules — for the FLT_EVAL_METHOD-0 triples
#           (a binary128 `long double`'s `q` lines are the cpplet leg's
#           alone); its output must also equal cpplet's, line for line, or
#           the model does not model cpplet.
#
# Compared by tools/nan-oracle.py: every output must be complete (the
# probe's own line count, its `end` mark; every leg's exit status 0), then
# bit for bit with two documented, bounded allowances — a transcendental's
# last bits (same sign, at most 4 ulps), and which of two NaN operands
# fma and fmod return (glibc varies it by CPU and by release). A missing
# toolchain or emulator FAILS under CI
# ($CI / $GITHUB_ACTIONS: the workflow installs the packages the table
# names) and is a loud NOT-CHECKED elsewhere.
# Env: CPPLET (./cpplet), GXX (g++), CXX (the host compiler for the model,
# g++). Exit 0 every leg agrees; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cpplet=${CPPLET:-./cpplet}
gxx=${GXX:-g++}
cxx=${CXX:-g++}
. tools/lib/target-oracles.sh
probe=tools/nan-oracle-probe.cpp
flags=(-std=c++17 -O0 -fno-builtin -frounding-math -fsignaling-nans)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
status=0
in_ci=0
{ [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ]; } && in_ci=1

missing() {   # missing <what>
    if [ $in_ci -eq 1 ]; then
        echo "  FAIL: $1 — CI installs it (tools/target-oracles.txt); the NaN rules are not checked without it"
        status=1
    else
        echo "  NOT CHECKED: $1 — install it (tools/target-oracles.txt) to run this leg"
    fi
}

registry=" $(registry_triples | tr '\n' ' ') "
[ "$registry" != "  " ] || { echo "  FAIL: cannot read the target registry from $cpplet"; exit 1; }
for r in $registry; do
    oracle_line "$r" >/dev/null || { echo "  FAIL: no tools/target-oracles.txt line for $r"; status=1; }
done

# The model, built once per `long double` setting: x87 lines (the host's
# own `long double`) or none. A binary128 `long double` (aarch64) is not a
# host type the model can compute in, so its `q` lines are held by the
# cpplet leg alone, and the model compares the other lines.
ls build/target/*.o >/dev/null 2>&1 || { echo "  FAIL: build/target/*.o missing — run make"; exit 1; }
build_model() {   # build_model <PROBE_LDBL> <out>
    "$cxx" -std=c++17 -O1 -frounding-math -fsignaling-nans -I src -I tools -DPROBE_LDBL="$1" -DPROBE_H16=0 \
        tools/nan-oracle.cpp src/ir/softmath.cpp src/ir/softtrans.cpp build/target/*.o \
        -o "$2" 2>"$tmp/model.log" || { echo "  FAIL: the model does not build"; head -20 "$tmp/model.log"; exit 1; }
}
build_model 64 "$tmp/model-x87"
build_model 0 "$tmp/model"

for t in $(table_triples); do
    echo "$t:"
    set_gxx_argv "$t"; set_run_argv "$t"
    if ! command -v "${gxx_argv[0]}" >/dev/null 2>&1; then
        missing "${gxx_argv[0]} (the $t oracle compiler)"; continue
    fi
    if [ ${#run_argv[@]} -gt 0 ] && ! command -v "${run_argv[0]}" >/dev/null 2>&1 \
            && [ ! -x "${run_argv[0]}" ]; then
        missing "${run_argv[0]} (the $t runner)"; continue
    fi
    if ! "${gxx_argv[@]}" "${flags[@]}" "$probe" -o "$tmp/probe-$t" 2>"$tmp/build.log"; then
        echo "  FAIL: the probe does not build with ${gxx_argv[*]}"; head -10 "$tmp/build.log"; status=1; continue
    fi
    "${run_argv[@]}" "$tmp/probe-$t" >"$tmp/hw-$t.txt" 2>"$tmp/run.log"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "  FAIL: the probe does not run (${run_argv[*]:-natively}): exit status $rc"
        head -5 "$tmp/run.log"; status=1; continue
    fi
    # Which `long double` lines the probe prints: the target compiler's
    # own `long double`, never the output under test (an empty or
    # truncated run must not pick the line count it is checked against).
    x87=0
    ldig=$(echo | "${gxx_argv[@]}" -dM -E -x c++ - 2>/dev/null | sed -n 's/^#define __LDBL_MANT_DIG__ //p')
    shape=nox87
    case "$ldig" in
        64) x87=1; shape=x87 ;;
        113) shape=q128 ;;
    esac
    # The model's view: without the lines whose operand or result is a
    # binary128 `long double` (`q`, `d cvtl`, the nexttoward lines), which
    # it cannot compute.
    # binary16 / bfloat16 lines (`h`, `b`, `f cvth` / `f cvtb`) where the
    # target compiler has `_Float16` — the cpplet leg's alone, too.
    h16=0
    echo | "${gxx_argv[@]}" -dM -E -x c++ - 2>/dev/null | grep -q '^#define __FLT16_MANT_DIG__ ' && h16=1
    model_view() {
        if [ "$ldshape" = q128 ]; then sed -E '/^q |^d cvtl\(|^[df] nexttoward\(|^i [a-z]+\.l\(/d' "$1"; else cat "$1"; fi \
            | sed -E '/^[hb] |^f cvt[hb]\(/d'
    }
    ldshape=$shape
    model_view "$tmp/hw-$t.txt" >"$tmp/hwm-$t.txt"
    mshape=$shape; [ "$shape" = q128 ] && mshape=nox87
    [ $h16 -eq 1 ] && shape="$shape,h16"
    case "$registry" in
    *" $t "*)
        # cpplet itself
        "$cpplet" --target="$t" --execute -I std "$probe" >"$tmp/cp-$t.txt" 2>&1
        rc=$?
        if [ $rc -ne 0 ]; then
            echo "  FAIL cpplet --target=$t: exit status $rc"
            tail -5 "$tmp/cp-$t.txt" | sed 's/^/      /'; status=1; continue
        fi
        python3 tools/nan-oracle.py "$tmp/hw-$t.txt" "$tmp/cp-$t.txt" "cpplet --target=$t" "$probe" $shape || status=1
        fem=$("$cpplet" --target="$t" --dump-predefined-macros | sed -n 's/^#define __FLT_EVAL_METHOD__ //p')
        if [ "$fem" = 0 ]; then
            m="$tmp/model"; [ $x87 -eq 1 ] && m="$tmp/model-x87"
            NAN_ORACLE_RULES="$t" "$m" >"$tmp/mo-$t.txt"
            rc=$?
            if [ $rc -ne 0 ]; then
                echo "  FAIL model ($t's rules): exit status $rc"; status=1; continue
            fi
            python3 tools/nan-oracle.py "$tmp/hwm-$t.txt" "$tmp/mo-$t.txt" "model ($t's rules)" "$probe" $mshape || status=1
            model_view "$tmp/cp-$t.txt" >"$tmp/cpm-$t.txt"
            if cmp -s "$tmp/mo-$t.txt" "$tmp/cpm-$t.txt"; then
                echo "  ok — the model's $t output IS cpplet's, line for line"
            else
                echo "  FAIL: the model's $t output differs from cpplet's — the model does not model the executor"
                diff "$tmp/cpm-$t.txt" "$tmp/mo-$t.txt" | head -6 | sed 's/^/      /'
                status=1
            fi
        else
            echo "  (model leg: FLT_EVAL_METHOD $fem — the cpplet leg covers it)"
        fi ;;
    *)
        echo "  FAIL: $t has an oracle line but no description in the registry"; status=1 ;;
    esac
done
exit $status
