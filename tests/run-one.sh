#!/usr/bin/env bash
#
# Run a SINGLE cpplet test with a timeout; optionally bless its golden.
#
#   tests/run-one.sh <test>            run one test, print PASS/FAIL + diff
#   tests/run-one.sh <test> --bless    overwrite .expected/.exit from actual
#   tests/run-one.sh <test> --cmd      print the underlying cpplet command
#
# <test> is a path to a .in file (tests/unit/... or tests/std/...), or a
# bare name — the script then searches tests/ for a unique "*<test>*.in"
# match and errors listing candidates if the match is ambiguous.
#
# Timeout: 20s per test by default; override with TIMEOUT=N (seconds).
# A timed-out test FAILs with exit 124.
#
# Semantics mirror run-unit.sh / run-std.sh exactly:
#   unit dump kinds  — diff <name>.expected vs dump output (stdout+stderr);
#                      a MISSING golden is a FAIL, not a pass (#294)
#   unit rule_probe  — same golden protocol, but the command is the
#                      per-rule parser probe (#322) with the test's
#                      .args (`--rule=…`) instead of a cpplet dump flag
#   unit tree_interp — --execute; .expected (absent = assert empty) + .exit
#   std tests        — --execute -I std; same golden protocol
#
set -u

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
CPPLET="${CPPLET:-${REPO_ROOT}/cpplet}"
# Per-rule parser probe (#322) — the binary the `rule_probe` kind runs.
PROBE="${PROBE:-${REPO_ROOT}/rule-probe}"
cd "${REPO_ROOT}"
TIMEOUT="${TIMEOUT:-20}"
source "${REPO_ROOT}/tests/lib/timeout.sh"

die() { echo "run-one: $*" >&2; exit 2; }

[[ $# -ge 1 ]] || die "usage: tests/run-one.sh <test> [--bless|--cmd]"
[[ -x "${CPPLET}" ]] || die "cpplet binary not found at ${CPPLET}; run \`make\` first."

query="$1"; shift
mode="run"
for a in "$@"; do
    case "$a" in
        --bless) mode="bless" ;;
        --cmd)   mode="cmd" ;;
        *) die "unknown option $a" ;;
    esac
done

# ---- resolve the test file ------------------------------------------------
input=""
if [[ -f "${query}" ]]; then
    input="${query}"
elif [[ -f "${query}.in" ]]; then
    input="${query}.in"
else
    matches=()
    while IFS= read -r m; do matches+=("$m"); done \
        < <(find tests/unit tests/std -mindepth 2 -maxdepth 2 -name "*${query}*.in" | sort)
    if [[ ${#matches[@]} -eq 0 ]]; then
        die "no test matching '${query}' under tests/unit or tests/std"
    elif [[ ${#matches[@]} -gt 1 ]]; then
        # An exact basename match wins over substring matches.
        exact=()
        for m in "${matches[@]}"; do
            [[ "$(basename "${m}")" == "${query}.in" ]] && exact+=("$m")
        done
        if [[ ${#exact[@]} -eq 1 ]]; then
            matches=("${exact[@]}")
        else
            echo "run-one: '${query}' is ambiguous:" >&2
            printf '  %s\n' "${matches[@]}" >&2
            exit 2
        fi
    fi
    input="${matches[0]}"
fi
input="${input#./}"

expected="${input%.in}.expected"
exit_file="${input%.in}.exit"
kind="$(basename "$(dirname "${input}")")"
suite="$(basename "$(dirname "$(dirname "${input}")")")"   # unit | std

# ---- build the cpplet command --------------------------------------------
# Optional <name>.args: one token per line, # comments allowed. Split at
# the first bare `--` line (mirrors run-unit.sh's read_extra_args):
# `extra_args` are cpplet options and go before the input path;
# `tail_args` is `--` plus everything after it and goes at the very end,
# because `--` is cpplet's guest-argument separator (#843) — the tail is
# the executed program's argv, not cpplet's. No `--` line ⇒ the command
# is byte-for-byte what it always was.
extra_args=()
tail_args=()
args_file="${input%.in}.args"
if [[ -f "${args_file}" ]]; then
    past_sep=0
    while IFS= read -r line; do
        [[ -z "${line}" || "${line}" == \#* ]] && continue
        if [[ ${past_sep} -eq 0 && "${line}" == "--" ]]; then past_sep=1; fi
        if [[ ${past_sep} -eq 1 ]]; then tail_args+=("${line}")
        else extra_args+=("${line}"); fi
    done < "${args_file}"
fi

# `is_dump` (not "dump_flag is non-empty") is what selects the golden
# protocol below: `rule_probe` is a dump kind whose command carries no
# flag at all — the rule selection lives entirely in the test's .args.
dump_flag=""
binary="${CPPLET}"
is_dump=0
case "${suite}/${kind}" in
    std/*)                            ;;  # --execute -I std
    unit/tree_interp)                 ;;  # --execute
    unit/rule_probe)                  binary="${PROBE}"; is_dump=1 ;;
    unit/multi_input)                 ;;  # --execute; extra inputs via .args
    unit/program)                     ;;  # --execute; --program + extra TUs via .args
    unit/build)                       ;;  # `build` + fixture dir via .args; no input appended
    unit/driver)                      ;;  # #908 — whole invocation of the REAL binary via .args
    unit/pp_lexer)                    dump_flag="--dump-pp-tokens" ;;
    unit/preprocessor)                dump_flag="--dump-preprocessed-tokens" ;;
    unit/literal_escape_resolver)     dump_flag="--dump-escape-resolved-tokens" ;;
    unit/string_literal_concatenator) dump_flag="--dump-concatenated-tokens" ;;
    unit/token_lexer)                 dump_flag="--dump-tokens" ;;
    unit/parser)                      dump_flag="--dump-ast" ;;
    unit/symbols)                     dump_flag="--dump-symbols" ;;
    unit/resolved_ast)                dump_flag="--dump-resolved-ast" ;;
    unit/instantiations)              dump_flag="--dump-instantiations" ;;
    unit/instance_symbols)            dump_flag="--dump-instance-symbols" ;;
    unit/tree_ir)                     dump_flag="--dump-tree-ir" ;;
    *) die "unknown test kind '${suite}/${kind}' for ${input}" ;;
esac
[[ -n "${dump_flag}" ]] && is_dump=1

cmd=("${binary}")
[[ ${#extra_args[@]} -gt 0 ]] && cmd+=("${extra_args[@]}")
if [[ ${is_dump} -eq 1 ]]; then
    [[ -n "${dump_flag}" ]] && cmd+=("${dump_flag}")
    cmd+=("${input}")
elif [[ "${suite}/${kind}" == "unit/build" || "${suite}/${kind}" == "unit/driver" ]]; then
    :  # the whole invocation lives in .args (`build` + a fixture project
       # dir under tests/unit/build/; for `driver`, a whole invocation of
       # the real binary); the .in is a placeholder that the command never
       # reads unless .args names it explicitly.
elif [[ "${suite}" == "std" ]]; then
    cmd+=(--execute -I std "${input}")
else
    cmd+=(--execute "${input}")
fi
# The guest argument tail always sits last, after the input path.
[[ ${#tail_args[@]} -gt 0 ]] && cmd+=("${tail_args[@]}")

if [[ "${mode}" == "cmd" ]]; then
    printf '%q ' "${cmd[@]}"; echo
    exit 0
fi

# ---- run under a timeout (shared wrapper, see tests/lib/timeout.sh) -------
actual_file="$(mktemp)"
trap 'rm -f "${actual_file}"' EXIT
run_with_timeout "${TIMEOUT}" "${cmd[@]}" > "${actual_file}" 2>&1
actual_exit=$?

if [[ ${actual_exit} -eq 124 ]]; then
    echo "FAIL ${input} (TIMEOUT after ${TIMEOUT}s)"
    exit 124
fi

# ---- bless -----------------------------------------------------------------
if [[ "${mode}" == "bless" ]]; then
    if [[ ${is_dump} -eq 1 ]]; then
        cp "${actual_file}" "${expected}"
        echo "blessed ${expected} ($(wc -l < "${expected}" | tr -d ' ') lines)"
    else
        # Behavioural test: golden = combined output (absent ≡ empty) + exit.
        if [[ -s "${actual_file}" ]]; then
            cp "${actual_file}" "${expected}"
            echo "blessed ${expected}"
        elif [[ -f "${expected}" ]]; then
            rm "${expected}"
            echo "removed ${expected} (output now empty)"
        else
            echo "output empty — no .expected needed"
        fi
        if [[ ${actual_exit} -ne 0 ]]; then
            echo "${actual_exit}" > "${exit_file}"
            echo "blessed ${exit_file} = ${actual_exit}"
        elif [[ -f "${exit_file}" ]]; then
            rm "${exit_file}"
            echo "removed ${exit_file} (exit now 0)"
        fi
    fi
    exit 0
fi

# ---- check -----------------------------------------------------------------
fail=0
if [[ ${is_dump} -eq 1 ]]; then
    # No golden ⇒ nothing is being asserted. Exiting 0 here made
    # "run-one.sh <new test> passes" a meaningless statement, which is
    # the single-test half of #294 — say FAIL and mean it.
    if [[ ! -f "${expected}" ]]; then
        echo "FAIL ${input}"
        echo "  no golden: ${expected} is missing, so this dump test"
        echo "  asserts nothing — create it with --bless and READ the diff."
        exit 1
    fi
    if ! diff -u "${expected}" "${actual_file}"; then fail=1; fi
    # Dump tests in run-unit.sh ignore the exit code; report it anyway.
    [[ ${actual_exit} -ne 0 ]] && echo "  note: cpplet exited ${actual_exit}"
else
    expected_exit=0
    [[ -f "${exit_file}" ]] && expected_exit="$(cat "${exit_file}")"
    if [[ -f "${expected}" ]]; then
        diff -u "${expected}" "${actual_file}" || fail=1
    elif [[ -s "${actual_file}" ]]; then
        echo "  unexpected output (expected empty):"
        sed 's/^/    /' "${actual_file}"
        fail=1
    fi
    if [[ "${actual_exit}" != "${expected_exit}" ]]; then
        echo "  exit: expected ${expected_exit}, got ${actual_exit}"
        fail=1
    fi
fi

if [[ ${fail} -eq 0 ]]; then
    echo "PASS ${input}"
else
    echo "FAIL ${input}"
fi
exit ${fail}
