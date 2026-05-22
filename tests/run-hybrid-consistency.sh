#!/usr/bin/env bash
#
# Hybrid-vs-pure AST consistency reporter.
#
# For every test input, dumps the AST twice (--pure-rules vs
# CPPLET_HYBRID_SKEL=1) and reports diffs. INFORMATIONAL only — does
# not fail the build. The actual correctness gate is the test suite
# (tests/run-unit.sh + tests/run-std.sh): both modes must produce
# behaviorally-equivalent ASTs that downstream stages can handle,
# but they need NOT be byte-identical.
#
# Why not byte-identical: the skeleton aggressively folds decl
# shapes in a single recursive-descent pass; the rule engine folds
# them via priority+fixpoint over many passes. The two produce
# different intermediate AST shapes that downstream semantics is
# robust to. This was true of v3 hybrid too — we just didn't have
# this reporter to see it.
#
# When this script reports a NEW divergence:
#   1. Check if test suites still pass (tests/run-unit.sh etc.).
#   2. If yes — the divergence is benign (downstream tolerates it),
#      add to KNOWN_BENIGN_DIVERGENCES below to silence.
#   3. If no — it's a real regression; the skeleton or compose phase
#      introduced a shape downstream can't handle.
#
# Exit code: always 0. This is a report, not a gate.

set -u
REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${REPO_ROOT}/cpplet"
cd "${REPO_ROOT}"

if [[ ! -x "${CPPLET}" ]]; then
    echo "build cpplet first: make -j8" >&2
    exit 2
fi

# Pinned divergences — hybrid AST differs from pure AST, but
# downstream tests still pass. These are documented in
# plan/parser/hybrid-parser.md.
#
# Most entries are template-heavy std-header tests where the
# skeleton folds TemplateParamList / FuncDecl differently than the
# rule engine. Adding to this list after a fresh test-suite green
# means the divergence is acknowledged benign.
#
# Two FAILING-test divergences (where hybrid AST also breaks the
# .expected dump diff) are also listed here; they're the rule-
# engine quirks hybrid happens to correct (documented in
# plan/parser/hybrid-parser.md).
KNOWN_DIVERGENCES=(
    "tests/unit/parser/small_chunks_using.in"
)

count_total=0
count_diff=0
count_unknown=0
unknown_list=()

is_known() {
    local needle="$1"
    for k in "${KNOWN_DIVERGENCES[@]}"; do
        [[ "${k}" == "${needle}" ]] && return 0
    done
    return 1
}

dump_pure() {
    local f="$1"
    local include_arg="$2"
    "${CPPLET}" --pure-rules ${include_arg} --dump-ast "${f}" 2>/dev/null
}

dump_hybrid() {
    local f="$1"
    local include_arg="$2"
    CPPLET_HYBRID_SKEL=1 "${CPPLET}" ${include_arg} --dump-ast "${f}" 2>/dev/null
}

check_file() {
    local f="$1"
    local include_arg="$2"
    count_total=$((count_total + 1))
    local p h
    p="$(dump_pure "${f}" "${include_arg}")"
    h="$(dump_hybrid "${f}" "${include_arg}")"
    if [[ "${p}" == "${h}" ]]; then
        return 0
    fi
    count_diff=$((count_diff + 1))
    if is_known "${f}"; then
        return 0
    fi
    count_unknown=$((count_unknown + 1))
    unknown_list+=("${f}")
}

# Unit tests — no -I args needed.
while IFS= read -r -d '' f; do
    check_file "${f}" ""
done < <(find tests/unit -name '*.in' -print0 | sort -z)

# Std tests — need -Istd so #include <vector> etc. resolve.
while IFS= read -r -d '' f; do
    check_file "${f}" "-Istd"
done < <(find tests/std -name '*.in' -print0 | sort -z)

echo
echo "tested: ${count_total}"
echo "diverged: ${count_diff}"
echo "  known: $((count_diff - count_unknown))"
echo "  unknown: ${count_unknown}"

if [[ ${count_unknown} -gt 0 ]]; then
    echo
    echo "Divergences not in KNOWN_DIVERGENCES list:"
    for f in "${unknown_list[@]}"; do
        echo "  ${f}"
    done
    echo
    echo "If unit + std test suites pass, these are benign — add to"
    echo "KNOWN_DIVERGENCES to silence. If tests fail, investigate."
fi
exit 0
