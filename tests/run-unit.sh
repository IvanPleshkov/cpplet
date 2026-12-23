#!/usr/bin/env bash
#
# Runs golden-based unit tests against cpplet. Each test is a pair:
#   <name>.in       — C++ source
#   <name>.expected — golden output (required for dump-based test kinds;
#                     optional for `tree_interp`)
#
# The test's parent directory selects the cpplet invocation, e.g.
# `tests/unit/pp_lexer/` runs `cpplet --dump-pp-tokens <input>`.
#
# `rule_probe/` is the one kind whose binary is not cpplet: it runs the
# per-rule parser probe (#322, tools/rule-probe.cpp), which takes its
# rule selection from the test's `.args` and prints the rule-firing
# trace plus the resulting AST. Golden protocol is the dump one.
#
# `tree_interp/`, `multi_input/`, `program/` and `build/` observe
# BEHAVIOUR rather than a deterministic dump (`multi_input/` and
# `program/` supply their extra input paths — and, for `program/`, the
# `--program` flag itself — via `.args`, repo-root-relative — the
# runner always executes from the repo root; `build/` carries its WHOLE
# invocation in `.args` — `build` + a fixture project dir under the
# kind directory — and its `.in` is a placeholder the command never
# reads). All follow the same convention as the std-test runner:
#   <name>.expected — combined stdout + stderr; absent ≡ assert empty
#   <name>.exit     — expected exit code; absent ≡ 0
#
# A dump test whose golden is MISSING asserts nothing, so it FAILs
# rather than passing quietly (#294). The only way to not run a test is
# to say so out loud, the same way the std runner does it:
#   <name>.skip     — when present the test is NOT run; the first line
#                     is the reason (name the tracked issue) and the
#                     result is reported as SKIP, never as a pass.
#
# Parallelism: workers run via `xargs -P`. Override with
# `JOBS=N tests/run-unit.sh` (default: hw.ncpu / nproc).
#
# Timeout: 60s per test by default; override with TIMEOUT=N (seconds).
# A timed-out test FAILs and its process group is SIGKILLed, so one
# infinite loop can neither stall the suite nor leak an orphan (#465).
#
# Target: `CPPLET_TARGET=<triple>` runs every test for that target, with the
# `<name>.<triple>.expected` / `.exit` overrides — the protocol is in
# tests/lib/target.sh. Unset, nothing changes.
#
# Override with `CPPLET=/path/to/binary` to test another build of the compiler
# (tools/self-native.sh: cpplet compiled by cpplet).
#
# UNIT_DIR may also name ONE kind directory (`tests/unit/parser`), as
# `./cpplet-test --suite` accepts.
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${CPPLET:-${REPO_ROOT}/cpplet}"
# Per-rule parser probe (#322) — the binary the `rule_probe` kind runs.
PROBE="${REPO_ROOT}/rule-probe"
# Run cpplet from the repo root so paths in diagnostics stay relative
# (`tests/unit/.../foo.in` rather than the user's absolute home path).
cd "${REPO_ROOT}"
# The tree to scan. Overridable ONLY so `tests/run-harness-selftest.sh`
# can point the runner at a fixture tree and assert that a skipped /
# golden-less / unmapped-kind test is not counted as a pass (#293).
UNIT_DIR="${UNIT_DIR:-tests/unit}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
TIMEOUT="${TIMEOUT:-60}"
source "${REPO_ROOT}/tests/lib/timeout.sh"
source "${REPO_ROOT}/tests/lib/target.sh"
source "${REPO_ROOT}/tests/lib/backend.sh"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi
# `make` builds both binaries; a missing probe would otherwise turn every
# rule_probe test into an unexplained FAIL.
if [[ ! -x "${PROBE}" ]]; then
    echo "rule-probe binary not found at ${PROBE}; run \`make\` first." >&2
    exit 2
fi
target_init
backend_init

# Reads optional <name>.args (one token per line, # comments OK) into
# two global arrays, split at the first bare `--` line:
#   extra_args — cpplet options; go BEFORE the input path, as always
#   tail_args  — `--` and everything after it; goes AFTER the input path
# The split exists because `--` is cpplet's guest-argument separator
# (#843): everything past it is the executed program's argv, so it has
# to sit at the very end of the command line, after `--execute <input>`.
# A .args file with no `--` line fills `extra_args` alone and produces
# exactly the command it always did.
read_extra_args() {
    extra_args=()
    tail_args=()
    local args_file="${1%.in}.args"
    [[ -f "${args_file}" ]] || return 0
    local past_sep=0
    while IFS= read -r line; do
        [[ -z "${line}" || "${line}" == \#* ]] && continue
        if [[ ${past_sep} -eq 0 && "${line}" == "--" ]]; then past_sep=1; fi
        if [[ ${past_sep} -eq 1 ]]; then tail_args+=("${line}")
        else extra_args+=("${line}"); fi
    done < "${args_file}"
}

# The binary a dump kind runs. Everything is a cpplet dump except
# `rule_probe`, which drives the per-rule parser probe (#322) — its
# rule selection (`--rule=…`, `--no-skeleton`, …) comes from the test's
# `.args` file, so the kind needs no flag of its own, just its own
# binary.
binary_for() {
    case "$1" in
        rule_probe) echo "${PROBE}" ;;
        *)          echo "${CPPLET}" ;;
    esac
}

# Maps a test kind (the .in file's parent directory name) to the cpplet
# dump flag that produces its golden. Prints the flag; returns 1 when the
# kind has no mapping. `tree_interp`, `multi_input` and `program`
# deliberately have none — they run the program via --execute instead
# of dumping; `rule_probe` prints its golden with no flag at all. Single
# source of truth so a new kind can't be half-registered.
dump_flag_for() {
    case "$1" in
        rule_probe)                  echo "" ;;
        pp_lexer)                    echo "--dump-pp-tokens" ;;
        preprocessor)                echo "--dump-preprocessed-tokens" ;;
        literal_escape_resolver)     echo "--dump-escape-resolved-tokens" ;;
        string_literal_concatenator) echo "--dump-concatenated-tokens" ;;
        token_lexer)                 echo "--dump-tokens" ;;
        parser)                      echo "--dump-ast" ;;
        symbols)                     echo "--dump-symbols" ;;
        resolved_ast)                echo "--dump-resolved-ast" ;;
        instantiations)              echo "--dump-instantiations" ;;
        instance_symbols)            echo "--dump-instance-symbols" ;;
        tree_ir)                     echo "--dump-tree-ir" ;;
        lir)                         echo "--dump-lir" ;;
        *)                           return 1 ;;
    esac
}

run_dump_for() {
    local kind="$1" input="$2" flag bin
    if ! flag="$(dump_flag_for "${kind}")"; then
        echo "unknown test kind: ${kind}" >&2
        return 2
    fi
    bin="$(binary_for "${kind}")"
    read_extra_args "${input}"
    local tflag
    tflag="$(target_flag_for "${kind}")"
    run_with_timeout "${TIMEOUT}" \
        "${bin}" ${tflag:+"${tflag}"} ${extra_args[@]+"${extra_args[@]}"} \
        ${flag:+"${flag}"} "${input}" ${tail_args[@]+"${tail_args[@]}"} 2>&1
}

check_dump() {
    local kind="$1" input="$2" rel="$3"
    local expected
    expected="$(target_file_for "${input}" expected "${kind}")"
    # An unrecognised parent directory is a harness bug, not a skip: the
    # test would otherwise fall through to the "no .expected" SKIP below
    # and silently assert nothing forever (#458).
    if ! dump_flag_for "${kind}" > /dev/null; then
        echo "FAIL ${rel}"
        echo "  unknown test kind '${kind}': tests/unit/${kind}/ has no"
        echo "  runner mapping — add one to dump_flag_for, or move the"
        echo "  test to the kind directory that matches how it is run."
        return 1
    fi
    # A missing golden used to SKIP — and a SKIP asserts nothing, so any
    # dump `.in` added without its `.expected` sat in the suite forever
    # looking like coverage it never provided (#294). Fail loudly; an
    # intentionally parked test needs an explicit `.skip` file.
    if [[ ! -f "${expected}" ]]; then
        echo "FAIL ${rel}"
        echo "  no golden: ${expected} is missing, so this dump test"
        echo "  asserts nothing. Create it with"
        echo "  \`tests/run-one.sh ${input} --bless\` and READ the diff, or"
        echo "  park the test with a \`${input%.in}.skip\` file whose first"
        echo "  line names the blocking issue."
        return 1
    fi
    local actual_file
    actual_file="$(mktemp)"
    run_dump_for "${kind}" "${input}" > "${actual_file}"
    local dump_exit=$?
    if [[ ${dump_exit} -eq 124 ]]; then
        # Report the hang rather than a truncated-dump diff, which says
        # nothing about why the test failed (#465).
        echo "FAIL ${rel} (TIMEOUT after ${TIMEOUT}s)"
        rm -f "${actual_file}"
        return 1
    fi
    if diff -u "${expected}" "${actual_file}" > /dev/null; then
        echo "PASS ${rel}$(target_override_marker "${input}" "${kind}")"
        rm -f "${actual_file}"
        return 0
    fi
    echo "FAIL ${rel}"
    diff -u "${expected}" "${actual_file}" | sed 's/^/  /'
    rm -f "${actual_file}"
    return 1
}

# Behavioural kinds run the program and gate on both combined output
# and exit code. Returns 0 on PASS, 1 on FAIL; prints PASS/FAIL line.
# The `build` and `driver` kinds carry their command in .args alone (the
# .in placeholder is never passed — `cpplet build` takes a project dir,
# and a `driver` test pins a whole invocation of the real binary, #908).
check_tree_interp() {
    local input="$1" rel="$2" kind="${3:-tree_interp}"
    local expected exit_file tflag bflag
    bflag="$(backend_flag_for "${kind}")"
    expected="$(target_file_for "${input}" expected "${kind}")"
    exit_file="$(target_file_for "${input}" exit "${kind}")"
    tflag="$(target_flag_for "${kind}")"

    read_extra_args "${input}"
    local actual_file
    actual_file="$(mktemp)"
    if [[ "${kind}" == "build" || "${kind}" == "driver" ]]; then
        run_with_timeout "${TIMEOUT}" \
            "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} \
            ${tail_args[@]+"${tail_args[@]}"} \
            > "${actual_file}" 2>&1
    else
        run_with_timeout "${TIMEOUT}" \
            "${CPPLET}" ${tflag:+"${tflag}"} ${bflag:+"${bflag}"} ${extra_args[@]+"${extra_args[@]}"} \
            --execute "${input}" ${tail_args[@]+"${tail_args[@]}"} \
            > "${actual_file}" 2>&1
    fi
    local actual_exit=$?

    # A timeout is always a FAIL, never a golden match: checking it here
    # keeps a hypothetical `.exit` of 124 from reading as a pass.
    if [[ ${actual_exit} -eq 124 ]]; then
        echo "FAIL ${rel} (TIMEOUT after ${TIMEOUT}s)"
        rm -f "${actual_file}"
        return 1
    fi

    local expected_exit=0
    if [[ -f "${exit_file}" ]]; then
        expected_exit="$(exit_value_of "${exit_file}")"
    fi

    local output_ok=1
    if [[ -f "${expected}" ]]; then
        if ! diff -u "${expected}" "${actual_file}" > /dev/null; then
            output_ok=0
        fi
    elif [[ -s "${actual_file}" ]]; then
        output_ok=0
    fi

    local ok=0
    [[ ${output_ok} -eq 1 && "${actual_exit}" == "${expected_exit}" ]] && ok=1
    if [[ -n "$(backend_flag_for "${kind}")" ]]; then
        local verdict
        verdict="$(backend_verdict "${input}" "${ok}" "${expected}" "${actual_file}" "${actual_exit}" "${expected_exit}")"
        case "${verdict}" in
            PASS) ok=1 ;;
            FAIL) ok=0 ;;
            STALE)
                { echo "FAIL ${rel}"
                  echo "  ${BACKEND_LIST} lists this test as one that differs, and it agrees: remove the line"; }
                rm -f "${actual_file}"
                return 1 ;;
            *)
                echo "${verdict%% *} ${rel}  ${verdict#* }"
                rm -f "${actual_file}"
                return 0 ;;
        esac
    fi
    if [[ ${ok} -eq 1 ]]; then
        echo "PASS ${rel}$(target_override_marker "${input}" "${kind}")"
        rm -f "${actual_file}"
        return 0
    fi
    echo "FAIL ${rel}"
    if [[ ${output_ok} -eq 0 ]]; then
        if [[ -f "${expected}" ]]; then
            diff -u "${expected}" "${actual_file}" | sed 's/^/  /'
        else
            echo "  unexpected output (expected empty):"
            sed 's/^/    /' "${actual_file}"
        fi
    fi
    if [[ "${actual_exit}" != "${expected_exit}" ]]; then
        echo "  exit: expected ${expected_exit}, got ${actual_exit}"
    fi
    rm -f "${actual_file}"
    return 1
}

# The kinds that run the program (or the whole `.args` invocation) and
# gate on output + exit code rather than on a dump.
is_behavioural_kind() {
    case "$1" in
        tree_interp|multi_input|program|build|driver) return 0 ;;
        *) return 1 ;;
    esac
}

# Per-test results land in a temp dir, one file per test, named so a
# lexicographic `cat *` produces deterministic output regardless of
# the order workers finished in.
RESULTS_DIR="$(mktemp -d)"
trap 'rm -rf "${RESULTS_DIR}"' EXIT

# Worker: process one `<test>.in`. Output goes to a per-test file in
# RESULTS_DIR (not stdout) so concurrent workers don't interleave their
# PASS/FAIL/diff blocks.
run_one() {
    local in_file="$1"
    local kind
    kind="$(basename "$(dirname "${in_file}")")"
    # A kind that executes no program says nothing about a code generator.
    [[ "${BACKEND}" == "c" ]] && ! kind_takes_backend "${kind}" && return
    local rel="${in_file#${UNIT_DIR}/}"
    local res_file="${RESULTS_DIR}/${rel//\//_}"
    # Explicit opt-out, same convention as `tests/run-std.sh`: the only
    # way a unit test is allowed not to run is a `.skip` file that says
    # why (#294). Everything else is PASS or FAIL.
    # A broken per-target file (stale, a non-canonical or default triple,
    # a kind that takes no target, a dotted test name) FAILs the test on
    # every run, whatever CPPLET_TARGET is — a skipped test included
    # (tests/lib/target.sh).
    local problems
    problems="$(test_file_problems "${in_file}" "${kind}")"
    if [[ -n "${problems}" ]]; then
        { echo "FAIL ${rel}"; echo "${problems}"; } > "${res_file}"
        return
    fi
    # An unmapped kind FAILs before the `.skip` rule is read: a parked test
    # in a directory no runner maps is the #293 shape all the same (and
    # cpplet-test, whose spec is built first, says FAIL too).
    if ! is_behavioural_kind "${kind}" && ! dump_flag_for "${kind}" > /dev/null; then
        check_dump "${kind}" "${in_file}" "${rel}" > "${res_file}"
        return
    fi
    local skip_file="${in_file%.in}.skip"
    if [[ -f "${skip_file}" ]]; then
        local reason
        reason="$(head -n 1 "${skip_file}")"
        echo "SKIP ${rel} (${reason})" > "${res_file}"
        return
    fi
    # `<name>.<triple>.skip`: skipped for the selected target only.
    local treason
    treason="$(target_skip_reason "${in_file}" "${kind}")"
    if [[ -n "${treason}" ]]; then
        echo "SKIP ${rel} (${treason})" > "${res_file}"
        return
    fi
    if is_behavioural_kind "${kind}"; then
        check_tree_interp "${in_file}" "${rel}" "${kind}" > "${res_file}"
    else
        check_dump "${kind}" "${in_file}" "${rel}" > "${res_file}"
    fi
}

# xargs invokes `bash -c '...'` per item; the worker helpers and the
# few env-vars they reference cross the process boundary via `export`.
export -f run_one check_dump check_tree_interp run_dump_for dump_flag_for \
          binary_for read_extra_args run_with_timeout target_canonical \
          kind_takes_target kind_is_dump exit_value_of target_flag_for \
          target_file_for target_skip_reason test_file_problems \
          target_override_marker is_behavioural_kind run_entered_main \
          backend_flag_for kind_takes_backend backend_verdict \
          backend_listed_reason backend_trap_agrees
export CPPLET PROBE UNIT_DIR RESULTS_DIR TIMEOUT

# A suite root holds kind directories; a kind directory holds the tests.
# A directory holding tests directly AND kind directories with tests is
# neither shape: refuse it rather than run half of it.
depth=2
if compgen -G "${UNIT_DIR}/*.in" > /dev/null; then
    depth=1
    if [[ -n "$(find -L "${UNIT_DIR}" -mindepth 2 -maxdepth 2 -name '*.in' -print -quit)" ]]; then
        echo "FAIL: ${UNIT_DIR} holds tests directly AND in subdirectories — a suite root holds kind directories, a kind directory holds <name>.in; move the stray $(find -L "${UNIT_DIR}" -mindepth 1 -maxdepth 1 -name '*.in' | head -n 1)"
        exit 1
    fi
fi
# Zero tests is a FAIL, never a green run: a UNIT_DIR that names nothing
# (a typo, a missing directory) would otherwise read "passed: 0, failed: 0".
# A tree the walk cannot read completely FAILs the run (tests/lib/target.sh
# `test_tree_problems`): a dangling or self-pointing `.in`, a directory loop.
tree_problems="$(test_tree_problems "${UNIT_DIR}" "${depth}")"
if [[ -n "${tree_problems}" ]]; then
    echo "FAIL: ${UNIT_DIR} cannot be read completely:"
    echo "${tree_problems}"
    exit 1
fi
ntests="$(find -L "${UNIT_DIR}" -mindepth "${depth}" -maxdepth "${depth}" -name '*.in' 2>/dev/null | wc -l)"
if [[ ${ntests} -eq 0 ]]; then
    echo "FAIL: no tests under ${UNIT_DIR} (a suite root holds kind directories; a kind directory holds <name>.in)"
    exit 1
fi
find -L "${UNIT_DIR}" -mindepth "${depth}" -maxdepth "${depth}" -name '*.in' -print0 \
    | xargs -0 -n 1 -P "${JOBS}" -I {} bash -c 'run_one "$@"' _ {}

# Stitch results back in deterministic order — filenames in RESULTS_DIR
# encode the test's path (slashes → underscores), so a lexicographic
# `cat *` mirrors the sequential runner's old output ordering.
if compgen -G "${RESULTS_DIR}/*" > /dev/null; then
    cat "${RESULTS_DIR}"/*
fi

passed=0
failed=0
skipped=0
overridden=0
unsupported=0
differing=0
for f in "${RESULTS_DIR}"/*; do
    [[ -f "${f}" ]] || continue
    first="$(head -n 1 "${f}")"
    case "${first}" in
        PASS\ *) passed=$((passed + 1)) ;;
        SKIP\ *) skipped=$((skipped + 1)) ;;
        FAIL\ *) failed=$((failed + 1)) ;;
        TODO\ *) unsupported=$((unsupported + 1)) ;;
        DIFF\ *) differing=$((differing + 1)) ;;
    esac
    [[ "${first}" == *" override]" ]] && overridden=$((overridden + 1))
done

# Skips are reported on their own line rather than folded into `passed`
# — a test that asserts nothing should not read as a passing test (#458)
# — and since #294 a skip only happens on an explicit `.skip` file, so
# the line is printed only when there is something to disclose.
echo
if [[ ${skipped} -gt 0 ]]; then
    echo "passed: ${passed}, failed: ${failed}, skipped: ${skipped}"
else
    echo "passed: ${passed}, failed: ${failed}"
fi
if [[ -n "${TARGET_CANON}" ]]; then
    echo "target ${TARGET_CANON}: ${overridden} passed against a per-target override"
fi
backend_summary "${UNIT_DIR}" "${passed}" "${unsupported}" "${differing}" || failed=1
[[ ${failed} -eq 0 ]]
