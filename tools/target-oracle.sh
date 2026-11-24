#!/bin/bash
# target-oracle.sh [triple…]   (#2300, docs/design/target-abi.md §7)
#
# Checks cpplet's target descriptions against the real compilers, so no
# fact in src/target/ is trusted from memory. For each triple (default:
# every description the registry knows, read from the driver) it runs
#
#   ./cpplet --target=<triple> --dump-target > <tmp>/<triple>.cpp
#
# and compiles that file of tagged static_asserts with
#
#   clang++ --target=<triple> -std=c++23 -fsyntax-only
#   <the triple's g++>        -std=c++23 -fsyntax-only
#
# The g++ of each triple is tools/target-oracles.txt's (`g++`,
# `i686-linux-gnu-g++`);
# a registered triple without a line there FAILS. Every failing assertion is reported by its `// fact:<id>` tag. A failure
# is FATAL unless it is a documented divergence below — a fact where the
# two oracles disagree and the description follows g++/glibc (design §0
# decision 3). A documented divergence that stops failing is STALE, and
# that is fatal too, so the table cannot outlive the reason for an entry.
#
# A kind the description says is ABSENT appears as a guarded use
# (`#ifdef TGT_ABSENT_PROBE_<id>`); each is compiled once more with its
# macro defined, and the oracle must REJECT that line — otherwise the kind
# exists and the description is wrong.
#
# Hosted vs freestanding: the file includes <stddef.h>/<stdint.h>. When
# the oracle has the target's libc headers (x86_64 on a stock Linux box;
# a cross toolchain's, tools/target-oracles.txt) it compiles hosted —
# glibc's own typedefs; otherwise it compiles -ffreestanding — the
# compiler's own headers, which for g++ follow glibc and for clang do not
# (int_fast*).
#
# Then (T1) every predefined macro: tools/target-macro-oracle.py compares
# `cpplet --target=<t> --dump-predefined-macros` with both oracles' own
# macros, by value and type; and tools/target-corpus-oracle.sh compiles
# the target corpus with both oracles for both triples; and (T4)
# tools/target-corpus-cpplet.sh runs that corpus under cpplet itself for
# i386 in every accepted mode. Their verdicts are part of this script's.
#
# Prerequisites: clang++ (any recent; facts read with 18), g++ (13), python3.
# A missing compiler is a FAIL, never a skip.
#
# Env: CPPLET (default ./cpplet), CLANGXX (clang++), GXX (g++).
# Exit: 0 every fact holds or is a documented divergence; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cpplet=${CPPLET:-./cpplet}
clangxx=${CLANGXX:-clang++}
gxx=${GXX:-g++}
. tools/lib/target-oracles.sh
if [ $# -eq 0 ]; then
    registry=$(registry_triples) || { echo "FAIL: cannot read the target registry from $cpplet"; exit 1; }
    # shellcheck disable=SC2086
    set -- $registry
fi

# oracle|canonical triple|mode|fact|reason   (mode: hosted, freestanding, *)
divergences='
clang|x86_64-unknown-linux-gnu|freestanding|typedef:int_fast16_t|clang stdint.h: short, glibc: long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:uint_fast16_t|clang stdint.h: unsigned short, glibc: unsigned long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:int_fast32_t|clang stdint.h: int, glibc: long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:uint_fast32_t|clang stdint.h: unsigned int, glibc: unsigned long
clang|i386-unknown-linux-gnu|freestanding|typedef:int_fast16_t|clang stdint.h: short, glibc: int
clang|i386-unknown-linux-gnu|freestanding|typedef:uint_fast16_t|clang stdint.h: unsigned short, glibc: unsigned int
clang|i386-unknown-linux-gnu|*|max_align|clang 18 max_align_t has no __float128 member: 8; g++: 16
clang|i386-unknown-linux-gnu|*|max_align_size|clang 18 max_align_t {long long, long double}: 24; g++ (+ __float128): 48
clang|i386-unknown-linux-gnu|*|default_new_align|clang 18: 8; g++ and glibc >= 2.26 malloc: 16
clang|i386-unknown-linux-gnu|*|typedef:wchar_t(C)|clang 18 __WCHAR_TYPE__: int; g++ and glibc i386: long
clang|x86_64-unknown-linux-gnu|*|size:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|x86_64-unknown-linux-gnu|*|align:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|x86_64-unknown-linux-gnu|*|field:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|x86_64-unknown-linux-gnu|*|format:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|i386-unknown-linux-gnu|*|size:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|i386-unknown-linux-gnu|*|align:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|i386-unknown-linux-gnu|*|field:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|i386-unknown-linux-gnu|*|format:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|aarch64-unknown-linux-gnu|*|size:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|aarch64-unknown-linux-gnu|*|align:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|aarch64-unknown-linux-gnu|*|field:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|aarch64-unknown-linux-gnu|*|format:_Float128|clang 18 has no _Float128 in C++ (g++ 13 has it, a type distinct from __float128 / long double)
clang|x86_64-unknown-linux-gnu|*|size:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|x86_64-unknown-linux-gnu|*|align:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|x86_64-unknown-linux-gnu|*|field:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|x86_64-unknown-linux-gnu|*|format:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|x86_64-unknown-linux-gnu|*|size:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|x86_64-unknown-linux-gnu|*|align:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|x86_64-unknown-linux-gnu|*|field:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|x86_64-unknown-linux-gnu|*|format:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|i386-unknown-linux-gnu|*|size:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|i386-unknown-linux-gnu|*|align:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|i386-unknown-linux-gnu|*|field:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|i386-unknown-linux-gnu|*|format:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|i386-unknown-linux-gnu|*|size:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|i386-unknown-linux-gnu|*|align:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|i386-unknown-linux-gnu|*|field:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|i386-unknown-linux-gnu|*|format:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|aarch64-unknown-linux-gnu|*|size:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|aarch64-unknown-linux-gnu|*|align:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|aarch64-unknown-linux-gnu|*|field:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|aarch64-unknown-linux-gnu|*|format:_Float32|clang 18 has no _Float32 in C++ (g++ 13 has it, a type distinct from float, #2571)
clang|aarch64-unknown-linux-gnu|*|size:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|aarch64-unknown-linux-gnu|*|align:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|aarch64-unknown-linux-gnu|*|field:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|aarch64-unknown-linux-gnu|*|format:_Float64|clang 18 has no _Float64 in C++ (g++ 13 has it, a type distinct from double, #2571)
clang|aarch64-unknown-linux-gnu|*|max_atomic_inline_width|clang 18: 16-byte atomics always lock-free (128 bits); g++ 13: through libatomic (64)
'

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
status=0

# divergence <oracle> <triple> <mode> <fact> → prints the reason, rc 0 if listed
divergence() {
    printf '%s\n' "$divergences" | awk -F'|' -v o="$1" -v t="$2" -v m="$3" -v f="$4" '
        $1 == o && $2 == t && ($3 == m || $3 == "*") && $4 == f { print $5; found = 1; exit }
        END { exit !found }'
}

# errors_in <log> <file> → "line<TAB>fact" for every error IN <file>; an
# error anywhere else (a header) is printed as "header<TAB><text>".
errors_in() {
    local log=$1 file=$2
    grep -E ': (fatal )?error:' "$log" | while IFS= read -r e; do
        case "$e" in
            "$file":*)
                line=$(printf '%s' "${e#"$file":}" | cut -d: -f1)
                fact=$(sed -n "${line}p" "$file" | grep -oE '// fact:.*$' | sed 's#^// fact:##')
                printf '%s\t%s\n' "$line" "${fact:-<untagged>}" ;;
            *) printf 'header\t%s\n' "$e" ;;
        esac
    done | sort -u
}

# check <oracle-name> <file> <triple> <compiler argv…>
check() {
    local oracle=$1 file=$2 triple=$3; shift 3
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "  $oracle: FAIL — compiler '$1' not found (prerequisite; see the header)"
        status=1; return
    fi
    local mode=hosted modeflag=""
    if ! printf '#include <stdint.h>\n' | "$@" -std=c++23 -x c++ -fsyntax-only - >/dev/null 2>&1; then
        mode=freestanding; modeflag=-ffreestanding
    fi
    local log=$tmp/$oracle.log failed=$tmp/$oracle.failed
    "$@" -std=c++23 $modeflag -fsyntax-only "$file" >"$log" 2>&1
    local rc=$?
    errors_in "$log" "$file" >"$failed"
    local bad=0 known=0 line fact reason
    while IFS=$'\t' read -r line fact; do
        if [ "$line" = header ]; then
            echo "  $oracle ($mode): FAIL — error outside the dump: $fact"
            bad=$((bad + 1))
        elif reason=$(divergence "$oracle" "$triple" "$mode" "$fact"); then
            echo "  $oracle ($mode): known divergence $fact — $reason"
            known=$((known + 1))
        else
            echo "  $oracle ($mode): FAIL line $line fact:$fact"
            sed -n "${line}p" "$file" | sed 's/^/      /'
            bad=$((bad + 1))
        fi
    done <"$failed"
    if [ $rc -ne 0 ] && [ ! -s "$failed" ]; then
        echo "  $oracle ($mode): FAIL — compiler exited $rc with no attributable error:"
        head -5 "$log" | sed 's/^/      /'
        bad=$((bad + 1))
    fi
    # A listed divergence that no longer fails is a stale table entry.
    while read -r fact; do
        [ -n "$fact" ] || continue
        if ! cut -f2 "$failed" | grep -qxF "$fact"; then
            echo "  $oracle ($mode): FAIL — STALE divergence entry $fact (it holds now)"
            bad=$((bad + 1))
        fi
    done < <(printf '%s\n' "$divergences" | awk -F'|' -v o="$oracle" -v t="$triple" -v m="$mode" \
                 '$1 == o && $2 == t && ($3 == m || $3 == "*") { print $4 }')
    # Every absent kind: the oracle must reject its probe line.
    local probes=0 macro pline
    while read -r macro; do
        probes=$((probes + 1))
        pline=$(grep -n "^#ifdef $macro\$" "$file" | cut -d: -f1); pline=$((pline + 1))
        fact=$(sed -n "${pline}p" "$file" | grep -oE '// fact:.*$' | sed 's#^// fact:##')
        "$@" -std=c++23 $modeflag -fsyntax-only -D"$macro" "$file" >"$log.probe" 2>&1
        if ! errors_in "$log.probe" "$file" | cut -f1 | grep -qx "$pline"; then
            echo "  $oracle ($mode): FAIL fact:$fact — the oracle ACCEPTS a kind the description says is absent"
            bad=$((bad + 1))
        fi
    done < <(grep -oE '^#ifdef TGT_ABSENT_PROBE_[A-Za-z0-9_]+$' "$file" | sed 's/^#ifdef //')
    local facts
    facts=$(grep -c '// fact:' "$file")
    if [ $bad -eq 0 ]; then
        echo "  $oracle ($mode): ok — $facts assertions ($probes absent-kind probes), $known known divergence(s)"
    else
        status=1
    fi
}

for triple in "$@"; do
    file=$tmp/$triple.cpp
    if ! "$cpplet" --target="$triple" --dump-target >"$file" 2>"$tmp/dump.err"; then
        echo "$triple: FAIL — cpplet --dump-target:"; sed 's/^/  /' "$tmp/dump.err"
        status=1; continue
    fi
    canon=$(head -1 "$file" | sed 's#^// cpplet --dump-target: ##')
    echo "$triple ($canon):"
    if ! set_gxx_argv "$canon"; then
        echo "  FAIL — no oracle line for $canon in tools/target-oracles.txt"; status=1; continue
    fi
    check clang "$file" "$canon" "$clangxx" --target="$canon"
    check gcc "$file" "$canon" "${gxx_argv[@]}"
done

# T1: the predefined macros, each by value and type against both oracles'
# own (`--dump-predefined-macros`; the method and its divergence table are
# in the script's header).
echo "predefined macros (tools/target-macro-oracle.py):"
CPPLET=$cpplet CLANGXX=$clangxx GXX=$gxx python3 tools/target-macro-oracle.py "$@" \
    | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T1: the target corpus (tests/unit/tree_interp/target_t*.in) under both
# oracles for both triples, with cpplet's own std/ and the real library.
echo "target corpus (tools/target-corpus-oracle.sh):"
CLANGXX=$clangxx GXX=$gxx tools/target-corpus-oracle.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T4: the corpus's third leg — cpplet ITSELF for every non-default triple,
# in every mode the driver accepts for it, every i386 static_assert held to
# cpplet's own answer under --dump-tree-ir, and the refused modes still
# refused. Run with the gates' C6 knob (CPPLET_UNTYPED_STRICT, default on
# here as in CI's unit step).
echo "target corpus under cpplet (tools/target-corpus-cpplet.sh):"
CPPLET=$cpplet CPPLET_UNTYPED_STRICT=${CPPLET_UNTYPED_STRICT-1} \
    tools/target-corpus-cpplet.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T5: the soft x87 engine bit-for-bit against the host's x87 long double
# (skipped, and passing, on a host without one).
echo "soft x87 engine (tools/softfloat-oracle.sh):"
tools/softfloat-oracle.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T5 review B1: the soft <cmath> — exact ops and specials bit for bit
# against glibc's x87 libm, the transcendentals' ulp error against mpmath.
echo "soft <cmath> (tools/softmath-oracle.sh):"
tools/softmath-oracle.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T6 S3: the soft binary128 against the host's `__float128` (libgcc
# soft-fp), glibc's *f128 <cmath> and libquadmath, bit for bit.
echo "soft binary128 (tools/quad-oracle.sh):"
tools/quad-oracle.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1

# T6 S2: every target's NaN rules (target::NanRules) against its own
# hardware and C library — natively, as i686, under qemu-aarch64 — through
# cpplet itself and through the engine model, bit for bit.
echo "NaN rules (tools/nan-oracle.sh):"
CPPLET=$cpplet GXX=$gxx tools/nan-oracle.sh | sed 's/^/  /'
[ "${PIPESTATUS[0]}" -eq 0 ] || status=1
exit $status
