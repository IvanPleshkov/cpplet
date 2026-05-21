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
# Parallelism: workers run via `xargs -P`. Override with
# `JOBS=N tests/run-unit.sh` (default: hw.ncpu / nproc).
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${REPO_ROOT}/cpplet"
# Run cpplet from the repo root so paths in diagnostics stay relative
# (`tests/unit/.../foo.in` rather than the user's absolute home path).
cd "${REPO_ROOT}"
UNIT_DIR="tests/unit"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"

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
    local rel="${in_file#${UNIT_DIR}/}"
    local res_file="${RESULTS_DIR}/${rel//\//_}"
    if [[ "${kind}" == "tree_interp" ]]; then
        check_tree_interp "${in_file}" "${rel}" > "${res_file}"
    else
        check_dump "${kind}" "${in_file}" "${rel}" > "${res_file}"
    fi
}

# xargs invokes `bash -c '...'` per item; the worker helpers and the
# few env-vars they reference cross the process boundary via `export`.
export -f run_one check_dump check_tree_interp run_dump_for read_extra_args
export CPPLET UNIT_DIR RESULTS_DIR

find "${UNIT_DIR}" -mindepth 2 -maxdepth 2 -name '*.in' -print0 \
    | xargs -0 -n 1 -P "${JOBS}" -I {} bash -c 'run_one "$@"' _ {}

# Stitch results back in deterministic order — filenames in RESULTS_DIR
# encode the test's path (slashes → underscores), so a lexicographic
# `cat *` mirrors the sequential runner's old output ordering.
if compgen -G "${RESULTS_DIR}/*" > /dev/null; then
    cat "${RESULTS_DIR}"/*
fi

passed=0
failed=0
for f in "${RESULTS_DIR}"/*; do
    [[ -f "${f}" ]] || continue
    case "$(head -n 1 "${f}")" in
        PASS\ *|SKIP\ *) passed=$((passed + 1)) ;;
        FAIL\ *)         failed=$((failed + 1)) ;;
    esac
done

echo
echo "passed: ${passed}, failed: ${failed}"
[[ ${failed} -eq 0 ]]
