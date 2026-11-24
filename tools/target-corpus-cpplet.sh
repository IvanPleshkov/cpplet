#!/bin/bash
# target-corpus-cpplet.sh [file…]   (#2300 T4, docs/design/target-abi.md §7)
#
# The target corpus's THIRD leg: cpplet itself, for every non-default
# triple, in every mode the driver runs. The corpus (default:
# tests/unit/tree_interp/target_t*.in) carries its expectations for both
# triples as static_asserts under `#if defined(__x86_64__)` / `__i386__`;
# the unit suite runs it on x86_64 and tools/target-corpus-oracle.sh
# compiles it with clang++ and g++ for both. This script runs
#
#   ./cpplet --target=<triple> <mode> [the file's .args] <file>
#
# for each accepted mode — the five token dumps, --dump-ast, the pipeline
# dumps --dump-symbols / --dump-resolved-ast / --dump-instantiations /
# --dump-instance-symbols, and --dump-tree-ir — and requires exit 0 from
# every one. --dump-tree-ir is the mode that evaluates every static_assert
# (the IR checks them), so it is where an i386 expectation is held to
# cpplet's answer; the earlier modes are its prefixes and must run clean.
# Since T7e stage 4 the driver refuses no mode for a known target, so each
# file is also run with --execute for the triple and held to its exit
# status and output exactly as the unit suite holds it — the per-target
# `.<triple>.exit` / `.<triple>.expected` override where one exists, the
# default `.exit` / `.expected` otherwise (absent ≡ 0 / no output) — and
# the no-mode stub must answer for the triple as for the default (exit 1,
# "pipeline incomplete"), never with a target refusal.
#
# A `_diagnosed` corpus file pins a construct cpplet REFUSES (a GNU layout
# attribute, `#pragma pack`, an ill-formed `offsetof`): it must exit with
# its `.exit` code and print its `.expected` diagnostics under
# --dump-tree-ir for every triple, and is not run in the other modes.
# Every corpus file, on every triple the default one included, must also
# PARSE every assertion it holds: the number of `static_assert` tokens in
# --dump-preprocessed-tokens (after the `__x86_64__` / `__i386__` /
# `__clang__` conditionals) must equal the number of StaticAssertDecl
# nodes in --dump-ast. The parser drops some shapes without a word (#2337:
# `static_assert(!C<T, N + 1>)` left loose tokens, no declaration, and the
# assertion — 47 of them across the T4 corpus — checked nothing), so a
# passing --dump-tree-ir alone does not prove an assertion was asked.
# A corpus file with a `.skip` (a known cpplet bug, first line naming the
# issue) is skipped here too, counted and printed separately; a skip whose
# file now passes every mode is STALE and FAILS, like the oracle scripts'.
# The environment is passed through (CI sets CPPLET_UNTYPED_STRICT=1).
#
# Env: CPPLET (default ./cpplet), TRIPLES (default: every canonical triple
# of the registry but the default one, read from the driver — today
# i386-unknown-linux-gnu and aarch64-unknown-linux-gnu).
# Exit: 0 every file passes every mode; 1 otherwise.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
cpplet=${CPPLET:-./cpplet}
[ $# -gt 0 ] || set -- tests/unit/tree_interp/target_t*.in
[ -x "$cpplet" ] || { echo "  FAIL: $cpplet is not built"; exit 1; }
# The registry, through the driver: `--dump-target` names the default
# description on its first line, and an unknown triple is answered with
# every canonical one (`target::canonical_triples`) — so no triple is
# spelled here. The default is read even under TRIPLES: the parsed-assertion
# count below covers it too.
default=$("$cpplet" --dump-target | sed -n '1s|^// cpplet --dump-target: ||p')
if [ -z "$default" ]; then
    echo "  FAIL: could not read the default target from $cpplet --dump-target"
    exit 1
fi
if [ -n "${TRIPLES:-}" ]; then
    triples=$TRIPLES
else
    known=$("$cpplet" --target=cpplet-no-such-triple --dump-target 2>&1 \
            | sed -n 's/.*(use \(.*\))$/\1/p' | sed 's/ or / /g')
    triples=
    for t in $known; do [ "$t" = "$default" ] || triples="$triples $t"; done
    if [ -z "$default" ] || [ -z "$triples" ]; then
        echo "  FAIL: could not read the target registry from $cpplet (default='$default', known='$known')"
        exit 1
    fi
fi

modes=(--dump-pp-tokens --dump-preprocessed-tokens --dump-escape-resolved-tokens
       --dump-concatenated-tokens --dump-tokens --dump-ast --dump-symbols
       --dump-resolved-ast --dump-instantiations --dump-instance-symbols
       --dump-tree-ir)

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
status=0
pass=0
skipped=0
diagnosed=0

# The cpplet flags of a test's .args file (the lines before a bare `--`)
# in `args`; the guest tail (`--` and after) in `tail_args`.
read_args() {
    args=()
    tail_args=()
    local a=${1%.in}.args
    [ -f "$a" ] || return 0
    local l in_tail=0
    while IFS= read -r l || [ -n "$l" ]; do
        [ "$l" = "--" ] && in_tail=1
        [ -n "$l" ] || continue
        if [ $in_tail -eq 1 ]; then tail_args+=("$l"); else args+=("$l"); fi
    done <"$a"
}

# The file a test is graded by for a triple: its per-target override, or
# the default one (printed empty when neither exists).
graded_file() {
    local base=${1%.in} triple=$2 ext=$3
    if [ -f "$base.$triple.$ext" ]; then echo "$base.$triple.$ext"
    elif [ -f "$base.$ext" ]; then echo "$base.$ext"
    fi
}

# Every assertion parsed (#2337) — on the default triple too (once, even
# when TRIPLES names it). Both dumps must succeed: two refused dumps would
# count 0 == 0 — except in a `_diagnosed` file, which may be refused there
# by design.
asserts=0
count_triples=$default
for t in $triples; do [ "$t" = "$default" ] || count_triples="$count_triples $t"; done
for triple in $count_triples; do
    for file in "$@"; do
        base=$(basename "$file" .in)
        read_args "$file"
        "$cpplet" --target="$triple" --dump-preprocessed-tokens "${args[@]}" "$file" \
            >"$tmp/pp" 2>"$tmp/pperr"
        pprc=$?
        "$cpplet" --target="$triple" --dump-ast "${args[@]}" "$file" \
            >"$tmp/ast" 2>"$tmp/asterr"
        astrc=$?
        if [ $pprc -ne 0 ] || [ $astrc -ne 0 ]; then
            # A `_diagnosed` file may be refused this early by design (a
            # `#pragma pack` is a preprocessor error); its refusal is held
            # to its pinned diagnostics below, so it has nothing to count.
            case "$base" in *_diagnosed) continue ;; esac
            echo "  FAIL $base $triple: cannot count its static_asserts — --dump-preprocessed-tokens exit $pprc, --dump-ast exit $astrc"
            cat "$tmp/pperr" "$tmp/asterr" | grep -v '^$' | head -4 | sed 's/^/      /'
            status=1
            continue
        fi
        want=$(grep -c '^Identifier "static_assert"' "$tmp/pp")
        got=$(grep -c '(StaticAssertDecl' "$tmp/ast")
        if [ "$want" != "$got" ]; then
            echo "  FAIL $base $triple: $want static_assert(s) in the source, $got StaticAssertDecl(s) in --dump-ast — the parser dropped $((want - got)) (#2337)"
            status=1
        fi
        asserts=$((asserts + got))
    done
done

for triple in $triples; do
    # No mode: the phases-1-3 stub, as for the default target — no refusal.
    probe=$1
    "$cpplet" --target="$triple" "$probe" >"$tmp/out" 2>&1
    rc=$?
    if [ $rc -ne 1 ] || ! grep -q "pipeline incomplete" "$tmp/out"; then
        echo "  FAIL $triple (no mode): expected the stub (exit 1, \"pipeline incomplete\"), got exit $rc"
        head -3 "$tmp/out" | sed 's/^/      /'
        status=1
    fi
    for file in "$@"; do
        base=$(basename "$file" .in)
        read_args "$file"
        skip=${file%.in}.skip
        failed=0
        case "$base" in
        *_diagnosed)
            # A `_diagnosed` file pins a REJECTION (a construct cpplet
            # refuses rather than mis-lays out): under --dump-tree-ir — the
            # mode that runs every stage — it must exit with its .exit code
            # (and print its .expected diagnostics) for this triple too.
            want=$(cat "${file%.in}.exit" 2>/dev/null || echo 0)
            "$cpplet" --target="$triple" --dump-tree-ir "${args[@]}" "$file" \
                >/dev/null 2>"$tmp/err"
            rc=$?
            if [ "$rc" != "$want" ] || { [ -f "${file%.in}.expected" ] \
                    && ! diff -q "${file%.in}.expected" "$tmp/err" >/dev/null; }; then
                echo "  FAIL $base $triple --dump-tree-ir: exit $rc (want $want) or diagnostics differ"
                head -6 "$tmp/err" | sed 's/^/      /'
                status=1
            else
                diagnosed=$((diagnosed + 1))
            fi
            continue ;;
        esac
        for mode in "${modes[@]}"; do
            "$cpplet" --target="$triple" "$mode" "${args[@]}" "$file" \
                >/dev/null 2>"$tmp/err"
            rc=$?
            if [ $rc -ne 0 ]; then
                failed=1
                if [ ! -f "$skip" ]; then
                    echo "  FAIL $base $triple $mode: exit $rc"
                    grep -v '^$' "$tmp/err" | head -6 | sed 's/^/      /'
                    status=1
                fi
            else
                pass=$((pass + 1))
            fi
        done
        # --execute, graded like the unit suite grades it for this triple.
        want=0
        exitf=$(graded_file "$file" "$triple" exit)
        [ -n "$exitf" ] && want=$(tr -d ' \t\r\n' <"$exitf")
        expf=$(graded_file "$file" "$triple" expected)
        "$cpplet" --target="$triple" --execute "${args[@]}" "$file" "${tail_args[@]}" \
            >"$tmp/out" 2>&1
        rc=$?
        if [ -n "$expf" ]; then cp "$expf" "$tmp/want"; else : >"$tmp/want"; fi
        if [ "$rc" != "$((10#$want))" ] || ! diff -q "$tmp/want" "$tmp/out" >/dev/null; then
            failed=1
            if [ ! -f "$skip" ]; then
                echo "  FAIL $base $triple --execute: exit $rc (want $((10#$want))) or output differs from ${expf:-no output}"
                grep -v '^$' "$tmp/out" | head -6 | sed 's/^/      /'
                status=1
            fi
        else
            pass=$((pass + 1))
        fi
        if [ -f "$skip" ]; then
            if [ $failed -eq 0 ]; then
                echo "  FAIL $base $triple — STALE skip ($(head -1 "$skip" | cut -c1-60)…): every mode passes now"
                status=1
            else
                echo "  skip $base $triple — $(head -1 "$skip" | cut -c1-100)"
                skipped=$((skipped + 1))
            fi
        fi
    done
done
[ $status -eq 0 ] && echo "  ok — $pass runs of $# corpus files × $(( ${#modes[@]} + 1 )) modes (--execute graded), $diagnosed diagnosed as pinned, $skipped skipped, the no-mode stub holds, $asserts static_asserts parsed"
exit $status
