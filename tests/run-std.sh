#!/usr/bin/env bash
#
# Behavioural tests for cpplet's <std/...> library. Each test is a
# pair: `<name>.in` (input) + `<name>.expected` (golden stdout).
#
# Layout: `tests/std/<header>/<test>.in`. The `<header>` directory
# groups tests by the C++ standard header whose declarations they
# exercise — `tests/std/vector/` for `<vector>`, `tests/std/array/`
# for `<array>`, etc. Each test runs through `cpplet --execute -I std`;
# the runner doesn't need any per-test args file since the standard
# include path is implicit.
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${REPO_ROOT}/cpplet"
cd "${REPO_ROOT}"
STD_DIR="tests/std"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi

passed=0
failed=0
for in_file in "${STD_DIR}"/*/*.in; do
    [[ -f "${in_file}" ]] || continue
    expected="${in_file%.in}.expected"
    rel="${in_file#${STD_DIR}/}"
    if [[ ! -f "${expected}" ]]; then
        echo "SKIP ${rel} (no .expected)"
        continue
    fi

    actual_file="$(mktemp)"
    "${CPPLET}" --execute -I std "${in_file}" > "${actual_file}" 2>&1

    if diff -u "${expected}" "${actual_file}" > /dev/null; then
        echo "PASS ${rel}"
        ((passed++))
    else
        echo "FAIL ${rel}"
        diff -u "${expected}" "${actual_file}" | sed 's/^/  /'
        ((failed++))
    fi
    rm -f "${actual_file}"
done

echo
echo "passed: ${passed}, failed: ${failed}"
[[ ${failed} -eq 0 ]]
