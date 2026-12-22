#!/usr/bin/env bash
#
# Run a SINGLE cpplet test with a timeout; optionally bless its golden.
#
#   tests/run-one.sh <test>            run one test, print PASS/FAIL + diff
#   tests/run-one.sh <test> --bless    overwrite .expected/.exit from actual
#   tests/run-one.sh <test> --cmd      print the underlying cpplet command
#   tests/run-one.sh <test> --force    run it even when a `.skip` (or the
#                                      selected target's `<name>.<triple>.skip`)
#                                      parks it — CPPLET_FORCE=1 does the same
#
# A parked test (`<name>.skip`, first line = the blocking issue) reports
# SKIP and does not run, as in the suite runners; `--force` is how you run
# it anyway to see whether its blocker is gone. Broken per-target files
# and a malformed `.exit` still FAIL first.
#
# <test> is a path to a .in file (tests/unit/... or tests/std/...), or a
# bare name — the script then searches tests/ for a unique "*<test>*.in"
# match and errors listing candidates if the match is ambiguous.
#
# Timeout: 20s per test by default; override with TIMEOUT=N (seconds).
# A timed-out test FAILs with exit 124.
#
# Target: `CPPLET_TARGET=<triple>` runs the test for that target and grades it
# against its `<name>.<triple>.expected` / `.exit` overrides when present;
# `--bless` then writes those overrides (or removes one the run shows to be
# identical to the default), and refuses — as cpplet-test does — when the
# target run executed nothing while the default run does (the driver's
# refusal to execute for the target, above all). Liveness is the
# `[enter-main]` line the runtime host writes to its liveness channel, a
# descriptor the guest cannot write (#2560) — the same latch cpplet-test
# reads (`run_entered_main`, tests/lib/target.sh). The
# default triple (or an alias) is an ordinary run and bless.
# Protocol: tests/lib/target.sh.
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
source "${REPO_ROOT}/tests/lib/target.sh"
source "${REPO_ROOT}/tests/lib/backend.sh"

die() { echo "run-one: $*" >&2; exit 2; }

[[ $# -ge 1 ]] || die "usage: tests/run-one.sh <test> [--bless|--cmd|--force]"
[[ -x "${CPPLET}" ]] || die "cpplet binary not found at ${CPPLET}; run \`make\` first."
target_init
backend_init

query="$1"; shift
mode="run"
force="${CPPLET_FORCE:-0}"
[[ "${force}" == "0" || "${force}" == "1" ]] || die "CPPLET_FORCE=${force}: 0 or 1"
for a in "$@"; do
    case "$a" in
        --bless) mode="bless" ;;
        --cmd)   mode="cmd" ;;
        --force) force=1 ;;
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

kind="$(basename "$(dirname "${input}")")"
suite="$(basename "$(dirname "$(dirname "${input}")")")"   # unit | std
# Anything outside tests/std runs as a unit test (a fixture tree included —
# run-harness-selftest.sh points this runner at tests/harness-fixtures).
[[ "${suite}" != "std" ]] && suite="unit"
# The kind as the target protocol sees it: every std test is `std`.
tkind="${kind}"
[[ "${suite}" == "std" ]] && tkind="std"
default_expected="${input%.in}.expected"
default_exit="${input%.in}.exit"
expected="$(target_file_for "${input}" expected "${tkind}")"
exit_file="$(target_file_for "${input}" exit "${tkind}")"
# Under a target that takes overrides, --bless writes the override files.
if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "${tkind}"; then
    expected="${input%.in}.${TARGET_CANON}.expected"
    exit_file="${input%.in}.${TARGET_CANON}.exit"
    [[ -f "${expected}" ]] || [[ "${mode:-}" == "bless" ]] || expected="${default_expected}"
    [[ -f "${exit_file}" ]] || [[ "${mode:-}" == "bless" ]] || exit_file="${default_exit}"
fi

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
    unit/lir)                         dump_flag="--dump-lir" ;;
    *)
        # `--cmd` prints a command a caller may run or eval
        # (tools/coverage-map.sh): with no mapping there is none, so
        # nothing on stdout and exit 2, as cpplet-test does.
        [[ "${mode}" == "cmd" ]] && die "unknown test kind '${suite}/${kind}' for ${input}"
        # A verdict, as the suite runners give it (#458) — a parked test in
        # an unmapped directory included: the kind is checked first.
        echo "FAIL ${input}"
        echo "  unknown test kind '${kind}': no runner mapping for ${suite}/${kind}"
        exit 1 ;;
esac
[[ -n "${dump_flag}" ]] && is_dump=1

cmd=("${binary}")
tflag="$(target_flag_for "${tkind}")"
[[ -n "${tflag}" ]] && cmd+=("${tflag}")
bflag="$(backend_flag_for "${tkind}")"
[[ -n "${bflag}" ]] && cmd+=("${bflag}")
[[ "${BACKEND}" == "c" && "${mode}" == "bless" ]] \
    && die "--bless takes the interpreter's run: a golden is not written for CPPLET_BACKEND=c"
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

# ---- per-target files and skips (tests/lib/target.sh) ---------------------
# A broken per-target file FAILs before anything runs; then the `.skip`
# rule, the same as the suite runners (and `<name>.<triple>.skip` for the
# selected target).
problems="$(test_file_problems "${input}" "${tkind}")"
if [[ -n "${problems}" && "${mode}" == "run" ]]; then
    echo "${problems}"
    echo "FAIL ${input}"
    exit 1
fi
if [[ "${mode}" == "run" && "${force}" == "0" ]]; then
    if [[ -f "${input%.in}.skip" ]]; then
        echo "SKIP ${input} ($(head -n 1 "${input%.in}.skip"))"
        exit 0
    fi
    treason="$(target_skip_reason "${input}" "${tkind}")"
    if [[ -n "${treason}" ]]; then
        echo "SKIP ${input} (${treason})"
        exit 0
    fi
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
if [[ "${mode}" == "bless" && "${expected}" != "${default_expected}" ]]; then
    # Per-target bless: write an override only where the run differs from
    # the default golden / exit — an identical one is stale by definition.
    # N3: never turn a target run that executed nothing into an override
    # when the default run does execute — a rejection or a trap for this
    # target only (the test would then PASS without running anything). The same rule as cpplet-test's: both read the
    # interpreter's `entered_main` latch — cpplet-test in memory, this
    # runner as the `[enter-main]` line the host writes to its liveness
    # channel (a re-run that grades nothing; `run_entered_main`, #2560).
    # An override is written or removed against the DEFAULT exit code; a
    # malformed one leaves nothing to compare with.
    if [[ ${is_dump} -eq 0 && -f "${default_exit}" ]] \
       && ! exit_value_of "${default_exit}" > /dev/null; then
        echo "run-one: refusing to bless for ${TARGET_CANON} — the default ${default_exit} is malformed (an exit status is decimal digits alone, 0..255); fix it first." >&2
        exit 2
    fi
    if [[ ${is_dump} -eq 0 ]]; then
        if ! run_entered_main "${cmd[@]}"; then
            def_cmd=()
            for w in "${cmd[@]}"; do [[ "${w}" == "--target=${TARGET_CANON}" ]] || def_cmd+=("${w}"); done
            if run_entered_main "${def_cmd[@]}"; then
                echo "run-one: refusing to bless for ${TARGET_CANON} — the default run enters main and this run did not: an override would pin a run that executed nothing." >&2
                exit 2
            fi
        fi
    fi
    def_out="$(mktemp)"
    [[ -f "${default_expected}" ]] && cp "${default_expected}" "${def_out}"
    if cmp -s "${actual_file}" "${def_out}"; then
        if [[ -f "${expected}" ]]; then
            rm "${expected}"
            echo "removed ${expected} (matches the default)"
        else
            echo "output matches the default golden — no ${TARGET_CANON} override"
        fi
    else
        cp "${actual_file}" "${expected}"
        echo "blessed ${expected}"
    fi
    rm -f "${def_out}"
    if [[ ${is_dump} -eq 0 ]]; then
        def_exit=0
        [[ -f "${default_exit}" ]] && def_exit="$(exit_value_of "${default_exit}")"
        if [[ "${actual_exit}" -eq "${def_exit}" ]]; then
            [[ -f "${exit_file}" ]] && rm "${exit_file}" && echo "removed ${exit_file} (matches the default)"
        else
            echo "${actual_exit}" > "${exit_file}"
            echo "blessed ${exit_file} = ${actual_exit}"
        fi
    fi
    exit 0
fi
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
    [[ -f "${exit_file}" ]] && expected_exit="$(exit_value_of "${exit_file}")"
    detail_file="$(mktemp)"
    trap 'rm -f "${actual_file}" "${detail_file}"' EXIT
    {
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
    } > "${detail_file}"
    if [[ -n "${bflag}" ]]; then
        verdict="$(backend_verdict "${input}" "$((1 - fail))" "${expected}" "${actual_file}" "${actual_exit}" "${expected_exit}")"
        case "${verdict}" in
            PASS)  fail=0 ;;
            FAIL)  fail=1 ;;
            STALE) echo "  ${BACKEND_LIST} lists this test as one that differs, and it agrees: remove the line"
                   fail=1 ;;
            *)     echo "${verdict%% *} ${input}  ${verdict#* }"
                   exit 0 ;;
        esac
    fi
    [[ ${fail} -eq 0 ]] || cat "${detail_file}"
fi

if [[ ${fail} -eq 0 ]]; then
    echo "PASS ${input}$(target_override_marker "${input}" "${tkind}")"
else
    echo "FAIL ${input}"
fi
exit ${fail}
