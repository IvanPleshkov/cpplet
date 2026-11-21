#!/usr/bin/env bash
#
# Self-test for the test runners' OWN verdict accounting (#293, #907).
#
# #293 was not a compiler bug: `tests/unit/template/` was not a runner-
# mapped kind, so a real behavioural regression test fell through to the
# "no .expected" branch, printed SKIP, and was counted as a PASS. The
# suite read 973/0 green while one of its tests asserted nothing.
#
# The holes were closed by #294 (missing golden FAILs; `.skip` is the
# only opt-out) and #458 (unmapped kind FAILs; skips are counted apart
# from passes) — but nothing PINNED them, so they could silently rot
# back. This script does: it points a runner at tests/harness-fixtures
# (a deliberately failing tree) and asserts the exact verdict for each
# case plus the summary counts.
#
# Since #907 there are TWO runners — the bash `run-unit.sh` and the linked
# `./cpplet-test` — and both are checked here, because the invariants
# belong to the test protocol, not to one implementation. The binary
# carries one extra invariant the bash runner cannot have: a test whose
# program never RAN must FAIL even when its golden matches (#901).
#
#   tests/run-harness-selftest.sh
#
# Since #2300 T7e stage 4 it also pins the per-target protocol of both
# runners (TARGET= / --target=, tests/lib/target.sh): the flag reaches the
# kinds that take a target and not `driver/`, a `<name>.<triple>.expected`
# override decides the test under that target and is counted, and a broken
# override (stale, an alias or the default triple, on a kind that takes no
# target) FAILs on every run.
#
# Exit 0 when every invariant holds, 1 otherwise. Not part of the unit
# suite: the fixtures live outside tests/unit/ precisely so run-unit.sh
# cannot discover them.
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
cd "${REPO_ROOT}"

FIXTURES=tests/harness-fixtures
failures=0

# ---------------------------------------------------------------------------
# Invariants shared by both runners
# ---------------------------------------------------------------------------
#
# `$1` is the runner's name, `$2` its output, `$3` the exit status, and
# `$4` the path prefix it prints test names with (bash reports relative to
# its UNIT_DIR, the binary reports the path it was given).
check_common_invariants() {
    local who="$1" out="$2" suite_exit="$3" prefix="$4"

    check() {
        local what="$1" pattern="$2"
        if grep -qF -- "${pattern}" <<< "${out}"; then
            echo "ok   [${who}] ${what}"
        else
            echo "FAIL [${who}] ${what}"
            echo "     expected to find: ${pattern}"
            failures=$((failures + 1))
        fi
    }

    # A tree_interp test that behaves passes — the control. Without it a
    # broken cpplet would make every other assertion below vacuously true.
    check "a correct behavioural test PASSes" \
          "PASS ${prefix}tree_interp/ok.in"

    # The exit code is really gated (absent `.exit` means 0, not "anything").
    check "a wrong exit code FAILs" \
          "FAIL ${prefix}tree_interp/wrong_exit.in"

    # #294: `.skip` is the only opt-out, and it says SKIP — not PASS.
    check "an explicitly parked test SKIPs" \
          "SKIP ${prefix}tree_interp/parked.in"

    # #294: a dump test with no golden asserts nothing, so it must not pass.
    check "a dump test with no golden FAILs" \
          "FAIL ${prefix}parser/no_golden.in"
    check "the missing-golden failure explains itself" \
          "no golden:"

    # #458 / the #293 shape itself: an unmapped parent directory is a harness
    # bug. This is the assertion that would have caught #293 on the day.
    check "an unmapped test kind FAILs" \
          "FAIL ${prefix}template/unmapped.in"
    check "the unmapped-kind failure names the kind" \
          "unknown test kind 'template'"

    # #2300 — the per-target overrides, as a DEFAULT run sees them: the
    # default golden decides, an override for another target is ignored,
    # and a broken override FAILs whatever the target.
    check "a default run grades against the default golden" \
          "PASS ${prefix}preprocessor/target_override.in"
    check "an override for another target does not touch a default run" \
          "PASS ${prefix}tree_interp/exit_override.in"
    check "a stale .expected override FAILs" \
          "FAIL ${prefix}preprocessor/stale_override.in"
    check "a stale .exit override FAILs" \
          "FAIL ${prefix}tree_interp/stale_exit_override.in"
    check "the stale-override failure explains itself" \
          "stale override"
    check "an override named by an alias FAILs" \
          "FAIL ${prefix}parser/alias_override.in"
    check "the alias failure names the canonical triple" \
          "is not a canonical target triple (it names i386-unknown-linux-gnu)"
    check "an override for the default target FAILs" \
          "FAIL ${prefix}parser/default_override.in"
    check "the default-target failure explains itself" \
          "names the default target"
    check "an override on a kind that takes no target FAILs" \
          "FAIL ${prefix}driver/override_on_driver.in"
    check "the no-target-kind failure explains itself" \
          "kind takes no target"
    check "a driver test runs its own invocation" \
          "PASS ${prefix}driver/no_target.in"
    if grep -qF -- "passed against a per-target override" <<< "${out}"; then
        echo "FAIL [${who}] a default run prints no per-target count"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] a default run prints no per-target count"
    fi

    # The accounting itself: the skip counted on its own line, NOT folded
    # into `passed`.
    check "skips are counted apart from passes" \
          "passed: 5, failed: 8, skipped: 1"

    # A suite with failures must exit non-zero, or CI reads it as green.
    if [[ ${suite_exit} -eq 0 ]]; then
        echo "FAIL [${who}] a suite with failures exits non-zero"
        echo "     ${who} exited 0 on a tree with 8 failing tests"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] a suite with failures exits non-zero"
    fi
}

# The same fixtures run FOR A TARGET (#2300). `$1` runner name, `$2` its
# output, `$3` its prefix, `$4` the exit status of an unknown-target run.
# The target is spelled as an ALIAS on purpose: the runner canonicalises it.
# Behavioural fixtures fail here (i386 `--execute` is still refused,
# src/driver/run.cpp `compilation_supports`), so no totals are pinned.
check_target_invariants() {
    local who="$1" out="$2" prefix="$3" bogus_exit="$4"

    tcheck() {
        local what="$1" pattern="$2"
        if grep -qF -- "${pattern}" <<< "${out}"; then
            echo "ok   [${who} target] ${what}"
        else
            echo "FAIL [${who} target] ${what}"
            echo "     expected to find: ${pattern}"
            failures=$((failures + 1))
        fi
    }
    tcheck "the target flag reaches a dump kind, whose override decides it" \
           "PASS ${prefix}preprocessor/target_override.in  [i386-unknown-linux-gnu override]"
    tcheck "a driver test does not get the target flag" \
           "PASS ${prefix}driver/no_target.in"
    tcheck "a stale override FAILs under its own target too" \
           "FAIL ${prefix}preprocessor/stale_override.in"
    tcheck "tests graded by an override are counted, under the canonical triple" \
           "target i386-unknown-linux-gnu: 1 passed against a per-target override"
    if [[ ${bogus_exit} -eq 2 ]]; then
        echo "ok   [${who} target] an unknown target stops the runner (exit 2)"
    else
        echo "FAIL [${who} target] an unknown target stops the runner (exit 2)"
        echo "     got exit ${bogus_exit}"
        failures=$((failures + 1))
    fi
}

# ---------------------------------------------------------------------------
# Runner 1: the bash suite runner
# ---------------------------------------------------------------------------
bash_out="$(UNIT_DIR=${FIXTURES} tests/run-unit.sh 2>&1)"
bash_exit=$?
check_common_invariants "bash" "${bash_out}" "${bash_exit}" ""

echo
bash_target_out="$(TARGET=i686-linux-gnu UNIT_DIR=${FIXTURES} tests/run-unit.sh 2>&1)"
TARGET=no-such-target UNIT_DIR=${FIXTURES} tests/run-unit.sh > /dev/null 2>&1
check_target_invariants "bash" "${bash_target_out}" "" "$?"

# ---------------------------------------------------------------------------
# Runner 2: the linked harness
# ---------------------------------------------------------------------------
if [[ ! -x ./cpplet-test ]]; then
    echo "FAIL [cpplet-test] binary not found; run \`make\` first"
    failures=$((failures + 1))
else
    echo
    bin_out="$(./cpplet-test --suite ${FIXTURES} 2>/dev/null)"
    bin_exit=$?
    check_common_invariants "cpplet-test" "${bin_out}" "${bin_exit}" "${FIXTURES}/"

    echo
    bin_target_out="$(./cpplet-test --target=i686-linux-gnu --suite ${FIXTURES} 2>/dev/null)"
    ./cpplet-test --target=no-such-target --suite ${FIXTURES} > /dev/null 2>&1
    check_target_invariants "cpplet-test" "${bin_target_out}" "${FIXTURES}/" "$?"

    # ---- the invariant only the linked harness can carry (#901) -----------
    #
    # A test whose program never executed must FAIL even though its golden
    # matches and its exit code is right — "exit 42, no output" is exactly
    # what a compiler that ran NOTHING would also produce.
    #
    # A healthy compiler cannot produce that observation, so the harness's
    # self-test hook forces it for this one fixture. The hook lives in the
    # harness and deliberately NOT in cpplet: a "do not execute the
    # program" switch inside the compiler would be the very failure this
    # mechanism exists to catch.
    echo
    dead_out="$(CPPLET_TEST_SIMULATE_DEAD_RUN=dead_run.in \
                    ./cpplet-test --suite ${FIXTURES} 2>/dev/null)"
    dead_exit=$?

    dcheck() {
        local what="$1" pattern="$2"
        if grep -qF -- "${pattern}" <<< "${dead_out}"; then
            echo "ok   [liveness] ${what}"
        else
            echo "FAIL [liveness] ${what}"
            echo "     expected to find: ${pattern}"
            failures=$((failures + 1))
        fi
    }

    # Control: without the hook this same fixture PASSes (asserted above as
    # part of the count 2/3/1), so a FAIL here is the rule firing and not a
    # broken fixture.
    dcheck "a test whose program never RAN FAILs despite a matching golden" \
           "FAIL ${FIXTURES}/tree_interp/dead_run.in"
    dcheck "the liveness failure explains itself" \
           "executed NOTHING"
    dcheck "the liveness failure is counted, not swallowed" \
           "passed: 4, failed: 9, skipped: 1"

    if [[ ${dead_exit} -eq 0 ]]; then
        echo "FAIL [liveness] a dead run makes the suite exit non-zero"
        failures=$((failures + 1))
    else
        echo "ok   [liveness] a dead run makes the suite exit non-zero"
    fi
fi

echo
if [[ ${failures} -eq 0 ]]; then
    echo "harness self-test: all invariants hold"
    exit 0
fi
echo "harness self-test: ${failures} invariant(s) broken"
echo
echo "--- run-unit.sh output on ${FIXTURES} ---"
echo "${bash_out}"
echo "--- cpplet-test output on ${FIXTURES} ---"
echo "${bin_out:-<not run>}"
exit 1
