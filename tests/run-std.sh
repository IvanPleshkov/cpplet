#!/usr/bin/env bash
#
# Behavioural tests for cpplet's <std/...> library.
#
# Layout: `tests/std/<header>/<test>.in`. The `<header>` directory
# groups tests by the C++ standard header whose declarations they
# exercise (`tests/std/vector/` for `<vector>`, etc.). Each test
# runs through `cpplet --execute -I std`.
#
# Per-test files:
#   <name>.in        — C++ source (required)
#   <name>.expected  — golden for combined stdout + stderr (optional;
#                      absent ≡ assert empty output)
#   <name>.exit      — expected process exit code (optional; absent ≡ 0)
#   <name>.skip      — when present the test is NOT executed; its
#                      single-line contents (e.g. "CB-7") name the
#                      compiler-side limitation that's expected to land
#                      before the test can be activated. See
#                      plan/std/compiler-blockers.md.
#                      Skipped tests are reported as `SKIP` and counted
#                      separately from PASS/FAIL.
#
# Parallelism: workers run via `xargs -P`. Override the worker count
# with `JOBS=N tests/run-std.sh` (default: hw.ncpu / nproc). Each test
# runs cpplet as a separate process, so concurrency is bounded only by
# CPU — no shared state.
#
# Timeout: 60s per test by default; override with TIMEOUT=N (seconds).
# A timed-out test FAILs and its process group is SIGKILLed, so one
# infinite loop can neither stall the suite nor leak an orphan (#465).
# The default is generous on purpose — the slowest std test takes ~7s
# under full parallel load, and CI machines are slower than that.
#
# Target: `CPPLET_TARGET=<triple>` runs every test for that target, with the
# `<name>.<triple>.expected` / `.exit` overrides — the protocol is in
# tests/lib/target.sh. Unset, nothing changes.
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
# Override with `CPPLET=/path/to/binary tests/run-std.sh` to test against
# a pinned binary (e.g. `.work-std/cpplet` for parallel sessions). Falls
# back to the repo's freshly-built binary otherwise.
CPPLET="${CPPLET:-${REPO_ROOT}/cpplet}"
cd "${REPO_ROOT}"
# Overridable ONLY so `tests/run-harness-selftest.sh` can point the runner
# at a fixture tree (as UNIT_DIR does for run-unit.sh).
STD_DIR="${STD_DIR:-tests/std}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
TIMEOUT="${TIMEOUT:-60}"
source "${REPO_ROOT}/tests/lib/timeout.sh"
source "${REPO_ROOT}/tests/lib/target.sh"
source "${REPO_ROOT}/tests/lib/backend.sh"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi
target_init
backend_init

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
    local rel="${in_file#${STD_DIR}/}"
    local expected exit_file tflag bflag
    bflag="$(backend_flag_for std)"
    expected="$(target_file_for "${in_file}" expected std)"
    exit_file="$(target_file_for "${in_file}" exit std)"
    tflag="$(target_flag_for std)"
    local skip_file="${in_file%.in}.skip"
    local res_file="${RESULTS_DIR}/${rel//\//_}"

    # A broken per-target file FAILs on every run, a skipped test included
    # (tests/lib/target.sh).
    local problems
    problems="$(test_file_problems "${in_file}" std)"
    if [[ -n "${problems}" ]]; then
        { echo "FAIL ${rel}"; echo "${problems}"; } > "${res_file}"
        return
    fi
    if [[ -f "${skip_file}" ]]; then
        local reason="$(head -n 1 "${skip_file}")"
        echo "SKIP ${rel} (${reason})" > "${res_file}"
        return
    fi
    local treason
    treason="$(target_skip_reason "${in_file}" std)"
    if [[ -n "${treason}" ]]; then
        echo "SKIP ${rel} (${treason})" > "${res_file}"
        return
    fi

    local actual_file="$(mktemp)"
    run_with_timeout "${TIMEOUT}" \
        "${CPPLET}" ${tflag:+"${tflag}"} ${bflag:+"${bflag}"} --execute -I std "${in_file}" \
        > "${actual_file}" 2>&1
    local actual_exit=$?

    # A timeout is always a FAIL, never a golden match: checking it here
    # keeps a hypothetical `.exit` of 124 from reading as a pass.
    if [[ ${actual_exit} -eq 124 ]]; then
        echo "FAIL ${rel} (TIMEOUT after ${TIMEOUT}s)" > "${res_file}"
        rm -f "${actual_file}"
        return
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
    if [[ -n "$(backend_flag_for std)" ]]; then
        local verdict
        verdict="$(backend_verdict "${in_file}" "${ok}" "${expected}" "${actual_file}" "${actual_exit}" "${expected_exit}")"
        case "${verdict}" in
            PASS) ok=1 ;;
            FAIL) ok=0 ;;
            STALE)
                { echo "FAIL ${rel}"
                  echo "  ${BACKEND_LIST} lists this test as one that differs, and it agrees: remove the line"; } > "${res_file}"
                rm -f "${actual_file}"
                return 1 ;;
            *)
                echo "${verdict%% *} ${rel}  ${verdict#* }" > "${res_file}"
                rm -f "${actual_file}"
                return 0 ;;
        esac
    fi
    {
        if [[ ${ok} -eq 1 ]]; then
            echo "PASS ${rel}$(target_override_marker "${in_file}" std)"
        else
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
        fi
    } > "${res_file}"
    rm -f "${actual_file}"
}

# xargs invokes `bash -c '...'` per item; the worker function and the
# few variables it references have to cross the process boundary via
# `export`.
export -f run_one run_with_timeout target_canonical kind_takes_target \
          kind_is_dump exit_value_of target_flag_for target_file_for \
          target_skip_reason test_file_problems target_override_marker \
          backend_flag_for kind_takes_backend backend_verdict \
          backend_listed_reason backend_trap_agrees
export CPPLET STD_DIR RESULTS_DIR TIMEOUT

# Drive the workers. `-print0 | xargs -0` survives spaces in paths.
# STD_DIR may name the suite root (header directories below it) or ONE
# header directory, as run-unit.sh's UNIT_DIR may name one kind. Zero
# tests is a FAIL, never a green run.
# A directory holding tests directly AND header directories with tests is
# neither shape: refuse it rather than run half of it (cpplet-test FAILs
# the stray too).
depth=2
if compgen -G "${STD_DIR}/*.in" > /dev/null; then
    depth=1
    if [[ -n "$(find -L "${STD_DIR}" -mindepth 2 -maxdepth 2 -name '*.in' -print -quit)" ]]; then
        echo "FAIL: ${STD_DIR} holds tests directly AND in subdirectories — a suite root holds header directories, a header directory holds <name>.in; move the stray $(find -L "${STD_DIR}" -mindepth 1 -maxdepth 1 -name '*.in' | head -n 1)"
        exit 1
    fi
fi
# A tree the walk cannot read completely FAILs the run (tests/lib/target.sh
# `test_tree_problems`): a dangling or self-pointing `.in`, a directory loop.
tree_problems="$(test_tree_problems "${STD_DIR}" "${depth}")"
if [[ -n "${tree_problems}" ]]; then
    echo "FAIL: ${STD_DIR} cannot be read completely:"
    echo "${tree_problems}"
    exit 1
fi
ntests="$(find -L "${STD_DIR}" -mindepth "${depth}" -maxdepth "${depth}" -name '*.in' 2>/dev/null | wc -l)"
if [[ ${ntests} -eq 0 ]]; then
    echo "FAIL: no tests under ${STD_DIR} (the suite root holds header directories; a header directory holds <name>.in)"
    exit 1
fi
find -L "${STD_DIR}" -mindepth "${depth}" -maxdepth "${depth}" -name '*.in' -print0 \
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
        FAIL\ *) failed=$((failed + 1)) ;;
        TODO\ *) unsupported=$((unsupported + 1)) ;;
        DIFF\ *) differing=$((differing + 1)) ;;
        SKIP\ *) skipped=$((skipped + 1)) ;;
    esac
    [[ "${first}" == *" override]" ]] && overridden=$((overridden + 1))
done

echo
if [[ ${skipped} -gt 0 ]]; then
    echo "passed: ${passed}, failed: ${failed}, skipped: ${skipped}"
else
    echo "passed: ${passed}, failed: ${failed}"
fi
if [[ -n "${TARGET_CANON}" ]]; then
    echo "target ${TARGET_CANON}: ${overridden} passed against a per-target override"
fi
backend_summary "${STD_DIR}" "${passed}" "${unsupported}" "${differing}" || failed=1
[[ ${failed} -eq 0 ]]
