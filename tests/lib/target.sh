# Per-target test runs for the bash runners (#2300 T7e stage 4): TARGET=<triple>
# and the `<name>.<triple>.expected` / `<name>.<triple>.exit` overrides.
# The linked harness (tools/cpplet-test.cpp, `--target=`) implements the same
# protocol; tests/run-harness-selftest.sh pins both.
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
#   * A test may carry `<name>.<triple>.expected` and/or `<name>.<triple>.exit`
#     for a NON-default canonical triple: under that target they replace the
#     default golden / exit code. Each test graded against one is counted, and
#     the summary prints that count on its own line when TARGET is set.
#   * An override is checked on EVERY run, whatever the target: one that is
#     identical to the default (absent `.expected` ≡ empty, absent `.exit` ≡
#     0) is STALE and FAILs the test; so does one whose suffix is not a
#     canonical triple (an alias, a typo), one for the default triple (the
#     default golden IS that), and one on a kind that takes no target.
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

# Does this kind take the target flag (and so per-target overrides)?
kind_takes_target() {
    case "$1" in
        driver|build|rule_probe) return 1 ;;
        *) return 0 ;;
    esac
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
       && [[ -f "${base}.${TARGET_CANON}.${ext}" ]]; then
        echo "${base}.${TARGET_CANON}.${ext}"
    else
        echo "${base}.${ext}"
    fi
}

# Every override problem of a test, one indented line each (nothing when
# clean). $1 = input .in, $2 = kind.
target_override_problems() {
    local in="$1" kind="$2" base="${1%.in}" f ext suffix canon def
    local saved_nullglob
    saved_nullglob="$(shopt -p nullglob)"
    shopt -s nullglob
    for f in "${base}".*.expected "${base}".*.exit; do
        ext="${f##*.}"
        suffix="${f#"${base}".}"
        suffix="${suffix%."${ext}"}"
        if ! kind_takes_target "${kind}"; then
            echo "  override ${f}: the ${kind} kind takes no target (its .args is the whole invocation)"
            continue
        fi
        canon="$(target_canonical "${suffix}")"
        if [[ -z "${canon}" || "${canon}" != "${suffix}" ]]; then
            echo "  override ${f}: '${suffix}' is not a canonical target triple${canon:+ (it names ${canon})}"
            continue
        fi
        if [[ "${canon}" == "${DEFAULT_TRIPLE}" ]]; then
            echo "  override ${f}: names the default target, whose golden is ${base}.${ext}"
            continue
        fi
        if [[ "${ext}" == "exit" ]]; then
            def=0
            [[ -f "${base}.exit" ]] && def="$(cat "${base}.exit")"
            if [[ "$(cat "${f}")" -eq "${def}" ]] 2>/dev/null; then
                echo "  stale override ${f}: identical to the default exit code (${def})"
            fi
        else
            if [[ -f "${base}.expected" ]]; then
                cmp -s "${f}" "${base}.expected" \
                    && echo "  stale override ${f}: identical to ${base}.expected"
            elif [[ ! -s "${f}" ]]; then
                echo "  stale override ${f}: empty, as the absent default golden already asserts"
            fi
        fi
    done
    eval "${saved_nullglob}"
}

# The marker a graded line carries when an override decided it.
target_override_marker() {
    local in="$1" kind="$2" base="${1%.in}"
    if [[ -n "${TARGET_CANON}" ]] && kind_takes_target "${kind}" \
       && { [[ -f "${base}.${TARGET_CANON}.expected" ]] \
            || [[ -f "${base}.${TARGET_CANON}.exit" ]]; }; then
        echo "  [${TARGET_CANON} override]"
    fi
}
