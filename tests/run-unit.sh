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
# `tree_interp/` is the only kind that goes through `--execute` and
# observes BEHAVIOUR rather than a deterministic dump. It follows the
# same convention as the std-test runner:
#   <name>.expected — combined stdout + stderr; absent ≡ assert empty
#   <name>.exit     — expected exit code; absent ≡ 0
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

# Reads optional <name>.args (one token per line, # comments OK) into
# the global `extra_args` array.
read_extra_args() {
    extra_args=()
    local args_file="${1%.in}.args"
    [[ -f "${args_file}" ]] || return 0
    while IFS= read -r line; do
        [[ -z "${line}" || "${line}" == \#* ]] && continue
        extra_args+=("${line}")
    done < "${args_file}"
}

run_dump_for() {
    local kind="$1" input="$2"
    read_extra_args "${input}"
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
        *)                           echo "unknown test kind: ${kind}" >&2; return 2 ;;
    esac
}

check_dump() {
    local kind="$1" input="$2" rel="$3"
    local expected="${input%.in}.expected"
    if [[ ! -f "${expected}" ]]; then
        echo "SKIP ${rel} (no .expected)"
        return 0
    fi
    local actual_file
    actual_file="$(mktemp)"
    run_dump_for "${kind}" "${input}" > "${actual_file}"
    if diff -u "${expected}" "${actual_file}" > /dev/null; then
        echo "PASS ${rel}"
        rm -f "${actual_file}"
        return 0
    fi
    echo "FAIL ${rel}"
    diff -u "${expected}" "${actual_file}" | sed 's/^/  /'
    rm -f "${actual_file}"
    return 1
}

# `tree_interp` runs the program and gates on both combined output
# and exit code. Returns 0 on PASS, 1 on FAIL; prints PASS/FAIL line.
check_tree_interp() {
    local input="$1" rel="$2"
    local expected="${input%.in}.expected"
    local exit_file="${input%.in}.exit"

    read_extra_args "${input}"
    local actual_file
    actual_file="$(mktemp)"
    "${CPPLET}" ${extra_args[@]+"${extra_args[@]}"} --execute "${input}" \
        > "${actual_file}" 2>&1
    local actual_exit=$?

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

    if [[ ${output_ok} -eq 1 && "${actual_exit}" == "${expected_exit}" ]]; then
        echo "PASS ${rel}"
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

passed=0
failed=0
for in_file in "${UNIT_DIR}"/*/*.in; do
    [[ -f "${in_file}" ]] || continue
    kind="$(basename "$(dirname "${in_file}")")"
    rel="${in_file#${UNIT_DIR}/}"
    if [[ "${kind}" == "tree_interp" ]]; then
        if check_tree_interp "${in_file}" "${rel}"; then
            passed=$((passed + 1))
        else
            failed=$((failed + 1))
        fi
    else
        if check_dump "${kind}" "${in_file}" "${rel}"; then
            passed=$((passed + 1))
        else
            failed=$((failed + 1))
        fi
    fi
done

echo
echo "passed: ${passed}, failed: ${failed}"
[[ ${failed} -eq 0 ]]
