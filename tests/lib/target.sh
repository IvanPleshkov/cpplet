# Per-target test runs for the bash runners (#2300 T7e stage 4): CPPLET_TARGET=<triple>
# and the `<name>.<triple>.expected` / `.exit` / `.skip` files. The linked
# harness (tools/cpplet-test.cpp, `--target=`) implements the same protocol;
# tests/run-harness-selftest.sh pins both.
#
#   CPPLET_TARGET=<triple> tests/run-unit.sh | run-std.sh | run-one.sh
#
# (Not `TARGET`: that name is the generic one of make files and cross
# toolchains, and a value left in the environment would silently turn
# every default run into a target run.)
#
# The protocol:
#   * CPPLET_TARGET names a target (an alias is fine); the runner
#     canonicalises it through cpplet itself (`--dump-target`'s first line),
#     so the harness never spells the registry. An unknown triple stops the
#     runner (exit 2). The DEFAULT triple (or an alias of it) is a default
#     run: no flag, no overrides, and `--bless` writes the default files.
#   * `--target=<canonical>` is prepended to EVERY cpplet invocation of a
#     test, except the kinds whose `.args` is the whole invocation (`driver/`,
#     `build/`) and `rule_probe/` (not cpplet). Unset, nothing changes.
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
#   * A test of a kind that takes the target may not name `--target` in its
#     `.args` (before a bare `--` line): the test would pick its own target
#     while being counted for the suite's (#2559). It FAILs on every run.
#   * A test name may not contain '.': it would read as `<name>.<triple>`.
#     A file `<a>.<b>.<ext>` beside a test `<a>.<b>.in` belongs to that test.
#   * An `.exit` file (default or override) holds an exit status as
#     decimal digits alone, surrounding ASCII whitespace (space, \t, \n,
#     \r, \v, \f) aside; leading zeros are allowed (`042`, `0042` are
#     42) and the value is 0..255. Anything else (empty, `4 2`, `+42`,
#     `42 # why`, `256`, a NUL byte, a non-ASCII space or digit) FAILs the
#     test in every runner (`exit_value_of`; cpplet-test's `parse_exit` is
#     the same rule).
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
    if [[ -n "${CPPLET_TARGET:-}" ]]; then
        TARGET_CANON="$(target_canonical "${CPPLET_TARGET}")" || {
            echo "CPPLET_TARGET=${CPPLET_TARGET}: cpplet knows no such target" >&2
            exit 2
        }
        # The default target is a default run (its files are the default
        # ones; an override naming it is refused as broken).
        [[ "${TARGET_CANON}" == "${DEFAULT_TRIPLE}" ]] && TARGET_CANON=""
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

# An exit-code file's value: decimal digits alone, surrounding ASCII
# whitespace trimmed, leading zeros allowed ("0042" is 42), at most 255.
# Anything else prints nothing and fails — `test_file_problems` reports
# it, so no runner ever grades against a guess. A NUL byte fails too:
# `$(< f)` would drop it silently ("4\0 2" would read as "4 2", "4\02" as
# 42). The character classes are spelled out and read under LC_ALL=C, so
# a locale's notion of "space" or "digit" never widens the rule.
exit_value_of() {
    local LC_ALL=C v
    [[ "$(tr -d '\000' < "$1" | wc -c)" -eq "$(wc -c < "$1")" ]] || return 1
    v="$(< "$1")"
    # Trim and check in ONE regex match (linear; the `${v#"${v%%…}"}`
    # trims were quadratic on a long run of whitespace, like the zero
    # strip below).
    local ws=$' \t\n\r\v\f'
    [[ "${v}" =~ ^[${ws}]*([0123456789]+)[${ws}]*$ ]] || return 1
    v="${BASH_REMATCH[1]}"
    # Leading zeros, LINEARLY: a value of 0..255 has at most three
    # significant digits, so everything before the last three must be
    # zeros (one regex match); `10#` reads what remains as decimal. A
    # per-character strip (or a `${v%%[!0]*}` expansion) is quadratic:
    # 33 s on a 100 KB file, outside the per-test TIMEOUT.
    if [[ ${#v} -gt 3 ]]; then
        [[ "${v:0:${#v}-3}" =~ ^0*$ ]] || return 1
        v="${v: -3}"
    fi
    (( 10#${v} <= 255 )) || return 1
    echo "$((10#${v}))"
}

# Did a run ENTER main? $@ = the command. The fact comes through the
# runtime host's LIVENESS CHANNEL (#2560): `CPPLET_LIVENESS_FD=3` names
# descriptor 3, the write end of this function's capture pipe, and the
# host writes ONE line, `[enter-main]`, to it at the exact point
# cpplet-test reads its `entered_main` latch (after global
# initialisation), so both runners ask one fact. The guest cannot write
# that descriptor: its streams are 1 and 2 (sent to /dev/null here, so
# nothing it prints is read), the host hides the variable from its
# `getenv`, and its file API refuses the pipe by IDENTITY whatever path
# it spells (`/dev/fd/3`, `/proc/self/fd/3`, a parent's
# `/proc/<pid>/fd/<m>`) — there is no secret to learn. The stderr line
# `[enter-main]` under CPPLET_TRACE_CALLS is a trace for humans and is
# NOT read: a guest prints it as easily (the #2560 forgery read
# /proc/self/environ for the nonce the old protocol put on stderr). The
# channel's WHOLE content must be that one line.
run_entered_main() {
    local got
    got="$(CPPLET_LIVENESS_FD=3 \
           run_with_timeout "${TIMEOUT:-20}" "$@" 3>&1 >/dev/null 2>&1)"
    [[ "${got}" == "[enter-main]" ]]
}

# Every problem with the SHAPE of a test tree, one indented line each
# (nothing when clean): anything `find` reports (a directory symlink loop,
# `self -> .` or `up -> ..`; a `<name>.in` symlink to itself; an
# unreadable directory) and every `<name>.in` that is not a readable
# regular file (a dangling symlink). A runner FAILs the whole run on any:
# a test the walk cannot read must never just vanish from the count, as
# it did when `find`'s exit status was lost in a pipe. cpplet-test's
# `checked_entries` applies the same rule. $1 = the tree, $2 = the depth
# its tests sit at.
test_tree_problems() {
    local dir="$1" depth="$2" errf listf rc f
    # A missing tree is the "no tests" FAIL the caller reports next.
    [[ -d "${dir}" ]] || return 0
    errf="$(mktemp)"; listf="$(mktemp)"
    find -L "${dir}" -mindepth 1 -maxdepth "${depth}" -name '*.in' -print0 \
        > "${listf}" 2> "${errf}"
    rc=$?
    if [[ ${rc} -ne 0 || -s "${errf}" ]]; then
        sed 's/^/  /' "${errf}"
        [[ -s "${errf}" ]] || echo "  find exited ${rc} under ${dir}"
    fi
    while IFS= read -r -d '' f; do
        [[ -f "${f}" && -r "${f}" ]] \
            || echo "  ${f} is not a readable test file (a dangling symlink, or not a regular file)"
    done < "${listf}"
    rm -f "${errf}" "${listf}"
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

# Every problem with a test's own files — a malformed `.exit`, and the
# per-target files — one indented line each (nothing when clean).
# $1 = input .in, $2 = kind.
test_file_problems() {
    local in="$1" kind="$2" base="${1%.in}" f ext suffix canon what stem
    stem="$(basename "${base}")"
    if [[ "${stem}" == *.* ]]; then
        echo "  test name '${stem}' contains a '.': it would collide with the per-target files \`<name>.<triple>.expected/.exit/.skip\`"
    fi
    # #2559 — a test of a kind that takes the target may not name one in
    # its `.args`: the runner prepends the suite's `--target=` and appends
    # the `.args`, so a test's own `--target=` would decide the target (or,
    # since cpplet refuses a second `--target`, reject the run) while the
    # verdict is counted for the suite's. The cpplet options end at the
    # first bare `--` line (the rest is the guest's argv).
    if kind_takes_target "${kind}" && [[ -f "${base}.args" ]]; then
        local aline
        while IFS= read -r aline || [[ -n "${aline}" ]]; do
            aline="${aline%$'\r'}"
            [[ -z "${aline}" || "${aline}" == \#* ]] && continue
            [[ "${aline}" == "--" ]] && break
            if [[ "${aline}" == "--target" || "${aline}" == --target=* ]]; then
                echo "  ${base}.args names a target ('${aline}'): the runner gives the test the suite's target, so it may not pick its own (a per-target result is a \`<name>.<triple>.expected\`/\`.exit\` override)"
            fi
        done < "${base}.args"
    fi
    local saved_nullglob
    saved_nullglob="$(shopt -p nullglob)"
    shopt -s nullglob
    for f in "${base}.exit" "${base}".*.exit; do
        [[ -f "${f}" ]] || continue
        [[ -f "${f%.exit}.in" && "${f}" != "${base}.exit" ]] && continue
        exit_value_of "${f}" > /dev/null \
            || echo "  malformed exit file ${f}: '$(head -c 40 "${f}" | tr '\n\000' '  ')' — an exit status is decimal digits alone (0..255)"
    done
    for f in "${base}".*.expected "${base}".*.exit "${base}".*.skip; do
        ext="${f##*.}"
        suffix="${f#"${base}".}"
        suffix="${suffix%."${ext}"}"
        # `<owner>.<ext>` beside a test `<owner>.in` is that test's own
        # file, however many dots `<owner>` has (cpplet-test's
        # `dir_index` applies the same rule).
        [[ -f "${f%."${ext}"}.in" ]] && continue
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
                local def=0 ov
                [[ -f "${base}.exit" ]] && def="$(exit_value_of "${base}.exit")"
                ov="$(exit_value_of "${f}")" || continue   # malformed: above
                if [[ "${ov}" == "${def}" ]]; then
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

