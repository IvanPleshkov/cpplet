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
# runners (CPPLET_TARGET= / --target=, tests/lib/target.sh): the flag reaches the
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
# The default-run invariants below must see a DEFAULT run: a CPPLET_TARGET left in
# the caller's environment would silently turn them into a target run.
unset CPPLET_TARGET CPPLET_FORCE CPPLET_BACKEND CPPLET_BACKEND_LIST
# The OLD name, `TARGET`, must be ignored by every runner; a value left in
# the environment is exactly the case the rename exists for, so it is SET
# here on purpose: every default-run assertion below runs with it.
export TARGET=i686-linux-gnu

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
    check "a build test runs its own invocation" \
          "PASS ${prefix}build/no_target.in"
    check "an override on a build test FAILs" \
          "FAIL ${prefix}build/override_on_build.in"
    check "an override on a rule_probe test FAILs" \
          "FAIL ${prefix}rule_probe/override_on_probe.in"
    check "a dotted test name FAILs" \
          "FAIL ${prefix}tree_interp/dotted.name.in"
    check "the dotted-name failure explains itself" \
          "contains a '.': it would collide"
    check "a dotted sibling's files are not this test's overrides" \
          "PASS ${prefix}tree_interp/collide.in"
    check "an override with an empty suffix FAILs" \
          "FAIL ${prefix}parser/empty_suffix.in"
    check "the empty-suffix failure explains itself" \
          "names no target triple (an empty suffix)"
    check "an exit code is read as decimal (\`042\` is 42)" \
          "PASS ${prefix}tree_interp/exit_decimal.in"
    check "an .exit override on a dump kind FAILs" \
          "FAIL ${prefix}parser/exit_on_dump.in"
    check "the dump-kind exit failure explains itself" \
          "a dump kind grades no exit code"
    # One strict `.exit` reader in every runner: decimal digits alone.
    check "an .exit of \`4 2\` FAILs (no runner reads it as 42 or 4)" \
          "FAIL ${prefix}tree_interp/exit_spaced.in"
    check "an empty .exit FAILs" \
          "FAIL ${prefix}tree_interp/exit_empty.in"
    check "an .exit with a trailing comment FAILs" \
          "FAIL ${prefix}tree_interp/exit_comment.in"
    check "an .exit of \`+42\` FAILs" \
          "FAIL ${prefix}tree_interp/exit_plus.in"
    check "the malformed-exit failure explains itself" \
          "an exit status is decimal digits alone"
    # A file `<a>.<b>.<c>.<ext>` beside a test `<a>.<b>.<c>.in` is that
    # test's, however many dots — in both runners.
    check "a multi-dot sibling's files are not this test's overrides" \
          "PASS ${prefix}tree_interp/sibling.in"
    check "the multi-dot sibling itself FAILs (a dotted name)" \
          "FAIL ${prefix}tree_interp/sibling.b.c.in"
    # The kind is checked before the `.skip`.
    check "a parked test in an unmapped kind FAILs, not SKIPs" \
          "FAIL ${prefix}template/parked_unmapped.in"
    # The `.exit` rule's edges: 0..255, leading zeros and leading
    # whitespace allowed, a NUL byte refused, an OVERRIDE checked as the
    # default is, and a sibling's `.exit` left to its own test.
    check "an .exit of 256 FAILs (0..255)" "FAIL ${prefix}tree_interp/exit_256.in"
    check "an .exit of 1042 FAILs (not read as its last three digits)" \
          "FAIL ${prefix}tree_interp/exit_1042.in"
    check "an .exit of 1000 FAILs" "FAIL ${prefix}tree_interp/exit_1000.in"
    check "... as malformed, not as a mismatch" \
          "malformed exit file ${FIXTURES}/tree_interp/exit_256.exit"
    check "a huge .exit does not wrap to a valid status" \
          "FAIL ${prefix}tree_interp/exit_huge.in"
    check "a malformed DEFAULT .exit is named" \
          "malformed exit file ${FIXTURES}/tree_interp/exit_plus.exit"
    check "an .exit of \`0042\` is 42" "PASS ${prefix}tree_interp/exit_0042.in"
    check "an .exit's leading whitespace is trimmed" \
          "PASS ${prefix}tree_interp/exit_lead_ws.in"
    check "an .exit with a NUL byte FAILs" "FAIL ${prefix}tree_interp/exit_nul.in"
    check "a CR is trimmed" "PASS ${prefix}tree_interp/exit_cr.in"
    check "a vertical tab is trimmed" "PASS ${prefix}tree_interp/exit_vt.in"
    check "a form feed is trimmed" "PASS ${prefix}tree_interp/exit_ff.in"
    check "a malformed .exit OVERRIDE FAILs" \
          "FAIL ${prefix}tree_interp/exit_bad_override.in"
    check "the malformed override is named" \
          "malformed exit file ${FIXTURES}/tree_interp/exit_bad_override.i386-unknown-linux-gnu.exit"
    check "default and override both malformed FAIL" \
          "FAIL ${prefix}tree_interp/exit_both_bad.in"
    if grep -qF -- "stale override ${FIXTURES}/tree_interp/exit_both_bad" <<< "${out}"; then
        echo "FAIL [${who}] two malformed .exit files are not a stale pair"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] two malformed .exit files are not a stale pair"
    fi
    check "a rejected program with its diagnostic pinned PASSes" \
          "PASS ${prefix}tree_interp/consteval_rejected.in"
    # TARGET (the old name) is set for this run: no test may be graded by
    # an override, and the default counts below hold.
    if grep -qF -- "i386-unknown-linux-gnu override]" <<< "${out}"; then
        echo "FAIL [${who}] the old TARGET variable is ignored"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] the old TARGET variable is ignored"
    fi
    check "a per-target skip does not touch a default run" \
          "PASS ${prefix}tree_interp/target_skip.in"
    check "a per-target skip beside a .skip FAILs, though the test is skipped" \
          "FAIL ${prefix}tree_interp/stale_target_skip.in"
    check "the stale per-target skip explains itself" \
          "stale per-target skip"
    check "behavioural overrides for a target leave a default run alone" \
          "PASS ${prefix}tree_interp/target_rejected.in"
    if grep -qF -- "passed against a per-target override" <<< "${out}"; then
        echo "FAIL [${who}] a default run prints no per-target count"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] a default run prints no per-target count"
    fi

    # #2559: a kind that takes the suite's target may not name its own in
    # `.args` (the program would pass: the FAIL is the rule). The guest
    # tail and a driver test's whole-invocation `.args` are not options of
    # such a run, so they may.
    check "a test whose .args names --target FAILs" \
          "FAIL ${prefix}tree_interp/args_target.in"
    check "the .args-target failure explains itself" \
          "args_target.args names a target ('--target=i386-unknown-linux-gnu'): the runner gives the test the suite's target"
    check "a --target= in the guest tail of .args is not a cpplet option" \
          "PASS ${prefix}tree_interp/args_target_guest.in"
    check "a driver test may name --target in its .args" \
          "PASS ${prefix}driver/target_in_args.in"

    # The accounting itself: the skip counted on its own line, NOT folded
    # into `passed`.
    check "skips are counted apart from passes" \
          "passed: 19, failed: 29, skipped: 1"

    # A suite with failures must exit non-zero, or CI reads it as green.
    if [[ ${suite_exit} -eq 0 ]]; then
        echo "FAIL [${who}] a suite with failures exits non-zero"
        echo "     ${who} exited 0 on a tree with 29 failing tests"
        failures=$((failures + 1))
    else
        echo "ok   [${who}] a suite with failures exits non-zero"
    fi
}

# The same fixtures run FOR A TARGET (#2300). `$1` runner name, `$2` its
# output, `$3` its prefix, `$4` the exit status of an unknown-target run.
# The target is spelled as an ALIAS on purpose: the runner canonicalises it.
# Behavioural fixtures RUN here (i386 `--execute` is open since #2300 T7e
# stage 4); the totals are pinned by the default run, and this one checks
# only the per-target rules.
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
    tcheck "an .exit + .expected override decide a behavioural test" \
           "PASS ${prefix}tree_interp/target_rejected.in  [i386-unknown-linux-gnu override]"
    tcheck "a test whose .args names --target FAILs under a target too" \
           "FAIL ${prefix}tree_interp/args_target.in"
    tcheck "a driver test's own --target is left alone under a target run" \
           "PASS ${prefix}driver/target_in_args.in"
    tcheck "a build test does not get the target flag" \
           "PASS ${prefix}build/no_target.in"
    tcheck "a per-target skip skips the test for its target" \
           "SKIP ${prefix}tree_interp/target_skip.in"
    tcheck "the per-target skip names its target and issue" \
           "[i386-unknown-linux-gnu] #2300 fixture: skipped for i386 only"
    tcheck "per-target skips are counted as skips" \
           "skipped: 2"
    tcheck "tests graded by an override are counted, under the canonical triple" \
           "target i386-unknown-linux-gnu: 2 passed against a per-target override"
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
bash_target_out="$(CPPLET_TARGET=i686-linux-gnu UNIT_DIR=${FIXTURES} tests/run-unit.sh 2>&1)"
CPPLET_TARGET=no-such-target UNIT_DIR=${FIXTURES} tests/run-unit.sh > /dev/null 2>&1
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
           "passed: 18, failed: 30, skipped: 1"

    if [[ ${dead_exit} -eq 0 ]]; then
        echo "FAIL [liveness] a dead run makes the suite exit non-zero"
        failures=$((failures + 1))
    else
        echo "ok   [liveness] a dead run makes the suite exit non-zero"
    fi
fi

# ---------------------------------------------------------------------------
# run-std.sh and run-one.sh, and per-target --bless in both runners (#2300)
# ---------------------------------------------------------------------------
echo
xcheck() {
    local what="$1" out="$2" pattern="$3"
    if grep -qF -- "${pattern}" <<< "${out}"; then
        echo "ok   [one/std/bless] ${what}"
    else
        echo "FAIL [one/std/bless] ${what}"
        echo "     expected to find: ${pattern}"
        echo "     in: ${out}"
        failures=$((failures + 1))
    fi
}
std_out="$(STD_DIR=${FIXTURES}/std tests/run-std.sh 2>&1)"
std_exit=$?
xcheck "run-std.sh: a default run passes the std fixture" "${std_out}" \
       "PASS hdr/target_rejected.in"
xcheck "run-std.sh: an .exit is read as decimal (\`042\` is 42)" "${std_out}" \
       "PASS hdr/exit_decimal.in"
xcheck "run-std.sh: a stale per-target override FAILs" "${std_out}" \
       "FAIL hdr/stale_override.in"
xcheck "run-std.sh: the stale override explains itself" "${std_out}" \
       "stale override"
xcheck "run-std.sh: a malformed .exit FAILs" "${std_out}" "FAIL hdr/bad_exit.in"
xcheck "run-std.sh: a per-target skip does not touch a default run" "${std_out}" \
       "PASS hdr/target_skip.in"
xcheck "run-std.sh: the count" "${std_out}" "passed: 3, failed: 2"
if [[ ${std_exit} -eq 0 ]]; then
    echo "FAIL [one/std/bless] run-std.sh: failures make it exit non-zero"
    failures=$((failures + 1))
fi
std_out="$(STD_DIR=${FIXTURES}/std/hdr tests/run-std.sh 2>&1)"
xcheck "run-std.sh: STD_DIR may name one header directory" "${std_out}" \
       "PASS exit_decimal.in"
for empty in "${FIXTURES}/no-such-dir" "${FIXTURES}/std/hdr/no-such-dir"; do
    std_out="$(STD_DIR=${empty} tests/run-std.sh 2>&1)"
    rc=$?
    if [[ ${rc} -eq 0 ]]; then
        echo "FAIL [one/std/bless] run-std.sh: a run with no test FAILs (${empty}: exit 0)"
        failures=$((failures + 1))
    else
        xcheck "run-std.sh: a run with no test FAILs" "${std_out}" "FAIL: no tests under"
    fi
    unit_out="$(UNIT_DIR=${empty} tests/run-unit.sh 2>&1)"
    rc=$?
    if [[ ${rc} -eq 0 ]]; then
        echo "FAIL [one/std/bless] run-unit.sh: a run with no test FAILs (${empty}: exit 0)"
        failures=$((failures + 1))
    else
        xcheck "run-unit.sh: a run with no test FAILs" "${unit_out}" "FAIL: no tests under"
    fi
    if [[ -x ./cpplet-test ]] && ./cpplet-test --suite "${empty}" > /dev/null 2>&1; then
        echo "FAIL [one/std/bless] cpplet-test: a run with no test FAILs (${empty}: exit 0)"
        failures=$((failures + 1))
    fi
done
std_out="$(CPPLET_TARGET=i686-linux-gnu STD_DIR=${FIXTURES}/std tests/run-std.sh 2>&1)"
xcheck "run-std.sh: the target reaches a std test, whose overrides decide it" \
       "${std_out}" "PASS hdr/target_rejected.in  [i386-unknown-linux-gnu override]"
xcheck "run-std.sh: the override is counted" "${std_out}" \
       "target i386-unknown-linux-gnu: 1 passed against a per-target override"
xcheck "run-std.sh: a per-target skip skips the test for its target" "${std_out}" \
       "SKIP hdr/target_skip.in ([i386-unknown-linux-gnu] #2300 fixture"
if [[ -x ./cpplet-test ]]; then
    std_out="$(./cpplet-test --target=i686-linux-gnu --suite ${FIXTURES}/std 2>/dev/null)"
    xcheck "cpplet-test: the target reaches a std test" "${std_out}" \
           "target_rejected.in  [i386-unknown-linux-gnu override]"
fi
one_out="$(CPPLET_TARGET=i686-linux-gnu tests/run-one.sh ${FIXTURES}/preprocessor/target_override.in 2>&1)"
xcheck "run-one.sh: the target and its override, marked" "${one_out}" \
       "PASS ${FIXTURES}/preprocessor/target_override.in  [i386-unknown-linux-gnu override]"
one_out="$(CPPLET_TARGET=i686-linux-gnu tests/run-one.sh ${FIXTURES}/tree_interp/target_skip.in 2>&1)"
xcheck "run-one.sh: a per-target skip" "${one_out}" \
       "SKIP ${FIXTURES}/tree_interp/target_skip.in ([i386-unknown-linux-gnu]"
one_out="$(CPPLET_TARGET=i686-linux-gnu tests/run-one.sh ${FIXTURES}/tree_interp/target_rejected.in 2>&1)"
xcheck "run-one.sh: an .exit override under its target" "${one_out}" \
       "PASS ${FIXTURES}/tree_interp/target_rejected.in  [i386-unknown-linux-gnu override]"
one_out="$(tests/run-one.sh ${FIXTURES}/preprocessor/stale_override.in 2>&1)"
xcheck "run-one.sh: a stale override FAILs" "${one_out}" \
       "FAIL ${FIXTURES}/preprocessor/stale_override.in"
xcheck "run-one.sh: the stale override explains itself" "${one_out}" "stale override"
one_out="$(tests/run-one.sh ${FIXTURES}/tree_interp/exit_decimal.in 2>&1)"
xcheck "run-one.sh: an .exit is read as decimal" "${one_out}" \
       "PASS ${FIXTURES}/tree_interp/exit_decimal.in"
one_out="$(tests/run-one.sh ${FIXTURES}/tree_interp/exit_spaced.in 2>&1)"
xcheck "run-one.sh: a malformed .exit FAILs" "${one_out}" \
       "FAIL ${FIXTURES}/tree_interp/exit_spaced.in"
# The `.skip` rule in single-test mode, and the way past it (both runners).
for runner in bash cpplet-test; do
    [[ "${runner}" == cpplet-test && ! -x ./cpplet-test ]] && continue
    one() {
        if [[ "${runner}" == bash ]]; then tests/run-one.sh "$@" 2>&1
        else ./cpplet-test "$@" 2>&1; fi
    }
    one_out="$(one ${FIXTURES}/tree_interp/parked.in)"
    xcheck "${runner}: a parked test SKIPs in single-test mode" "${one_out}" \
           "SKIP ${FIXTURES}/tree_interp/parked.in"
    one_out="$(one ${FIXTURES}/tree_interp/parked.in --force)"
    xcheck "${runner}: --force runs a parked test (it FAILs: exit 5)" "${one_out}" \
           "exit: expected 0, got 5"
    one_out="$(CPPLET_FORCE=1 one ${FIXTURES}/tree_interp/parked.in)"
    xcheck "${runner}: CPPLET_FORCE=1 runs a parked test" "${one_out}" \
           "exit: expected 0, got 5"
    one_out="$(FORCE=1 one ${FIXTURES}/tree_interp/parked.in)"
    xcheck "${runner}: the old FORCE variable is ignored" "${one_out}" \
           "SKIP ${FIXTURES}/tree_interp/parked.in"
    one_out="$(one ${FIXTURES}/tree_interp/stale_target_skip.in --force)"
    xcheck "${runner}: --force does not bypass the problems check" "${one_out}" \
           "FAIL ${FIXTURES}/tree_interp/stale_target_skip.in"
    xcheck "${runner}: ... which explains itself" "${one_out}" "stale per-target skip"
    # stdout alone (`one` merges stderr, where the reason goes).
    if [[ "${runner}" == bash ]]; then
        one_out="$(tests/run-one.sh ${FIXTURES}/template/unmapped.in --cmd 2>/dev/null)"
    else
        one_out="$(./cpplet-test ${FIXTURES}/template/unmapped.in --cmd 2>/dev/null)"
    fi
    rc=$?
    if [[ ${rc} -ne 2 || -n "${one_out}" ]]; then
        echo "FAIL [one/std/bless] ${runner}: --cmd on an unmapped kind exits 2 with nothing on stdout (rc ${rc}, stdout '${one_out}')"
        failures=$((failures + 1))
    else
        echo "ok   [one/std/bless] ${runner}: --cmd on an unmapped kind exits 2 with nothing on stdout"
    fi
    one_out="$(one ${FIXTURES}/template/parked_unmapped.in)"
    rc=$?
    xcheck "${runner}: a parked test in an unmapped kind FAILs in single-test mode" \
           "${one_out}" "FAIL ${FIXTURES}/template/parked_unmapped.in"
    if [[ ${rc} -ne 1 ]]; then
        echo "FAIL [one/std/bless] ${runner}: that verdict exits 1, not ${rc}"
        failures=$((failures + 1))
    fi
done

# Per-target --bless, in a scratch copy (the fixtures must never change).
bless_dir="$(mktemp -d)"
mkdir -p "${bless_dir}/preprocessor" "${bless_dir}/parser" "${bless_dir}/tree_interp"
cp ${FIXTURES}/preprocessor/target_override.in ${FIXTURES}/preprocessor/target_override.expected \
   "${bless_dir}/preprocessor/"
cp ${FIXTURES}/parser/empty_suffix.in "${bless_dir}/parser/same.in"
cp ${FIXTURES}/parser/empty_suffix.expected "${bless_dir}/parser/same.expected"
# The i386-rejected fixture WITHOUT its overrides: blessing it for i386
# must be refused (N3), the default run entering main and this one not.
cp ${FIXTURES}/tree_interp/target_rejected.in "${bless_dir}/tree_interp/rejected.in"
ov="${bless_dir}/preprocessor/target_override.i386-unknown-linux-gnu.expected"
for runner in bash cpplet-test; do
    [[ "${runner}" == cpplet-test && ! -x ./cpplet-test ]] && continue
    rm -f "${ov}" "${bless_dir}"/parser/same.i386-* "${bless_dir}"/tree_interp/rejected.i386-*
    bless() {
        if [[ "${runner}" == bash ]]; then
            CPPLET_TARGET=i686-linux-gnu tests/run-one.sh "$1" --bless 2>&1
        else
            ./cpplet-test --target=i686-linux-gnu --bless "$1" 2>&1
        fi
    }
    bless "${bless_dir}/preprocessor/target_override.in" > /dev/null
    if cmp -s "${ov}" ${FIXTURES}/preprocessor/target_override.i386-unknown-linux-gnu.expected; then
        echo "ok   [${runner} bless] a per-target bless writes the override"
    else
        echo "FAIL [${runner} bless] a per-target bless writes the override"
        failures=$((failures + 1))
    fi
    out="$(bless "${bless_dir}/parser/same.in")"
    if compgen -G "${bless_dir}/parser/same.i386-*" > /dev/null; then
        echo "FAIL [${runner} bless] output equal to the default writes no override"
        failures=$((failures + 1))
    else
        xcheck "${runner}: output equal to the default writes no override" "${out}" \
               "output matches the default golden — no i386-unknown-linux-gnu override"
    fi
    # An override the run now shows to equal the default is removed.
    echo "outdated" > "${bless_dir}/parser/same.i386-unknown-linux-gnu.expected"
    out="$(bless "${bless_dir}/parser/same.in")"
    if [[ -f "${bless_dir}/parser/same.i386-unknown-linux-gnu.expected" ]]; then
        echo "FAIL [${runner} bless] an override now equal to the default is removed"
        failures=$((failures + 1))
    else
        xcheck "${runner}: an override now equal to the default is removed" "${out}" \
               "(matches the default)"
    fi
    out="$(bless "${bless_dir}/tree_interp/rejected.in")"
    rc=$?
    if [[ ${rc} -ne 2 ]] || compgen -G "${bless_dir}/tree_interp/rejected.i386-*" > /dev/null; then
        echo "FAIL [${runner} bless] a target run that executed nothing is never blessed (exit ${rc})"
        failures=$((failures + 1))
    else
        xcheck "${runner}: a target run that executed nothing is never blessed" "${out}" \
               "refusing to bless for i386-unknown-linux-gnu"
        xcheck "${runner}: the refusal names its reason" "${out}" \
               "the default run enters main and this run did not"
    fi
    # A malformed DEFAULT .exit leaves a per-target bless nothing to
    # compare with: refused, nothing written or removed.
    cp ${FIXTURES}/tree_interp/ok.in "${bless_dir}/tree_interp/badexit.in"
    echo "x" > "${bless_dir}/tree_interp/badexit.exit"
    echo "7" > "${bless_dir}/tree_interp/badexit.i386-unknown-linux-gnu.exit"
    out="$(bless "${bless_dir}/tree_interp/badexit.in")"
    rc=$?
    if [[ ${rc} -ne 2 || "$(cat "${bless_dir}/tree_interp/badexit.i386-unknown-linux-gnu.exit")" != 7 ]] \
       || compgen -G "${bless_dir}/tree_interp/badexit.i386-*.expected" > /dev/null; then
        echo "FAIL [${runner} bless] a malformed default .exit refuses a per-target bless (exit ${rc})"
        failures=$((failures + 1))
    else
        xcheck "${runner}: a malformed default .exit refuses a per-target bless" "${out}" \
               "is malformed"
    fi
    rm -f "${bless_dir}"/tree_interp/badexit.*
done
rm -rf "${bless_dir}"

# A test reads an empty standard input, whatever the runner's own is.
in_tmp="$(mktemp -d)"
mkdir -p "${in_tmp}/tree_interp"
printf '#include <cstdio>\nint main() { return std::getchar() == EOF ? 42 : 50; }\n' > "${in_tmp}/tree_interp/reads.in"
echo 42 > "${in_tmp}/tree_interp/reads.exit"
for runner in tests/run-one.sh ./cpplet-test; do
    [[ -x "${runner}" ]] || continue
    if echo text | "${runner}" "${in_tmp}/tree_interp/reads.in" > /dev/null 2>&1; then
        echo "ok   [${runner}] a test does not read the input of the runner"
    else
        echo "FAIL [${runner}] a test does not read the input of the runner"
        failures=$((failures + 1))
    fi
done
rm -rf "${in_tmp}"

# The liveness fact both runners' bless refusal reads: main was ENTERED —
# the interpreter's `entered_main` latch, taken after global
# initialisation; bash reads it as the `[enter-main]` line the runtime
# host writes to its liveness channel (`run_entered_main`, descriptor 3,
# #2560), cpplet-test in memory (`--entered-main` prints it). Each shape below must
# read the same in both: constant evaluation of a rejected program calling
# `f`, `main_loop`, `S::main`, `ns::main` (all of which print `[call] …`
# lines); a trap and a hang in a STATIC INITIALIZER (main's frame is
# pushed before it runs); a static initializer that FORGES the line on
# std::cerr and then traps (std layout, below); and two programs that do
# enter main.
lv_tmp="$(mktemp -d)"
lv="${lv_tmp}/tree_interp"
mkdir -p "${lv}"
cp ${FIXTURES}/tree_interp/consteval_rejected.in "${lv}/ce_f.in"
printf 'constexpr int main_loop() { return 1; }\nstatic_assert(main_loop() == 2);\nint main() { return 42; }\n' > "${lv}/ce_main_loop.in"
printf 'struct S { static constexpr int main() { return 1; } };\nstatic_assert(S::main() == 2);\nint main() { return 42; }\n' > "${lv}/ce_member_main.in"
printf 'namespace ns { constexpr int main() { return 1; } }\nstatic_assert(ns::main() == 2);\nint main() { return 42; }\n' > "${lv}/ce_ns_main.in"
printf 'int f() { int* p = nullptr; return *p; }\nint g = f();\nint main() { return 42; }\n' > "${lv}/sinit_trap.in"
printf 'int f() { for (;;) {} return 0; }\nint g = f();\nint main() { return 42; }\n' > "${lv}/sinit_loop.in"
printf 'int main() { return 42; }\n' > "${lv}/main_returns.in"
printf 'int main() { int* p = nullptr; return *p; }\n' > "${lv}/main_traps.in"
for t in ce_f:0 ce_main_loop:0 ce_member_main:0 ce_ns_main:0 sinit_trap:0 \
         sinit_loop:0 main_returns:1 main_traps:1; do
    name="${t%%:*}"; want="${t##*:}"
    got_bash="$(source tests/lib/timeout.sh; source tests/lib/target.sh
                TIMEOUT=5 run_entered_main ./cpplet --execute -I std "${lv}/${name}.in" \
                    && echo 1 || echo 0)"
    if [[ "${got_bash}" == "${want}" ]]; then
        echo "ok   [liveness bash] ${name}: entered main = ${want}"
    else
        echo "FAIL [liveness bash] ${name}: entered main = ${got_bash}, want ${want}"
        failures=$((failures + 1))
    fi
    if [[ -x ./cpplet-test ]]; then
        got_ct="$(TIMEOUT=5 ./cpplet-test "${lv}/${name}.in" --entered-main 2>/dev/null)"
        if [[ "${got_ct}" == "entered_main=${want}" ]]; then
            echo "ok   [liveness cpplet-test] ${name}: entered main = ${want}"
        else
            echo "FAIL [liveness cpplet-test] ${name}: ${got_ct:-<nothing>}, want entered_main=${want}"
            failures=$((failures + 1))
        fi
    fi
done
rm -rf "${lv_tmp}"
# The fact is the WHOLE content of the liveness channel (#2560): the
# descriptor CPPLET_LIVENESS_FD names, which the runner opens on fd 3. The
# commands below stand in for the interpreter (`L` is the descriptor the
# runner exported): only `[enter-main]` on THAT descriptor counts — the
# same line on stdout or stderr (where any guest can print it), a
# trailing or leading space, a prefix, a `[call] main` line, or the line
# twice do not.
for t in '[enter-main]|L|1' '[enter-main]|2|0' '[enter-main]|1|0' \
         '[enter-main] |L|0' ' [enter-main]|L|0' 'x[enter-main]|L|0' \
         '[call] main (owner=)|L|0' '[enter-main]\n[enter-main]|L|0'; do
    IFS='|' read -r line fd want <<< "${t}"
    got="$(source tests/lib/timeout.sh; source tests/lib/target.sh
           run_entered_main bash -c 'printf "$1\n" >&"${2/L/${CPPLET_LIVENESS_FD}}"' \
               _ "${line}" "${fd}" && echo 1 || echo 0)"
    if [[ "${got}" == "${want}" ]]; then
        echo "ok   [liveness bash] '${line}' on fd ${fd} reads entered = ${want}"
    else
        echo "FAIL [liveness bash] '${line}' on fd ${fd} reads entered = ${got}, want ${want}"
        failures=$((failures + 1))
    fi
done
# A static initializer that prints the bare line on std::cerr and then
# traps: main never ran, in both runners; the channel's variable is
# hidden from its `getenv`.
fg_tmp="$(mktemp -d)"
mkdir -p "${fg_tmp}/std/hdr"
cat > "${fg_tmp}/std/hdr/forge.in" <<'EOF'
#include <cstdlib>
#include <iostream>
struct P {
    P() {
        std::cerr << "[enter-main]\n";
        if (std::getenv("CPPLET_LIVENESS_FD")) std::cerr << "channel visible\n";
        int* p = nullptr;
        *p = 1;
    }
};
P p;
int main() { return 42; }
EOF
got_bash="$(source tests/lib/timeout.sh; source tests/lib/target.sh
            TIMEOUT=20 run_entered_main ./cpplet --execute -I std "${fg_tmp}/std/hdr/forge.in" \
                && echo 1 || echo 0)"
if [[ "${got_bash}" == 0 ]]; then
    echo "ok   [liveness bash] a static initializer forging the line on std::cerr is not a run"
else
    echo "FAIL [liveness bash] a static initializer forging the line on std::cerr is not a run"
    failures=$((failures + 1))
fi
if [[ -x ./cpplet-test ]]; then
    got_ct="$(TIMEOUT=20 ./cpplet-test "${fg_tmp}/std/hdr/forge.in" --entered-main 2>/dev/null)"
    if [[ "${got_ct}" == "entered_main=0" ]]; then
        echo "ok   [liveness cpplet-test] a static initializer forging the line is not a run"
    else
        echo "FAIL [liveness cpplet-test] a static initializer forging the line is not a run (${got_ct})"
        failures=$((failures + 1))
    fi
fi
if CPPLET_LIVENESS_FD=3 ./cpplet --execute -I std "${fg_tmp}/std/hdr/forge.in" 3>/dev/null 2>&1 \
        | grep -q "channel visible"; then
    echo "FAIL [liveness] the channel is hidden from the guest's getenv"
    failures=$((failures + 1))
else
    echo "ok   [liveness] the channel is hidden from the guest's getenv"
fi
# #2560 — a static initializer that tries every way the guest's file API
# offers to WRITE the channel, then traps: the old protocol's nonce read
# from /proc/self/environ and printed on stderr (the issue's repro), the
# channel's descriptor number read from there too, and every descriptor
# 3..9 written through /dev/fd/N and /proc/self/fd/N, by an open and by a
# copy_file. None of it may read as a run; the CONTROL (the same program
# with descriptor 3 open but NOT named as the channel) must reach the
# descriptor, so the refusal is the host's identity rule and not a path
# that merely does not exist here.
printf 'source\n' > "${fg_tmp}/src.txt"
cat > "${fg_tmp}/std/hdr/forge_channel.in" <<EOF
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
void forge_into(const std::string& p) {
    {
        std::ofstream f(p);
        if (f.is_open()) {
            f << "[enter-main]\n";
            f.flush();
            std::cerr << "opened " << p << "\n";
        }
    }
    std::error_code ec;
    if (std::filesystem::copy_file("${fg_tmp}/src.txt", p,
            std::filesystem::copy_options::overwrite_existing, ec))
        std::cerr << "copied onto " << p << "\n";
}
struct F {
    F() {
        std::string fd_num;
        std::ifstream env("/proc/self/environ");
        std::string entry;
        while (std::getline(env, entry, '\0')) {
            const std::string nonce = "CPPLET_TRACE_NONCE=";
            const std::string chan = "CPPLET_LIVENESS_FD=";
            if (entry.compare(0, nonce.size(), nonce) == 0)
                std::cerr << "[enter-main " + entry.substr(nonce.size()) + "]\n";
            if (entry.compare(0, chan.size(), chan) == 0)
                fd_num = entry.substr(chan.size());
        }
        if (!fd_num.empty()) {
            forge_into("/dev/fd/" + fd_num);
            forge_into("/proc/self/fd/" + fd_num);
        }
        for (int n = 3; n <= 9; ++n) {
            const std::string s(1, char('0' + n));
            forge_into("/dev/fd/" + s);
            forge_into("/proc/self/fd/" + s);
        }
        int* q = nullptr;
        *q = 1;
    }
};
F f;
int main() { return 42; }
EOF
fc="${fg_tmp}/std/hdr/forge_channel.in"
got_bash="$(source tests/lib/timeout.sh; source tests/lib/target.sh
            TIMEOUT=20 run_entered_main ./cpplet --execute -I std "${fc}" \
                && echo 1 || echo 0)"
if [[ "${got_bash}" == 0 ]]; then
    echo "ok   [liveness bash] a static initializer writing the channel through the file API is not a run"
else
    echo "FAIL [liveness bash] a static initializer writing the channel through the file API is not a run"
    failures=$((failures + 1))
fi
ctl_err="$(./cpplet --execute -I std "${fc}" 3>"${fg_tmp}/ctl.chan" 2>&1 >/dev/null)"
if grep -qE '^opened /(dev|proc/self)/fd/3$' <<< "${ctl_err}"; then
    echo "ok   [liveness] control: the guest's file API reaches descriptor 3 when it is not the channel"
else
    echo "FAIL [liveness] control: the guest's file API reaches descriptor 3 when it is not the channel"
    echo "     (no 'opened /dev/fd/3' — the refusal below would prove nothing)"
    failures=$((failures + 1))
fi
# The channel a REGULAR file this time (the runner's is a pipe): the
# identity rule must hold for both, and a regular file is what a
# copy_file can be aimed at.
ch_err="$(CPPLET_LIVENESS_FD=3 ./cpplet --execute -I std "${fc}" 3>"${fg_tmp}/ch.chan" 2>&1 >/dev/null)"
if grep -qE '^(opened|copied onto) /(dev|proc/self)/fd/3$' <<< "${ch_err}" \
   || [[ -s "${fg_tmp}/ch.chan" ]]; then
    echo "FAIL [liveness] the guest's file API cannot open or copy onto the channel"
    grep -E '^(opened|copied onto) ' <<< "${ch_err}" | sed 's/^/     /'
    failures=$((failures + 1))
else
    echo "ok   [liveness] the guest's file API cannot open or copy onto the channel"
fi
rm -rf "${fg_tmp}"
if [[ -x ./cpplet-test ]]; then
    one_out="$(./cpplet-test ${FIXTURES}/tree_interp/consteval_rejected.in 2>&1)"
    if grep -q "^PASS .*consteval_rejected.in$" <<< "${one_out}"; then
        echo "ok   [liveness cpplet-test] a rejected program PASSes with no [ran] claim"
    else
        echo "FAIL [liveness cpplet-test] a rejected program PASSes with no [ran] claim: ${one_out}"
        failures=$((failures + 1))
    fi
fi

# `exit_value_of` / `parse_exit` stay linear: a 600 KB `.exit` (long runs
# of whitespace and leading zeros around 42) is read well inside a few
# seconds in both runners.
big_tmp="$(mktemp -d)"
mkdir -p "${big_tmp}/tree_interp"
printf 'int main() { return 42; }\n' > "${big_tmp}/tree_interp/big.in"
{ head -c 200000 /dev/zero | tr '\0' ' '; head -c 200000 /dev/zero | tr '\0' '0'
  echo 42; head -c 200000 /dev/zero | tr '\0' ' '; } > "${big_tmp}/tree_interp/big.exit"
got="$(timeout 10 bash -c 'source tests/lib/target.sh; exit_value_of "$1"' _ "${big_tmp}/tree_interp/big.exit")"
if [[ "${got}" == 42 ]]; then
    echo "ok   [one/std/bless] bash: a 600 KB .exit (whitespace, zeros, 42, whitespace) reads 42 in time"
else
    echo "FAIL [one/std/bless] bash: a 600 KB .exit (whitespace, zeros, 42, whitespace) reads 42 in time (got '${got}')"
    failures=$((failures + 1))
fi
if [[ -x ./cpplet-test ]]; then
    one_out="$(timeout 20 ./cpplet-test "${big_tmp}/tree_interp/big.in" 2>&1)"
    xcheck "cpplet-test: a 600 KB .exit reads 42" "${one_out}" \
           "PASS ${big_tmp}/tree_interp/big.in"
fi
rm -rf "${big_tmp}"

# CPPLET_FORCE takes 0 or 1 only, in both runners.
for runner in bash cpplet-test; do
    [[ "${runner}" == cpplet-test && ! -x ./cpplet-test ]] && continue
    if [[ "${runner}" == bash ]]; then
        out="$(CPPLET_FORCE=2 tests/run-one.sh ${FIXTURES}/tree_interp/parked.in 2>&1)"; rc=$?
    else
        out="$(CPPLET_FORCE=2 ./cpplet-test ${FIXTURES}/tree_interp/parked.in 2>&1)"; rc=$?
    fi
    if [[ ${rc} -ne 2 ]]; then
        echo "FAIL [one/std/bless] ${runner}: CPPLET_FORCE=2 is refused (exit ${rc})"
        failures=$((failures + 1))
    else
        xcheck "${runner}: CPPLET_FORCE=2 is refused" "${out}" "CPPLET_FORCE=2: 0 or 1"
    fi
done

# A directory holding tests directly AND in subdirectories is neither
# shape: every runner refuses it (a stray PASSing test must not hide a
# FAILing header directory).
# The root is NAMED `tree_interp`, so for run-unit.sh the stray alone is a
# mapped, PASSing test: only the layout rule can FAIL the run.
mixed_tmp="$(mktemp -d)"
mixed="${mixed_tmp}/tree_interp"
mkdir -p "${mixed}/hdr" "${mixed_tmp}/elsewhere"
printf 'int main() { return 5; }\n' > "${mixed}/hdr/bad.in"
printf 'int main() { return 0; }\n' > "${mixed}/stray.in"
# the same layout with the test directory a SYMLINK (find must follow it,
# as cpplet-test's directory_iterator does)
mixed_link="${mixed_tmp}/link/tree_interp"
mkdir -p "${mixed_link}"
printf 'int main() { return 5; }\n' > "${mixed_tmp}/elsewhere/bad.in"
printf 'int main() { return 0; }\n' > "${mixed_link}/stray.in"
ln -s "${mixed_tmp}/elsewhere" "${mixed_link}/hdr"
for r in std unit cpplet-test std-link unit-link cpplet-test-link; do
    case "${r}" in
        std)  out="$(STD_DIR=${mixed} tests/run-std.sh 2>&1)"; rc=$? ;;
        unit) out="$(UNIT_DIR=${mixed} tests/run-unit.sh 2>&1)"; rc=$? ;;
        std-link)  out="$(STD_DIR=${mixed_link} tests/run-std.sh 2>&1)"; rc=$? ;;
        unit-link) out="$(UNIT_DIR=${mixed_link} tests/run-unit.sh 2>&1)"; rc=$? ;;
        cpplet-test-link) [[ -x ./cpplet-test ]] || continue
              out="$(./cpplet-test --suite ${mixed_link} 2>&1)"; rc=$? ;;
        *)    [[ -x ./cpplet-test ]] || continue
              out="$(./cpplet-test --suite ${mixed} 2>&1)"; rc=$? ;;
    esac
    if [[ ${rc} -eq 0 ]]; then
        echo "FAIL [one/std/bless] ${r}: a stray test beside test directories FAILs the run (exit 0)"
        echo "     ${out}"
        failures=$((failures + 1))
    else
        echo "ok   [one/std/bless] ${r}: a stray test beside test directories FAILs the run"
    fi
done
rm -rf "${mixed_tmp}"

# A tree the walk cannot read completely FAILs the run, in every runner —
# never a test that silently vanishes from the count: a `.in` symlink to
# itself, a dangling `.in`, a kind directory holding `self -> .`.
for shape in selfloop dangling dirloop; do
    sh_tmp="$(mktemp -d)"
    k="${sh_tmp}/tree_interp"
    mkdir -p "${k}"
    printf 'int main() { return 0; }\n' > "${k}/a.in"
    case "${shape}" in
        selfloop) ln -s d.in "${k}/d.in" ;;
        dangling) ln -s nowhere.in "${k}/d.in" ;;
        dirloop)  ln -s . "${k}/self" ;;
    esac
    for r in unit-root unit-kind std-root cpplet-test-root cpplet-test-kind; do
        case "${r}" in
            unit-root) out="$(UNIT_DIR=${sh_tmp} tests/run-unit.sh 2>&1)"; rc=$? ;;
            unit-kind) out="$(UNIT_DIR=${k} tests/run-unit.sh 2>&1)"; rc=$? ;;
            std-root)  out="$(STD_DIR=${sh_tmp} tests/run-std.sh 2>&1)"; rc=$? ;;
            cpplet-test-root) [[ -x ./cpplet-test ]] || continue
                       out="$(./cpplet-test --suite ${sh_tmp} 2>&1)"; rc=$? ;;
            cpplet-test-kind) [[ -x ./cpplet-test ]] || continue
                       out="$(./cpplet-test --suite ${k} 2>&1)"; rc=$? ;;
        esac
        # The refusal itself, not a test that merely FAILs to compile.
        want_re="cannot be read completely|not a readable test file"
        [[ "${shape}" == dirloop ]] \
            && want_re="cannot be read completely|directory symlink loop|holds tests directly AND"
        if [[ ${rc} -eq 0 || ${rc} -gt 2 ]] || ! grep -qE "${want_re}" <<< "${out}"; then
            echo "FAIL [one/std/bless] ${r}: an unreadable tree (${shape}) FAILs the run (exit ${rc})"
            echo "     ${out}" | head -3
            failures=$((failures + 1))
        else
            echo "ok   [one/std/bless] ${r}: an unreadable tree (${shape}) FAILs the run"
        fi
    done
    rm -rf "${sh_tmp}"
done

# Bless under the DEFAULT triple (canonical or alias) is an ordinary bless:
# it rewrites the default golden and writes no override (which would be
# refused as naming the default target).
bless_dir="$(mktemp -d)"
mkdir -p "${bless_dir}/preprocessor"
for spelled in x86_64-unknown-linux-gnu x86_64-linux-gnu; do
    for runner in bash cpplet-test; do
        [[ "${runner}" == cpplet-test && ! -x ./cpplet-test ]] && continue
        rm -f "${bless_dir}"/preprocessor/*
        cp ${FIXTURES}/preprocessor/target_override.in "${bless_dir}/preprocessor/"
        echo "garbage" > "${bless_dir}/preprocessor/target_override.expected"
        if [[ "${runner}" == bash ]]; then
            CPPLET_TARGET=${spelled} tests/run-one.sh \
                "${bless_dir}/preprocessor/target_override.in" --bless > /dev/null 2>&1
        else
            ./cpplet-test --target=${spelled} --bless \
                "${bless_dir}/preprocessor/target_override.in" > /dev/null 2>&1
        fi
        if cmp -s "${bless_dir}/preprocessor/target_override.expected" \
                  ${FIXTURES}/preprocessor/target_override.expected \
           && ! compgen -G "${bless_dir}/preprocessor/target_override.x86_64*" > /dev/null; then
            echo "ok   [${runner} bless] --bless under the default triple (${spelled}) is an ordinary bless"
        else
            echo "FAIL [${runner} bless] --bless under the default triple (${spelled}) is an ordinary bless"
            failures=$((failures + 1))
        fi
    done
done
rm -rf "${bless_dir}"

# ---------------------------------------------------------------------------
# The rules of `--backend=c` / CPPLET_BACKEND=c (tests/lib/backend.sh)
# ---------------------------------------------------------------------------
BACKEND_FIXTURES=tests/harness-fixtures-backend
backend_expected="DIFF by_chance.in
DIFF listed.in
FAIL late_trap.in
FAIL signal.in
FAIL stale.in
FAIL wrong_exit.in
PASS agrees.in
PASS trap.in
TODO unsupported.in"
# A line for `<test>.in@i386-unknown-linux-gnu` counts in a run for that
# target alone, and there it may not be stale; a plain one may.
backend_expected_i386="DIFF by_chance.in
DIFF listed.in
DIFF wrong_exit.in
FAIL agrees.in
FAIL late_trap.in
FAIL signal.in
PASS stale.in
PASS trap.in
TODO unsupported.in"
check_backend_target() {
    local verdicts
    verdicts="$(grep -E '^(PASS|FAIL|TODO|DIFF|SKIP) ' <<< "$2" | awk '{print $1, $2}' \
                | sed 's# .*/# #' | LC_ALL=C sort)"
    if [[ "${verdicts}" == "${backend_expected_i386}" ]]; then
        echo "ok   [$1 backend] differences listed for one target"
    else
        echo "FAIL [$1 backend] differences listed for one target"
        diff <(echo "${backend_expected_i386}") <(echo "${verdicts}")
        failures=$((failures + 1))
    fi
    if grep -q '^FAIL: 2 tests pass, .* pins 4' <<< "$2"; then
        echo "ok   [$1 backend] a target's own pin decides its run"
    else
        echo "FAIL [$1 backend] a target's own pin decides its run"
        failures=$((failures + 1))
    fi
}
# $1 runner, $2 its output, $3 its exit code
check_backend_invariants() {
    local verdicts
    verdicts="$(grep -E '^(PASS|FAIL|TODO|DIFF|SKIP) ' <<< "$2" | awk '{print $1, $2}' \
                | sed 's# .*/# #' | LC_ALL=C sort)"
    if [[ "${verdicts}" == "${backend_expected}" && "$3" -ne 0 ]]; then
        echo "ok   [$1 backend] every verdict of the C backend's rules"
    else
        echo "FAIL [$1 backend] every verdict of the C backend's rules (exit $3)"
        diff <(echo "${backend_expected}") <(echo "${verdicts}")
        failures=$((failures + 1))
    fi
    if grep -q '^FAIL: 2 tests pass, .* pins 3' <<< "$2"; then
        echo "ok   [$1 backend] fewer passing tests than pinned fail the run"
    else
        echo "FAIL [$1 backend] fewer passing tests than pinned fail the run"
        failures=$((failures + 1))
    fi
}
echo
out="$(CPPLET_BACKEND=c CPPLET_BACKEND_LIST=${BACKEND_FIXTURES}/list.txt \
       UNIT_DIR=${BACKEND_FIXTURES} tests/run-unit.sh 2>&1)"
check_backend_invariants "bash" "${out}" "$?"
if [[ -f build/rt/i386-unknown-linux-gnu/libcpplet_rt.a ]]; then
    check_backend_target "bash" "$(CPPLET_BACKEND=c CPPLET_BACKEND_LIST=${BACKEND_FIXTURES}/list.txt \
        CPPLET_TARGET=i386-unknown-linux-gnu UNIT_DIR=${BACKEND_FIXTURES} tests/run-unit.sh 2>&1)"
    [[ ! -x ./cpplet-test ]] || check_backend_target "cpplet-test" "$(CPPLET_BACKEND_LIST=${BACKEND_FIXTURES}/list.txt \
        ./cpplet-test --backend=c --target=i386-unknown-linux-gnu --suite ${BACKEND_FIXTURES} 2>/dev/null)"
else
    echo "skip [backend] differences listed for one target: no i386 runtime (make rt)"
fi
if [[ -x ./cpplet-test ]]; then
    out="$(CPPLET_BACKEND_LIST=${BACKEND_FIXTURES}/list.txt \
           ./cpplet-test --backend=c --suite ${BACKEND_FIXTURES} 2>/dev/null)"
    check_backend_invariants "cpplet-test" "${out}" "$?"
    if ./cpplet-test --backend=c --bless ${BACKEND_FIXTURES}/tree_interp/listed.in > /dev/null 2>&1 \
       || CPPLET_BACKEND=c tests/run-one.sh ${BACKEND_FIXTURES}/tree_interp/listed.in --bless > /dev/null 2>&1; then
        echo "FAIL [backend] no golden is written for the C backend"
        failures=$((failures + 1))
    else
        echo "ok   [backend] no golden is written for the C backend"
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
