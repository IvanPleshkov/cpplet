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
# Run cpplet from the repo root so paths in diagnostics stay relative
# (`tests/unit/.../foo.in` rather than the user's absolute home path).
cd "${REPO_ROOT}"
UNIT_DIR="tests/unit"

if [[ ! -x "${CPPLET}" ]]; then
    echo "cpplet binary not found at ${CPPLET}; run \`make\` first." >&2
    exit 2
fi

run_cpplet_for() {
    local kind="$1" input="$2"
    # Optional per-test extra args from a sibling <name>.args file (one
    # token per line; comments starting with `#` ignored). Used e.g. to add
    # `-I<dir>` when a test exercises angled-form includes.
    local extra_args=()
    local args_file="${input%.in}.args"
    if [[ -f "${args_file}" ]]; then
        while IFS= read -r line; do
            [[ -z "${line}" || "${line}" == \#* ]] && continue
            extra_args+=("${line}")
        done < "${args_file}"
    fi
    case "${kind}" in
        pp_lexer)                    "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-pp-tokens "${input}" 2>&1 ;;
        preprocessor)                "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-preprocessed-tokens "${input}" 2>&1 ;;
        literal_escape_resolver)     "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-escape-resolved-tokens "${input}" 2>&1 ;;
        string_literal_concatenator) "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-concatenated-tokens "${input}" 2>&1 ;;
        token_lexer)                 "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-tokens "${input}" 2>&1 ;;
        parser)                      "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-ast "${input}" 2>&1 ;;
        symbols)                     "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-symbols "${input}" 2>&1 ;;
        resolved_ast)                "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-resolved-ast "${input}" 2>&1 ;;
        instantiations)              "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-instantiations "${input}" 2>&1 ;;
        instance_symbols)            "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-instance-symbols "${input}" 2>&1 ;;
        tree_ir)                     "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --dump-tree-ir "${input}" 2>&1 ;;
        tree_interp)                 "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --execute "${input}" 2>&1 ;;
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
