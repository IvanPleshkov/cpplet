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
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
# Override with `CPPLET=/path/to/binary tests/run-std.sh` to test against
# a pinned binary (e.g. `.work-std/cpplet` for parallel sessions). Falls
# back to the repo's freshly-built binary otherwise.
CPPLET="${CPPLET:-${REPO_ROOT}/cpplet}"
cd "${REPO_ROOT}"
STD_DIR="tests/std"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
TIMEOUT="${TIMEOUT:-60}"
source "${REPO_ROOT}/tests/lib/timeout.sh"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi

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
    local expected="${in_file%.in}.expected"
    local exit_file="${in_file%.in}.exit"
    local skip_file="${in_file%.in}.skip"
    local res_file="${RESULTS_DIR}/${rel//\//_}"

    if [[ -f "${skip_file}" ]]; then
        local reason="$(head -n 1 "${skip_file}")"
        echo "SKIP ${rel} (${reason})" > "${res_file}"
        return
    fi

    local actual_file="$(mktemp)"
    run_with_timeout "${TIMEOUT}" \
        "${CPPLET}" --execute -I std "${in_file}" > "${actual_file}" 2>&1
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
        expected_exit="$(cat "${exit_file}")"
    fi

    local output_ok=1
    if [[ -f "${expected}" ]]; then
        if ! diff -u "${expected}" "${actual_file}" > /dev/null; then
            output_ok=0
        fi
    elif [[ -s "${actual_file}" ]]; then
        output_ok=0
    fi

    {
        if [[ ${output_ok} -eq 1 && "${actual_exit}" == "${expected_exit}" ]]; then
            echo "PASS ${rel}"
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
export -f run_one run_with_timeout
export CPPLET STD_DIR RESULTS_DIR TIMEOUT

# Drive the workers. `-print0 | xargs -0` survives spaces in paths.
find "${STD_DIR}" -mindepth 2 -maxdepth 2 -name '*.in' -print0 \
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
for f in "${RESULTS_DIR}"/*; do
    [[ -f "${f}" ]] || continue
    case "$(head -n 1 "${f}")" in
        PASS\ *) passed=$((passed + 1)) ;;
        FAIL\ *) failed=$((failed + 1)) ;;
        SKIP\ *) skipped=$((skipped + 1)) ;;
    esac
done

echo
if [[ ${skipped} -gt 0 ]]; then
    echo "passed: ${passed}, failed: ${failed}, skipped: ${skipped}"
else
    echo "passed: ${passed}, failed: ${failed}"
fi
[[ ${failed} -eq 0 ]]
