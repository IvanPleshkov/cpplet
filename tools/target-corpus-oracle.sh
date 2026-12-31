#!/bin/bash
# target-corpus-oracle.sh [file…]   (#2300 T1, docs/design/target-abi.md §7)
#
# The target corpus under the REAL compilers, for every triple. The corpus
# (default: tests/unit/tree_interp/target_t*.in) is self-contained
# static_assert / `return 42` files over the target surface; cpplet runs
# them on x86_64 as ordinary unit tests, and this script compiles each one
# with
#
#   clang++ --target=<triple> -std=c++23 -fsyntax-only
#   <the triple's g++>        -std=c++23 -fsyntax-only
#
# for every triple of the registry (the g++ of each is
# tools/target-oracles.txt's) — so each triple's expectations are checked
# by the real toolchains, not only by cpplet. A
# file that includes a header is compiled in two configurations:
#
#   std/     -nostdinc++ -I std : cpplet's OWN std/ headers under the
#            oracle, for both triples — the strongest check: the same
#            std/ that derives everything from the target macros must
#            satisfy the asserts of each triple under the real compilers.
#            Every macro cpplet publishes that the oracle does NOT define
#            (the C-library facts no compiler predefines, `__CPPLET_*`,
#            design §3.2, and the other compiler's spellings, e.g. clang's
#            `__INT64_FMTd__` under g++) is taken from `cpplet --target=<t>
#            --dump-predefined-macros` and `-include`d behind `#ifndef`, so
#            std/ sees the oracle's own value wherever it has one — all
#            but `__STDCPP_{B,}FLOAT*_T__`, which say whether the oracle
#            HAS a type, so only the oracle may define them (below);
#   hosted   the oracle's own library (libstdc++ / glibc): the
#            expectations themselves agree with the real toolchain, for
#            every triple whose g++ finds its C library (the packages
#            tools/target-oracles.txt names) — otherwise that triple's libc
#            values stand verified by documentation only, and the script
#            says so; in CI (`$CI` / `$GITHUB_ACTIONS` set) a missing one
#            is a FAIL, since the workflow installs them.
#
# A header-free file is compiled once per triple (freestanding). Every
# compilation must succeed; a combination that cannot is listed in the
# skip table below with its reason (a stale entry — one that compiles now —
# is a FAIL, like the other two oracle scripts).
#
# Env: CPPLET (./cpplet), CLANGXX (clang++), GXX (g++), STD (the std/ directory, default
# std — a mutated copy is how the corpus's own power is measured).
# Exit: 0 all pass; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
clangxx=${CLANGXX:-clang++}
gxx=${GXX:-g++}
cpplet=${CPPLET:-./cpplet}
std=${STD:-std}
. tools/lib/target-oracles.sh
triples=$(registry_triples) || { echo "  FAIL: cannot read the target registry from $cpplet"; exit 1; }
[ $# -gt 0 ] || set -- tests/unit/tree_interp/target_t*.in

# file-basename|oracle|triple|config|reason   (oracle/triple/config may be *)
skips='
target_t6s4_float_type_identity|clang|*|*|clang 18 has no `_Float16` / `_Float32` / `_Float64` / `_Float128` in C++ (g++ 13 has all four) — g++ checks this file on every triple
target_t1_atomic_typedefs|*|*|std/|std/stdatomic.h is std/atomic, which includes std/type_traits, written over the cpplet intrinsics (`__is_void(T)`, …), which neither oracle defines — the hosted configuration (libstdc++) checks this file
target_t2_enum_underlying|*|*|std/|std/type_traits is written over the cpplet intrinsics (`__is_void(T)`, …), which neither oracle defines — the hosted configuration (libstdc++) checks this file
target_t3_issue2314_enum|*|*|std/|std/type_traits is written over the cpplet intrinsics (`__is_void(T)`, …), which neither oracle defines — the hosted configuration (libstdc++) checks this file
target_t4_review_n2_offsetof_reference_diagnosed|*|*|*|ill-formed by design: it pins the cpplet diagnostics of an offsetof through a reference member (g++ rejects it; clang accepts it under -Winvalid-offsetof) and of a bit-field (both reject it)
target_t4_review2_ne_incomplete_alignas_diagnosed|*|*|*|ill-formed by design: alignas of an incomplete class, which both oracles reject; it pins the cpplet refusal
target_t5_constant_ub_diagnosed|*|*|*|ill-formed by design: seven static_asserts whose conditions are undefined (division by zero, float -> int out of range, shift, overflow), which both oracles reject as non-constant; it pins the cpplet diagnostics
target_t5_issue2319_const_overflow_diagnosed|*|*|*|ill-formed by design: six static_asserts whose conditions overflow a signed type, which both oracles reject as non-constant (#2319); it pins the cpplet diagnostics
target_t7b_static_thread_zero_init|*|*|std/|std/thread includes std/type_traits, written over the cpplet intrinsics (`__is_void(T)`, …), which neither oracle defines — the hosted configuration (libstdc++) checks this file
target_t7b_host_handle_index|*|*|std/|std/fstream and std/filesystem are written over the cpplet `__cpplet_fs_*` intrinsics and std/type_traits over `__is_void(T)` & co., which neither oracle defines — the hosted configuration (libstdc++) checks the std:: legs of this file
target_t6s5_lrint_out_of_range|gcc|*|std/|std/cmath constrains its [cmath.syn]/3 promoted overloads with the cpplet intrinsic `__is_integral(T)` (#2572; std/type_traits uses it too), which clang has and g++ 13 does not — clang checks the std/ configuration of this file, and the hosted one (libstdc++) checks it under g++
target_t6s5_nan_payload|gcc|*|std/|std/cmath constrains its [cmath.syn]/3 promoted overloads with the cpplet intrinsic `__is_integral(T)` (#2572; std/type_traits uses it too), which clang has and g++ 13 does not — clang checks the std/ configuration of this file, and the hosted one (libstdc++) checks it under g++
target_t6s6_ilogb_sentinels|gcc|*|std/|std/cmath constrains its [cmath.syn]/3 promoted overloads with the cpplet intrinsic `__is_integral(T)` (#2572; std/type_traits uses it too), which clang has and g++ 13 does not — clang checks the std/ configuration of this file, and the hosted one (libstdc++) checks it under g++
'

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
status=0
pass=0

skip_reason() {
    printf '%s\n' "$skips" | awk -F'|' -v f="$1" -v o="$2" -v t="$3" -v c="$4" '
        $1 == f && ($2 == o || $2 == "*") && ($3 == t || $3 == "*") && ($4 == c || $4 == "*") {
            print $5; found = 1; exit }
        END { exit !found }'
}

# run <file> <oracle> <triple> <config> <argv…>
run() {
    local file=$1 oracle=$2 triple=$3 config=$4; shift 4
    local base reason
    base=$(basename "$file" .in)
    "$@" -std=c++23 -fsyntax-only -x c++ "$file" >"$tmp/log" 2>&1
    local rc=$?
    if reason=$(skip_reason "$base" "$oracle" "$triple" "$config"); then
        if [ $rc -eq 0 ]; then
            echo "  FAIL $base $oracle $triple $config — STALE skip entry (it compiles now)"
            status=1
        else
            echo "  skip $base $oracle $triple $config — $reason"
        fi
        return
    fi
    if [ $rc -ne 0 ]; then
        echo "  FAIL $base $oracle $triple $config:"
        grep -E 'error' "$tmp/log" | head -8 | sed 's/^/      /'
        status=1
    else
        pass=$((pass + 1))
    fi
}

# cpplet's macros as a header for -include, each behind #ifndef.
for triple in $triples; do
    if ! "$cpplet" --target="$triple" --dump-predefined-macros >"$tmp/all-$triple.h" 2>"$tmp/err"; then
        echo "  FAIL cpplet --target=$triple --dump-predefined-macros: $(cat "$tmp/err")"
        exit 1
    fi
    # (not `__cpplet__`: it means "compiled BY cpplet", which this is not;
    # nor `__STDCPP_FLOAT{16,32,64,128}_T__` / `__STDCPP_BFLOAT16_T__`:
    # each says "the COMPILER has this type", a fact no header can supply
    # — std/limits and std/cmath declare `_Float32` & co. behind them, so
    # lending one to an oracle without the type (clang 18 defines none of
    # the five: in C++ it has no `_Float32` / `_Float64` / `_Float128` and
    # no `BF16` literal suffix) fails on the oracle's missing keyword, not
    # on a target fact.
    # An oracle that has the type defines the macro itself (g++ 13: all
    # five where cpplet does, as tools/target-macro-oracle.py checks) and
    # compiles those declarations; one that lacks it compiles them out,
    # as its own library would, and still checks the rest of the file.)
    grep -v -E '^#define (__cpplet__|__STDCPP_B?FLOAT[0-9]+_T__) ' "$tmp/all-$triple.h" \
        | sed -E 's/^#define ([A-Za-z_][A-Za-z0-9_]*)(.*)$/#ifndef \1\n#define \1\2\n#endif/' \
        >"$tmp/cpplet-$triple.h"
    # The one intrinsic that a header the corpus includes calls outside of a template
    # and cannot declare itself: `va_start` of std/cstdarg.
    echo 'void* __cpplet_va_area();' >>"$tmp/cpplet-$triple.h"
done
# The hosted leg of each triple: its g++ (tools/target-oracles.txt) with
# the triple's C library and libstdc++. In CI it is REQUIRED (the workflow
# installs the packages the table names): a missing one must not silently
# turn the check into documentation.
hosted=" "
for triple in $triples; do
    if ! set_gxx_argv "$triple"; then
        echo "  FAIL: no oracle line for $triple in tools/target-oracles.txt"
        exit 1
    fi
    if printf '#include <ctime>\n#include <cstdint>\n' \
            | "${gxx_argv[@]}" -std=c++23 -fsyntax-only -x c++ - >/dev/null 2>&1; then
        hosted="$hosted$triple "
    elif [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ]; then
        echo "  FAIL: no hosted C library for $triple in CI — install $(hosted_packages "$triple") (the CI workflow does)"
        exit 1
    else
        echo "  note: no hosted C library for $triple ($(hosted_packages "$triple")) — its C-library"
        echo "        values (time_t, jmp_buf, …) are verified by documentation, not by a hosted oracle"
    fi
done

for file in "$@"; do
    has_include=0
    grep -qE '^[[:space:]]*#[[:space:]]*include' "$file" && has_include=1
    for triple in $triples; do
        set_gxx_argv "$triple"
        if [ $has_include -eq 0 ]; then
            run "$file" clang "$triple" freestanding "$clangxx" --target="$triple"
            run "$file" gcc "$triple" freestanding "${gxx_argv[@]}"
            continue
        fi
        run "$file" clang "$triple" std/ "$clangxx" --target="$triple" -nostdinc++ -I "$std" \
            -include "$tmp/cpplet-$triple.h"
        run "$file" gcc "$triple" std/ "${gxx_argv[@]}" -nostdinc++ -I "$std" \
            -include "$tmp/cpplet-$triple.h"
        case "$hosted" in
        *" $triple "*)
            run "$file" clang "$triple" hosted "$clangxx" --target="$triple"
            run "$file" gcc "$triple" hosted "${gxx_argv[@]}" ;;
        esac
    done
done
[ $status -eq 0 ] && echo "  ok — $pass compilations of $# corpus files"
exit $status
