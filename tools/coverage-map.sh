#!/usr/bin/env bash
#
# Build the test-selection coverage map (#981): which tests execute which
# src/ lines.
#
#   make coverage                       # once -- builds cpplet-cov + rule-probe-cov
#   tools/coverage-map.sh [-j N] [dir…] # ~20 min for both suites at -j4
#
# Default suite dirs: tests/unit tests/std. A dir may be a suite root
# (tests/unit) or one kind (tests/std/vector).
#
# For every test it asks `tests/run-one.sh <test> --cmd` for the exact
# command -- that script is the ONE source of truth for the kind -> flags
# table, and re-encoding it here is how the two would drift -- then swaps in
# the instrumented binaries via the CPPLET / PROBE env vars run-one.sh
# already honours, runs it under LLVM_PROFILE_FILE, and exports the executed
# lines with llvm-cov.
#
# Output: run/cov/map.pickle (see tools/coverage-map-build.py for the exact
# schema) and run/cov/map.log. Raw .profraw/.profdata are deleted as they
# are consumed; peak temp use is bounded by -j.
#
# Portability: macOS and Linux. clang only (the profile flags are clang
# spellings); llvm-profdata/llvm-cov are looked up in $LLVM_BIN, then $PATH,
# then via `xcrun`. They must be the SAME LLVM as the clang that built
# cpplet-cov, or the raw profiles fail to merge with a version error.

set -u -o pipefail

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
cd "${REPO_ROOT}"

die() { echo "coverage-map: $*" >&2; exit 2; }

JOBS=4
DIRS=()
OUT="run/cov/map.pickle"
while [[ $# -gt 0 ]]; do
    case "$1" in
        -j) JOBS="$2"; shift 2 ;;
        -j*) JOBS="${1#-j}"; shift ;;
        -o) OUT="$2"; shift 2 ;;
        -h|--help) sed -n '3,26p' "$0" | sed 's/^# \?//'; exit 0 ;;
        -*) die "unknown option $1" ;;
        *) DIRS+=("$1"); shift ;;
    esac
done
[[ ${#DIRS[@]} -gt 0 ]] || DIRS=(tests/unit tests/std)

[[ -x ./cpplet-cov ]] || die "./cpplet-cov missing -- run \`make coverage\` first"
[[ -x ./rule-probe-cov ]] || die "./rule-probe-cov missing -- run \`make coverage\` first"

# ---- provenance: the binary must be THIS commit -----------------------------
# A map's line numbers only mean anything in the coordinates of the commit
# the instrumented binary was built from. `git pull` between `make coverage`
# and this script leaves no other trace, and the resulting map is wrong in a
# way nothing downstream can detect -- so refuse rather than warn.
STAMP_FILE="build-cov/commit.txt"
[[ -f "${STAMP_FILE}" ]] || die "build-cov/commit.txt missing -- \
re-run \`make coverage\` (it stamps the commit the binary was built from)"
BIN_COMMIT="$(cat "${STAMP_FILE}")"
HEAD_COMMIT="$(git rev-parse HEAD)"
if [[ "${BIN_COMMIT}" == *-dirty ]]; then
    HEAD_STAMP="${HEAD_COMMIT}-dirty"
else
    HEAD_STAMP="${HEAD_COMMIT}"
fi
if [[ "${BIN_COMMIT%-dirty}" != "${HEAD_COMMIT}" ]]; then
    die "cpplet-cov was built from ${BIN_COMMIT} but HEAD is ${HEAD_COMMIT} \
-- re-run \`make coverage\` before mapping (a map from a stale binary reports \
line numbers of the wrong tree)"
fi
if [[ "${BIN_COMMIT}" == *-dirty ]]; then
    echo "coverage-map: NOTE: the binary is stamped -dirty; the map matches no commit" >&2
fi

# ---- locate the LLVM tools -------------------------------------------------
find_llvm() {
    local tool="$1"
    if [[ -n "${LLVM_BIN:-}" && -x "${LLVM_BIN}/${tool}" ]]; then
        echo "${LLVM_BIN}/${tool}"; return 0
    fi
    local p
    p="$(command -v "${tool}" 2>/dev/null)" && { echo "${p}"; return 0; }
    if command -v xcrun >/dev/null 2>&1; then
        p="$(xcrun --find "${tool}" 2>/dev/null)" && { echo "${p}"; return 0; }
    fi
    return 1
}
PROFDATA="$(find_llvm llvm-profdata)" || die "llvm-profdata not found (set \$LLVM_BIN)"
LLVMCOV="$(find_llvm llvm-cov)"      || die "llvm-cov not found (set \$LLVM_BIN)"

TIMEOUT_S="${TIMEOUT:-90}"   # instrumented runs are ~1.8x slower than plain
COMMIT="$(git rev-parse HEAD)"
mkdir -p "$(dirname "${OUT}")"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/cpplet-cov.XXXXXX")"
trap 'rm -rf "${WORK}"' EXIT
mkdir -p "${WORK}/lines"

# ---- discover tests --------------------------------------------------------
# Mirrors cpplet-test's `discover`: a dir holding .in files directly is one
# kind, otherwise every subdirectory is a kind.
TESTS_FILE="${WORK}/tests.txt"
: > "${TESTS_FILE}"
for d in "${DIRS[@]}"; do
    [[ -d "$d" ]] || die "not a directory: $d"
    find "$d" -mindepth 1 -maxdepth 2 -name '*.in' | sort >> "${TESTS_FILE}"
done
TOTAL=$(wc -l < "${TESTS_FILE}" | tr -d ' ')
[[ ${TOTAL} -gt 0 ]] || die "no .in files under ${DIRS[*]}"

echo "coverage-map: ${TOTAL} tests, -j${JOBS}, commit ${COMMIT:0:8}"
echo "coverage-map: profdata=${PROFDATA}"
START=$(date +%s)

# ---- per-test worker -------------------------------------------------------
# Writes ${WORK}/lines/<slug>.cov, a compact executed-line list:
#     SF:<repo-relative path>
#     <line> <line> …
# and ${WORK}/lines/<slug>.status = ok | skip:<reason> | timeout | error:<n>.
export WORK PROFDATA LLVMCOV TIMEOUT_S REPO_ROOT
cat > "${WORK}/worker.sh" <<'WORKER'
#!/usr/bin/env bash
set -u -o pipefail
t="$1"
slug="${t//\//__}"
# `%p` = the writing process's pid. Several kinds spawn a child (`build`
# drives a whole project, `driver` re-enters the real binary), and without
# %p the last process to exit silently overwrites the parent's profile --
# the map would then attribute the parent's lines to nobody.
raw_pat="${WORK}/${slug}-%p.profraw"
pdata="${WORK}/${slug}.profdata"
out="${WORK}/lines/${slug}.cov"
st="${WORK}/lines/${slug}.status"

base="${t%.in}"
if [[ -f "${base}.skip" ]]; then
    printf 'skip:%s\n' "$(head -1 "${base}.skip")" > "${st}"
    : > "${out}"; exit 0
fi

# The ONE source of truth for kind -> flags. CPPLET/PROBE swap in the
# instrumented binaries without duplicating the table.
cmdline="$(CPPLET="${REPO_ROOT}/cpplet-cov" PROBE="${REPO_ROOT}/rule-probe-cov" \
           tests/run-one.sh "$t" --cmd 2>/dev/null)"
if [[ -z "${cmdline}" ]]; then
    echo "error:nocmd" > "${st}"; : > "${out}"; exit 0
fi

source "${REPO_ROOT}/tests/lib/timeout.sh"
eval "cmd=(${cmdline})"
LLVM_PROFILE_FILE="${raw_pat}" run_with_timeout "${TIMEOUT_S}" "${cmd[@]}" >/dev/null 2>&1
rc=$?
# One profile per process thanks to %p; merge them all into this test's.
raws=("${WORK}/${slug}"-*.profraw)
if [[ ${rc} -eq 124 ]]; then
    echo "timeout" > "${st}"; : > "${out}"; rm -f "${raws[@]}"; exit 0
fi
if [[ ! -e "${raws[0]}" ]]; then
    # No profile: a crash before the atexit writer runs, or a command that
    # never reached main (a bad argv is still a run, so this is rare).
    echo "error:noprofile" > "${st}"; : > "${out}"; exit 0
fi

"${PROFDATA}" merge -sparse -o "${pdata}" "${raws[@]}" 2>/dev/null || {
    echo "error:profdata" > "${st}"; : > "${out}"
    rm -f "${raws[@]}" "${pdata}"; exit 0; }
rm -f "${raws[@]}"

# lcov, executed lines only, collapsed to `SF:` + one space-separated line
# list per file. -skip-expansions/-skip-branches cut the export in half.
"${LLVMCOV}" export -format=lcov -instr-profile="${pdata}" \
    -skip-expansions -skip-branches "${REPO_ROOT}/cpplet-cov" 2>/dev/null \
  | awk -v root="${REPO_ROOT}/" '
      /^SF:/ {
        f = substr($0, 4)
        sub("^" root, "", f)
        keep = (f ~ /^src\//)
        if (keep) { printf("%s%s\n", (started ? "\n" : ""), "SF:" f); started=1; n=0 }
        next
      }
      /^DA:/ && keep {
        split(substr($0, 4), a, ",")
        if (a[2] != "0") { printf("%s%s", (n++ ? " " : ""), a[1]) }
      }
      END { if (started) printf("\n") }
    ' > "${out}"
rm -f "${pdata}"
echo ok > "${st}"
WORKER
chmod +x "${WORK}/worker.sh"

# xargs -P: portable on macOS and Linux; -n1 so one test per invocation.
DONE_FILE="${WORK}/done"
( xargs -P "${JOBS}" -n 1 "${WORK}/worker.sh" < "${TESTS_FILE}" ; echo $? > "${DONE_FILE}" ) &
XPID=$!
while kill -0 "${XPID}" 2>/dev/null; do
    n=$(ls "${WORK}/lines" 2>/dev/null | grep -c '\.status$' || true)
    printf '\r  %s/%s' "${n}" "${TOTAL}"
    sleep 5
done
wait "${XPID}" 2>/dev/null || true
printf '\r  %s/%s\n' "${TOTAL}" "${TOTAL}"

RUN_END=$(date +%s)
echo "coverage-map: profiles collected in $((RUN_END - START))s; building map"

python3 tools/coverage-map-build.py \
    --work "${WORK}" --tests "${TESTS_FILE}" --commit "${COMMIT}" \
    --binary-commit "${BIN_COMMIT}" --out "${OUT}" \
    | tee "run/cov/map.log"
rc=${PIPESTATUS[0]}
END=$(date +%s)
echo "coverage-map: total $((END - START))s -> ${OUT}"
exit "${rc}"
