# Per-target test runs for the bash runners (#2300 T7e stage 4): TARGET=<triple>
# and the `<name>.<triple>.expected` / `.exit` / `.skip` files. The linked
# harness (tools/cpplet-test.cpp, `--target=`) implements the same protocol;
# tests/run-harness-selftest.sh pins both.
#
#   TARGET=<triple> tests/run-unit.sh | run-std.sh | run-one.sh
#
# The protocol:
#   * TARGET names a target (an alias is fine); the runner canonicalises it
#     through cpplet itself (`--dump-target`'s first line), so the harness
#     never spells the registry. An unknown triple stops the runner (exit 2).
#   * `--target=<canonical>` is prepended to EVERY cpplet invocation of a
#     test, except the kinds whose `.args` is the whole invocation (`driver/`,
#     `build/`) and `rule_probe/` (not cpplet). Unset TARGET changes nothing.
#   * A test may carry, for a NON-default canonical triple,
#     `<name>.<triple>.expected` and (behavioural kinds) `<name>.<triple>.exit`
#     — under that target they replace the default golden / exit code; each
#     test that passes against one is counted on its own summary line — and
#     `<name>.<triple>.skip`, which skips it for that target only (first line
#     names the blocking issue, as for `.skip`; counted as a skip).
#   * Those files are checked on EVERY run, whatever the target, and a broken
#     one FAILs the test (even a skipped one): an override identical to the
#     default (absent `.expected` ≡ empty, absent `.exit` ≡ 0) is STALE, a
#     per-target skip next to a `.skip` is stale; a suffix that is empty, an
#     alias or no triple, the default triple, a kind that takes no target,
#     and an `.exit` override on a dump kind (which grades no exit code) are
#     all broken.
#   * A test name may not contain '.': it would read as `<name>.<triple>`.
#     A file `<a>.<b>.<ext>` beside a test `<a>.<b>.in` belongs to that test.
#   * Exit codes in `.exit` files are read as DECIMAL (`042` is 42).
#
# Sourced by the runners AFTER CPPLET is set; `target_init` must run once in
# the parent (it exports what the xargs workers need).

# The canonical triple a spelling selects ("" for the default), or failure.
target_canonical() {
    local spelled="$1" out first
    if [[ -n "${spelled}" ]]; then
        out="$("${CPPLET}" --target="${spelled}" --dump-target 2>/dev/null)" || return 1
    else
        out="$("${CPPLET}" --dump-target 2>/dev/null)" || return 1
    fi
    first="${out%%$'\n'*}"
    [[ "${first}" == "// cpplet --dump-target: "* ]] || return 1
    echo "${first#// cpplet --dump-target: }"
}

target_init() {
    DEFAULT_TRIPLE="$(target_canonical "")" || {
        echo "cannot read the default target from ${CPPLET} --dump-target" >&2
        exit 2
    }
    TARGET_CANON=""
    if [[ -n "${TARGET:-}" ]]; then
        TARGET_CANON="$(target_canonical "${TARGET}")" || {
            echo "TARGET=${TARGET}: cpplet knows no such target" >&2
            exit 2
        }
    fi
    export DEFAULT_TRIPLE TARGET_CANON
}

# Does this kind take the target flag (and so per-target files)? `std` is
# what the runners call every std test.
kind_takes_target() {
    case "$1" in
        driver|build|rule_probe) return 1 ;;
        *) return 0 ;;
    esac
}

# Is this kind graded by a golden alone (a dump), not by an exit code?
kind_is_dump() {
    case "$1" in
        tree_interp|multi_input|program|build|driver|std) return 1 ;;
        *) return 0 ;;
    esac
}

# An exit-code file's value, read as decimal ("042" is 42).
exit_value_of() {
    local v
    v="$(tr -d '[:space:]' < "$1")"
    [[ "${v}" =~ ^-?[0-9]+$ ]] || { echo "${v}"; return; }
    if [[ "${v}" == -* ]]; then echo "-$((10#${v#-}))"; else echo "$((10#${v}))"; fi
}

# The flag to prepend for a kind, as zero or one words on stdout.
target_flag_for() {
    if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "$1"; then
        echo "--target=${TARGET_CANON}"
    fi
}

# The golden / exit file a test is graded against: the override for the
# selected target when there is one, else the default. $1 = input .in,
# $2 = expected|exit, $3 = kind.
target_file_for() {
    local base="${1%.in}" ext="$2" kind="$3"
    if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "${kind}" \
       && [[ -f "${base}.${TARGET_CANON}.${ext}" ]] \
       && { [[ "${ext}" != "exit" ]] || ! kind_is_dump "${kind}"; }; then
        echo "${base}.${TARGET_CANON}.${ext}"
    else
        echo "${base}.${ext}"
    fi
}

# The reason a test is skipped for the selected target by its per-target
# `.skip` (nothing when it is not). $1 = input .in, $2 = kind.
target_skip_reason() {
    local base="${1%.in}" kind="$2"
    if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "${kind}" \
       && [[ -f "${base}.${TARGET_CANON}.skip" ]]; then
        echo "[${TARGET_CANON}] $(head -n 1 "${base}.${TARGET_CANON}.skip")"
    fi
}

# Every problem with a test's per-target files, one indented line each
# (nothing when clean). $1 = input .in, $2 = kind.
target_override_problems() {
    local in="$1" kind="$2" base="${1%.in}" f ext suffix canon what stem
    stem="$(basename "${base}")"
    if [[ "${stem}" == *.* ]]; then
        echo "  test name '${stem}' contains a '.': it would collide with the per-target files \`<name>.<triple>.expected/.exit/.skip\`"
    fi
    local saved_nullglob
    saved_nullglob="$(shopt -p nullglob)"
    shopt -s nullglob
    for f in "${base}".*.expected "${base}".*.exit "${base}".*.skip; do
        ext="${f##*.}"
        suffix="${f#"${base}".}"
        suffix="${suffix%."${ext}"}"
        # `<base>.<suffix>.<ext>` beside a test `<base>.<suffix>.in` is that
        # test's own file.
        [[ -n "${suffix}" && "${suffix}" != *.* && -f "${base}.${suffix}.in" ]] && continue
        what="override"
        [[ "${ext}" == "skip" ]] && what="per-target skip"
        if ! kind_takes_target "${kind}"; then
            echo "  ${what} ${f}: the ${kind} kind takes no target (its .args is the whole invocation)"
            continue
        fi
        if [[ -z "${suffix}" ]]; then
            echo "  ${what} ${f}: names no target triple (an empty suffix)"
            continue
        fi
        canon="$(target_canonical "${suffix}")"
        if [[ -z "${canon}" || "${canon}" != "${suffix}" ]]; then
            echo "  ${what} ${f}: '${suffix}' is not a canonical target triple${canon:+ (it names ${canon})}"
            continue
        fi
        if [[ "${canon}" == "${DEFAULT_TRIPLE}" ]]; then
            echo "  ${what} ${f}: names the default target, whose file is ${base}.${ext}"
            continue
        fi
        case "${ext}" in
            skip)
                [[ -f "${base}.skip" ]] \
                    && echo "  stale per-target skip ${f}: the test is already skipped on every target (${base}.skip)"
                ;;
            exit)
                if kind_is_dump "${kind}"; then
                    echo "  override ${f}: a dump kind grades no exit code, so this override asserts nothing"
                    continue
                fi
                local def=0
                [[ -f "${base}.exit" ]] && def="$(exit_value_of "${base}.exit")"
                if [[ "$(exit_value_of "${f}")" == "${def}" ]]; then
                    echo "  stale override ${f}: identical to the default exit code (${def})"
                fi
                ;;
            *)
                if [[ -f "${base}.expected" ]]; then
                    cmp -s "${f}" "${base}.expected" \
                        && echo "  stale override ${f}: identical to ${base}.expected"
                elif [[ ! -s "${f}" ]]; then
                    echo "  stale override ${f}: empty, as the absent default golden already asserts"
                fi
                ;;
        esac
    done
    eval "${saved_nullglob}"
}

# The marker a graded line carries when an override decided it.
target_override_marker() {
    local in="$1" kind="$2" base="${1%.in}"
    if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "${kind}" \
       && { [[ -f "${base}.${TARGET_CANON}.expected" ]] \
            || { ! kind_is_dump "${kind}" && [[ -f "${base}.${TARGET_CANON}.exit" ]]; }; }; then
        echo "  [${TARGET_CANON} override]"
    fi
}

# The words cpplet's driver prints when it refuses to execute for a target
# (src/driver/run.cpp `compilation_supports`): a per-target bless must never
# turn that refusal into an override (N3).
TARGET_EXECUTE_REFUSAL="the executor does not run a program for it yet"
