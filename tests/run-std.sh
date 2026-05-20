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
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
# Override with `CPPLET=/path/to/binary tests/run-std.sh` to test against
# a pinned binary (e.g. `.work-std/cpplet` for parallel sessions). Falls
# back to the repo's freshly-built binary otherwise.
CPPLET="${CPPLET:-${REPO_ROOT}/cpplet}"
cd "${REPO_ROOT}"
STD_DIR="tests/std"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi

passed=0
failed=0
skipped=0
for in_file in "${STD_DIR}"/*/*.in; do
    [[ -f "${in_file}" ]] || continue
    rel="${in_file#${STD_DIR}/}"
    expected="${in_file%.in}.expected"
    exit_file="${in_file%.in}.exit"
    skip_file="${in_file%.in}.skip"

    if [[ -f "${skip_file}" ]]; then
        reason="$(head -n 1 "${skip_file}")"
        echo "SKIP ${rel} (${reason})"
        skipped=$((skipped + 1))
        continue
    fi

    actual_file="$(mktemp)"
    "${CPPLET}" --execute -I std "${in_file}" > "${actual_file}" 2>&1
    actual_exit=$?

    expected_exit=0
    if [[ -f "${exit_file}" ]]; then
        expected_exit="$(cat "${exit_file}")"
    fi

    output_ok=1
    if [[ -f "${expected}" ]]; then
        if ! diff -u "${expected}" "${actual_file}" > /dev/null; then
            output_ok=0
        fi
    elif [[ -s "${actual_file}" ]]; then
        output_ok=0
    fi

    if [[ ${output_ok} -eq 1 && "${actual_exit}" == "${expected_exit}" ]]; then
        echo "PASS ${rel}"
        passed=$((passed + 1))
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
        failed=$((failed + 1))
    fi
    rm -f "${actual_file}"
done

echo
if [[ ${skipped} -gt 0 ]]; then
    echo "passed: ${passed}, failed: ${failed}, skipped: ${skipped}"
else
    echo "passed: ${passed}, failed: ${failed}"
fi
[[ ${failed} -eq 0 ]]
