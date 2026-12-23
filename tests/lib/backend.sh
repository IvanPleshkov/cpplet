# Shared by the bash runners: the behavioural tests as generated C
# (`CPPLET_BACKEND=c`, docs/design/codegen.md §8), against the goldens of the
# interpreter. cpplet-test's `--backend=c` implements the same rules in C++;
# run-harness-selftest.sh holds the two together.
#
# Three outcomes besides PASS and FAIL's usual meaning:
#   TODO  the generator does not support something the program uses yet;
#   DIFF  the test is on tests/backend-c.txt, with its reason, and differs;
#   a listed test that agrees is a FAIL: its line is stale (for the default
#   target; another one may lack what makes it differ). A line for
#   `<test>.in@<triple>` is read only in a run for that target. One for
#   `<test>.in?` is a DIFF either way: the outcome depends on chance.

backend_init() {
    BACKEND="${CPPLET_BACKEND:-interp}"
    BACKEND_LIST="${CPPLET_BACKEND_LIST:-tests/backend-c.txt}"
    case "${BACKEND}" in
        interp|c) ;;
        *) echo "CPPLET_BACKEND=${BACKEND}: interp or c" >&2; exit 2 ;;
    esac
    export BACKEND BACKEND_LIST
    # For the generated programs: memory from the allocator starts as garbage,
    # and a test may leak.
    if [[ "${BACKEND}" == "c" ]]; then
        export MALLOC_PERTURB_="${MALLOC_PERTURB_:-165}" ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"
    fi
}

# The kinds that execute a program through `--execute`. $1 = kind.
kind_takes_backend() {
    case "$1" in
        tree_interp|multi_input|program|std) return 0 ;;
        *) return 1 ;;
    esac
}

backend_flag_for() {
    if [[ "${BACKEND}" == "c" ]] && kind_takes_backend "$1"; then echo "--backend=c"; fi
}

# The reason $1 (a test's path) is listed as differing, or nothing.
backend_listed_reason() {
    local first rest
    while read -r first rest; do
        [[ "${first}" == "$1" ]] && { echo "${rest}"; return; }
        [[ "${first}" == "$1?" ]] && { echo "?${rest}"; return; }
        [[ -n "${TARGET_CANON}" && "${first}" == "$1@${TARGET_CANON}" ]] && { echo "@${rest}"; return; }
    done < "${BACKEND_LIST}"
}

# Did both backends end the program at the same point of its output? The
# golden has the interpreter's words ("cpplet: cps-interp: …", a backtrace),
# the generated program its own. $1 = golden, $2 = actual output.
backend_trap_agrees() {
    local line
    line="$(grep -n -m 1 '^cpplet: cps-interp: ' "$1" | cut -d : -f 1)"
    [[ -n "${line}" ]] || return 1
    cmp -s <(head -n $((line - 1)) "$1") <(head -n $((line - 1)) "$2") || return 1
    line="$(tail -n +"${line}" "$2")"
    [[ "${line}" == "cpplet: "* ]] || return 1
    [[ "${line}" != *"the generated program was ended by signal"* \
       && "${line}" != *"cannot start the generated program"* ]]
}

# Prints the verdict of a run under `--backend=c`: PASS, FAIL, `TODO <why>`,
# `DIFF <reason>` or `STALE`. $1 = input, $2 = 1 when output and exit code
# match, $3 = golden (may be absent), $4 = output, $5 = exit code, $6 =
# expected exit code.
backend_verdict() {
    local ok="$2" todo reason
    todo="$(grep -m 1 'the code generator does not support ' "$4")"
    if [[ -n "${todo}" ]]; then echo "TODO ${todo}"; return; fi
    if [[ "${ok}" -eq 0 && "$5" -ne 0 && "$5" == "$6" && -f "$3" ]] && backend_trap_agrees "$3" "$4"; then
        ok=1
    fi
    reason="$(backend_listed_reason "${1#./}")"
    if [[ -n "${reason}" ]]; then
        # ("@": listed for this target alone, so it must differ here)
        # (another target may not have what makes it differ: padding, say)
        # ("?": differs or not by chance)
        if [[ "${ok}" -eq 0 || "${reason}" == \?* ]]; then echo "DIFF ${reason#[@?]}"
        elif [[ -n "${TARGET_CANON}" && "${reason}" != @* ]]; then echo "PASS"
        else echo "STALE"; fi
    elif [[ "${ok}" -eq 1 ]]; then echo "PASS"
    else echo "FAIL"; fi
}

# The suite's extra summary lines, and its pinned minimum. $1 = suite
# directory, $2 = tests passed, $3 = TODO count, $4 = DIFF count.
backend_summary() {
    [[ "${BACKEND}" == "c" ]] || return 0
    echo "backend c: $3 not supported yet, $4 known differences (${BACKEND_LIST})"
    local mark dir least suite="${1%/}${TARGET_CANON:+@${TARGET_CANON}}"
    while read -r mark dir least; do
        if [[ "${mark}" == "@passed" && "${dir}" == "${suite}" && "$2" -lt "${least}" ]]; then
            echo "FAIL: $2 tests pass, ${BACKEND_LIST} pins ${least}: a test that passed no longer does"
            return 1
        fi
    done < "${BACKEND_LIST}"
    return 0
}
