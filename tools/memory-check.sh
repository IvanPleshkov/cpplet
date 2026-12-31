#!/bin/bash
# memory-check.sh [-j N] [--no-build] [suite directory…]
#
# Does cpplet read memory that is not its own? Runs test suites (tests/unit by default) with a cpplet under the address
# sanitizer (`make asan`). A read of a freed node shows in no other suite: the bytes of a freed block are still there, so the
# answer is right until another library, another allocator or another order of the passes makes it wrong (#3549, #3537).
#
# Fails if a test fails or if the sanitizer has anything to say, also about a test that passes. Prints the places with the
# number of tests that reach each; the reports stay in build-asan/reports. About half an hour for tests/unit with -j 10.
# CPPLET_UNTYPED_STRICT, TIMEOUT (default 600) and the rest of the environment go to the harness as they are.

set -u
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root" || exit 2
jobs=$(nproc) build=1 suites=()
while [ $# -gt 0 ]; do
    case "$1" in
        -j) jobs=${2:?-j needs a number}; shift 2 ;;
        --no-build) build=0; shift ;;
        -*) echo "usage: tools/memory-check.sh [-j N] [--no-build] [suite directory...]" >&2; exit 2 ;;
        *) suites+=("$1"); shift ;;
    esac
done
[ ${#suites[@]} -gt 0 ] || suites=(tests/unit)
if [ "$build" = 1 ]; then make -j"$jobs" asan build/rt/x86_64-unknown-linux-gnu/libcpplet_rt.a || exit 2; fi
[ -x ./cpplet-test-asan ] || { echo "memory-check: no ./cpplet-test-asan (make asan)" >&2; exit 2; }

reports=build-asan/reports
rm -rf "$reports" && mkdir -p "$reports" || exit 2
# The frames of this build are three to five times as large, and some tests nest as deep as cpplet allows.
hard=$(ulimit -H -s)
if [ "$hard" = unlimited ] || [ "$hard" -ge 65536 ]; then ulimit -s 65536; fi
# A report does not end the test, so one run shows every place. Leaks are not the question: a run ends with its process.
export ASAN_OPTIONS="halt_on_error=0:detect_leaks=0:log_path=$root/$reports/r"
export CPPLET="$root/cpplet-asan" PROBE="$root/rule-probe-asan" TIMEOUT="${TIMEOUT:-600}"
red=0
for s in "${suites[@]}"; do ./cpplet-test-asan --suite "$s" -j "$jobs" < /dev/null || red=1; done

python3 -I - "$reports" <<'PY'
import collections, glob, re, sys
places = collections.Counter()
files = glob.glob(sys.argv[1] + '/r.*')
for f in files:
    seen = set()
    for report in open(f, errors='replace').read().split('ERROR: AddressSanitizer: ')[1:]:
        read = re.split('freed by|previously allocated by|allocated by', report)[0]
        frames = [(re.sub(r'\(.*', '', name).split('::')[-1], place)
                  for name, place in re.findall(r'^\s*#\d+ \S+ in (.*?) (?:\S*/)?(src/\S+?:\d+)', read, re.M)
                  if not place.startswith(('src/parser/ast.h', 'src/host_heap'))][:2]
        seen.add((report.split(' ', 1)[0], *(f'{n} ({p})' for n, p in frames)))
    places.update(seen or {('a report without an error', f)})
for place, n in places.most_common():
    print(f'{n:5} ' + ' < '.join(place))
print(f'memory-check: {len(files)} of the processes have a report, {len(places)} places')
sys.exit(1 if files else 0)
PY
[ $? -eq 0 ] && [ "$red" -eq 0 ] || { echo "memory-check: FAILED"; exit 1; }
echo "memory-check: ok"
