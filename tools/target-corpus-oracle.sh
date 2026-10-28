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
#   g++ [-m32]                -std=c++23 -fsyntax-only
#
# for x86_64-unknown-linux-gnu AND i386-unknown-linux-gnu — so the i386
# expectations are checked before cpplet can compile for i386 at all. A
# file that includes a header is compiled in two configurations:
#
#   std/     -nostdinc++ -I std : cpplet's OWN std/ headers under the
#            oracle, for both triples — the strongest check: the same
#            std/ that derives everything from the target macros must
#            satisfy the asserts of each triple under the real compilers;
#   hosted   the oracle's own library (libstdc++ / glibc), x86_64 only
#            (no -m32 libc is installed): the expectations themselves
#            agree with the real toolchain.
#
# A header-free file is compiled once per triple (freestanding). Every
# compilation must succeed; a combination that cannot is listed in the
# skip table below with its reason (a stale entry — one that compiles now —
# is a FAIL, like the other two oracle scripts).
#
# Env: CLANGXX (clang++), GXX (g++), STD (the std/ directory, default
# std — a mutated copy is how the corpus's own power is measured).
# Exit: 0 all pass; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
clangxx=${CLANGXX:-clang++}
gxx=${GXX:-g++}
std=${STD:-std}
[ $# -gt 0 ] || set -- tests/unit/tree_interp/target_t*.in

# file-basename|oracle|triple|config|reason   (oracle/triple/config may be *)
skips='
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

for file in "$@"; do
    has_include=0
    grep -qE '^[[:space:]]*#[[:space:]]*include' "$file" && has_include=1
    for triple in x86_64-unknown-linux-gnu i386-unknown-linux-gnu; do
        case "$triple" in
            x86_64-*) gflags=() ;;
            *) gflags=(-m32) ;;
        esac
        if [ $has_include -eq 0 ]; then
            run "$file" clang "$triple" freestanding "$clangxx" --target="$triple"
            run "$file" gcc "$triple" freestanding "$gxx" "${gflags[@]}"
            continue
        fi
        run "$file" clang "$triple" std/ "$clangxx" --target="$triple" -nostdinc++ -I "$std"
        run "$file" gcc "$triple" std/ "$gxx" "${gflags[@]}" -nostdinc++ -I "$std"
        if [ "$triple" = x86_64-unknown-linux-gnu ]; then
            run "$file" clang "$triple" hosted "$clangxx" --target="$triple"
            run "$file" gcc "$triple" hosted "$gxx"
        fi
    done
done
[ $status -eq 0 ] && echo "  ok — $pass compilations of $# corpus files"
exit $status
