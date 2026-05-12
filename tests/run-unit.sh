#!/usr/bin/env bash
#
# Runs golden-based unit tests against cpplet.
# Each test is a pair: <name>.in (input) + <name>.expected (golden output).
# The runner picks the cpplet invocation from the test's parent directory:
#   tests/unit/pp_lexer/   -> cpplet --dump-pp-tokens <input>
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${REPO_ROOT}/cpplet"
UNIT_DIR="${REPO_ROOT}/tests/unit"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi

run_cpplet_for() {
    local kind="$1" input="$2"
    case "${kind}" in
        pp_lexer)                    "${CPPLET}" --dump-pp-tokens "${input}" 2>&1 ;;
        preprocessor)                "${CPPLET}" --dump-preprocessed-tokens "${input}" 2>&1 ;;
        literal_escape_resolver)     "${CPPLET}" --dump-escape-resolved-tokens "${input}" 2>&1 ;;
        string_literal_concatenator) "${CPPLET}" --dump-concatenated-tokens "${input}" 2>&1 ;;
        token_lexer)                 "${CPPLET}" --dump-tokens "${input}" 2>&1 ;;
        *)                           echo "unknown test kind: ${kind}" >&2; return 2 ;;
    esac
}

passed=0
failed=0
for in_file in "${UNIT_DIR}"/*/*.in; do
    [[ -f "${in_file}" ]] || continue
    expected="${in_file%.in}.expected"
    rel="${in_file#${UNIT_DIR}/}"
    if [[ ! -f "${expected}" ]]; then
        echo "SKIP ${rel} (no .expected)"
        continue
    fi

    kind="$(basename "$(dirname "${in_file}")")"
    actual_file="$(mktemp)"
    run_cpplet_for "${kind}" "${in_file}" > "${actual_file}"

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
