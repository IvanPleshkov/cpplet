#!/bin/bash
# target-oracle.sh [triple…]   (#2300, docs/design/target-abi.md §7)
#
# Checks cpplet's target descriptions against the real compilers, so no
# fact in src/target/ is trusted from memory. For each triple (default:
# both T0 descriptions) it runs
#
#   ./cpplet --target=<triple> --dump-target > <tmp>/<triple>.cpp
#
# and compiles that file of tagged static_asserts with
#
#   clang++ --target=<triple> -std=c++23 -fsyntax-only
#   g++ [-m32]                -std=c++23 -fsyntax-only
#
# Every failing assertion is reported by its `// fact:<id>` tag. A failure
# is FATAL unless it is a documented divergence below — a fact where the
# two oracles disagree and the description follows g++/glibc (design §0
# decision 3). A documented divergence that stops failing is reported as
# STALE, so the table cannot outlive the reason for an entry.
#
# Hosted vs freestanding: the file includes <stddef.h>/<stdint.h>. When
# the oracle has the target's libc headers (x86_64 on this machine) it
# compiles hosted — glibc's own typedefs; otherwise (-m32 / i386 without
# multilib headers) it compiles -ffreestanding — the compiler's own
# headers, which for g++ follow glibc and for clang do not (int_fast*).
#
# Env: CPPLET (default ./cpplet), CLANGXX (clang++), GXX (g++).
# Exit: 0 every fact holds or is a documented divergence; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cpplet=${CPPLET:-./cpplet}
clangxx=${CLANGXX:-clang++}
gxx=${GXX:-g++}
[ $# -gt 0 ] || set -- x86_64-unknown-linux-gnu i386-unknown-linux-gnu

# oracle|canonical triple|mode|fact|reason   (mode: hosted, freestanding, *)
divergences='
clang|x86_64-unknown-linux-gnu|freestanding|typedef:int_fast16_t|clang stdint.h: short, glibc: long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:uint_fast16_t|clang stdint.h: unsigned short, glibc: unsigned long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:int_fast32_t|clang stdint.h: int, glibc: long
clang|x86_64-unknown-linux-gnu|freestanding|typedef:uint_fast32_t|clang stdint.h: unsigned int, glibc: unsigned long
clang|i386-unknown-linux-gnu|freestanding|typedef:int_fast16_t|clang stdint.h: short, glibc: int
clang|i386-unknown-linux-gnu|freestanding|typedef:uint_fast16_t|clang stdint.h: unsigned short, glibc: unsigned int
clang|i386-unknown-linux-gnu|*|max_align|clang 18 max_align_t has no __float128 member: 8; g++: 16
clang|i386-unknown-linux-gnu|*|default_new_align|clang 18: 8; g++ and glibc >= 2.26 malloc: 16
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

# check <oracle-name> <file> <triple> <compiler argv…>
check() {
    local oracle=$1 file=$2 triple=$3; shift 3
    local mode=hosted modeflag=""
    if ! printf '#include <stdint.h>\n' | "$@" -std=c++23 -x c++ -fsyntax-only - >/dev/null 2>&1; then
        mode=freestanding; modeflag=-ffreestanding
    fi
    local log=$tmp/$oracle.log
    "$@" -std=c++23 $modeflag -fsyntax-only "$file" >"$log" 2>&1
    local rc=$?
    # Every error line → the fact tag of its source line.
    local failed=$tmp/$oracle.failed
    grep -oE "^[^:]*:[0-9]+:[0-9]+: error" "$log" | cut -d: -f2 | sort -un | while read -r line; do
        fact=$(sed -n "${line}p" "$file" | grep -oE '// fact:.*$' | sed 's#^// fact:##')
        printf '%s\t%s\n' "$line" "${fact:-<untagged>}"
    done >"$failed"
    local bad=0 known=0
    while IFS=$'\t' read -r line fact; do
        if reason=$(divergence "$oracle" "$triple" "$mode" "$fact"); then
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
    printf '%s\n' "$divergences" | awk -F'|' -v o="$oracle" -v t="$triple" -v m="$mode" \
        '$1 == o && $2 == t && ($3 == m || $3 == "*") { print $4 }' | while read -r fact; do
        cut -f2 "$failed" | grep -qxF "$fact" || echo "  $oracle ($mode): STALE divergence entry $fact (it holds now)"
    done
    local facts
    facts=$(grep -c '// fact:' "$file")
    if [ $bad -eq 0 ]; then
        echo "  $oracle ($mode): ok — $facts assertions, $known known divergence(s)"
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
    case "$canon" in
        x86_64-unknown-linux-gnu) gflags=() ;;
        i386-unknown-linux-gnu) gflags=(-m32) ;;
        *) echo "  no g++ spelling for $canon"; status=1; gflags=() ;;
    esac
    check clang "$file" "$canon" "$clangxx" --target="$canon"
    check gcc "$file" "$canon" "$gxx" "${gflags[@]}"
done
exit $status
