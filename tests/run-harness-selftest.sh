#!/usr/bin/env bash
#
# Self-test for tests/run-unit.sh's verdict accounting (#293).
#
# #293 was not a compiler bug: `tests/unit/template/` was not a runner-
# mapped kind, so a real behavioural regression test fell through to the
# "no .expected" branch, printed SKIP, and was counted as a PASS. The
# suite read 973/0 green while one of its tests asserted nothing.
#
# The holes were closed by #294 (missing golden FAILs; `.skip` is the
# only opt-out) and #458 (unmapped kind FAILs; skips are counted apart
# from passes) — but nothing PINNED them, so they could silently rot
# back. This script does: it points run-unit.sh at tests/harness-fixtures
# (a deliberately failing 5-case tree) via the UNIT_DIR override and
# asserts the exact verdict for each case plus the summary counts.
#
#   tests/run-harness-selftest.sh
#
# Exit 0 when every invariant holds, 1 otherwise. Not part of the unit
# suite: the fixtures live outside tests/unit/ precisely so run-unit.sh
# cannot discover them.
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
cd "${REPO_ROOT}"

out="$(UNIT_DIR=tests/harness-fixtures tests/run-unit.sh 2>&1)"
suite_exit=$?

failures=0
check() {
    local what="$1" pattern="$2"
    if grep -qF -- "${pattern}" <<< "${out}"; then
        echo "ok   ${what}"
    else
        echo "FAIL ${what}"
        echo "     expected to find: ${pattern}"
        failures=$((failures + 1))
    fi
}

# A tree_interp test that behaves passes — the control. Without it a
# broken cpplet would make every other assertion below vacuously true.
check "a correct behavioural test PASSes" \
      "PASS tree_interp/ok.in"

# The exit code is really gated (absent `.exit` means 0, not "anything").
check "a wrong exit code FAILs" \
      "FAIL tree_interp/wrong_exit.in"

# #294: `.skip` is the only opt-out, and it says SKIP — not PASS.
check "an explicitly parked test SKIPs" \
      "SKIP tree_interp/parked.in"

# #294: a dump test with no golden asserts nothing, so it must not pass.
check "a dump test with no golden FAILs" \
      "FAIL parser/no_golden.in"
check "the missing-golden failure explains itself" \
      "no golden:"

# #458 / the #293 shape itself: an unmapped parent directory is a harness
# bug. This is the assertion that would have caught #293 on the day.
check "an unmapped test kind FAILs" \
      "FAIL template/unmapped.in"
check "the unmapped-kind failure names the kind" \
      "unknown test kind 'template'"

# The accounting itself: 1 pass, 3 fails, 1 skip — the skip counted on
# its own line, NOT folded into `passed`.
check "skips are counted apart from passes" \
      "passed: 1, failed: 3, skipped: 1"

# A suite with failures must exit non-zero, or CI reads it as green.
if [[ ${suite_exit} -eq 0 ]]; then
    echo "FAIL a suite with failures exits non-zero"
    echo "     run-unit.sh exited 0 on a tree with 3 failing tests"
    failures=$((failures + 1))
else
    echo "ok   a suite with failures exits non-zero"
fi

echo
if [[ ${failures} -eq 0 ]]; then
    echo "harness self-test: all invariants hold"
    exit 0
fi
echo "harness self-test: ${failures} invariant(s) broken"
echo
echo "--- run-unit.sh output on tests/harness-fixtures ---"
echo "${out}"
exit 1
