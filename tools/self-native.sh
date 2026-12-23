#!/bin/bash
# self-native.sh [-o DIR] [step…]
#
# cpplet compiled by cpplet, as a native program (docs/design/codegen.md §9,
# step 6). The steps, all of them by default, in this order:
#
#   emit       cpplet writes the C of all of its own sources (DIR/cpplet.c)
#   cc         the C compiler makes a native program of it (DIR/cpplet)
#   hello      that program compiles and runs a guest program
#   unit       it passes the unit suite (tests/run-unit.sh, default backend)
#              but for the two tests that start a C compiler
#   bootstrap  it writes the C of its own sources: byte for byte the same
#
# DIR is build/self by default. CPPLET_CC names the C compiler (default
# `cc -O1`), JOBS the unit suite's parallel jobs. Every step stops the script
# when it fails.

set -u
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root" || exit 1
dir=build/self
if [ "${1:-}" = -o ]; then dir=$2; shift 2; fi
steps=("$@")
[ ${#steps[@]} -gt 0 ] || steps=(emit cc hello unit bootstrap)
mkdir -p "$dir" || exit 1
dir=$(cd "$dir" && pwd)
rt=build/rt/x86_64-unknown-linux-gnu/libcpplet_rt.a

# src/rt/ is the runtime of generated programs, not part of cpplet.
mapfile -t tus < <(find src -name '*.cpp' -not -path 'src/rt/*' | sort)

emit() {   # emit BINARY OUTPUT
    "$1" --diag-paths --program --emit-c -o "$2" -I std -I src "${tus[@]}" 2> "$2.err" \
        || { tail -n 20 "$2.err"; return 1; }
}
step_emit() { emit ./cpplet "$dir/cpplet.c"; }
step_cc() {
    # The program looks for std/ next to itself.
    ln -sfn "$root/std" "$dir/std"
    ${CPPLET_CC:-cc -O1} -w -o "$dir/cpplet" "$dir/cpplet.c" "$rt" -lstdc++ -lm -pthread
}
step_hello() {
    printf '#include <iostream>\nint main() { std::cout << "hello\\n"; return 42; }\n' > "$dir/hello.cpp"
    local out rc
    out=$("$dir/cpplet" --execute "$dir/hello.cpp"); rc=$?
    [ "$rc" -eq 42 ] && [ "$out" = hello ] || { echo "hello: rc=$rc out=$out"; return 1; }
}
# std/ cannot start a process, so this cpplet has no `--backend=c --execute`.
no_process='driver/backend_c_runs_program.in driver/backend_c_trap_exits_one.in'
step_unit() {
    CPPLET="$dir/cpplet" TIMEOUT="${TIMEOUT:-200}" tests/run-unit.sh > "$dir/unit.out" 2>&1
    grep '^passed: ' "$dir/unit.out" || return 1
    local failed
    failed=$(grep '^FAIL' "$dir/unit.out" | awk '{print $2}' | sort | tr '\n' ' ')
    [ "$failed" = "$no_process " ] || { echo "failed: $failed(expected: $no_process)"; return 1; }
}
step_bootstrap() { emit "$dir/cpplet" "$dir/cpplet-2.c" && cmp "$dir/cpplet.c" "$dir/cpplet-2.c"; }

for s in "${steps[@]}"; do
    case "$s" in emit|cc|hello|unit|bootstrap) ;; *) echo "unknown step: $s" >&2; exit 2 ;; esac
    t0=$(date +%s)
    "step_$s"; rc=$?
    echo "self-native $s: rc=$rc secs=$(($(date +%s) - t0))"
    [ "$rc" -eq 0 ] || exit 1
done
