#!/usr/bin/env bash
# Asserts the verdicts of tools/diff-fuzz.py with a "compiler" whose defects are
# known (tools/diff_fuzz/fake_cpplet.py: g++ behind cpplet's command line).
# Under a minute; needs python3, g++ and clang++, not cpplet.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
dir="$(mktemp -d)"
trap 'rm -rf "${dir}"' EXIT
mkdir "${dir}/memory"; export FAKE_MEMORY="${dir}/memory"
fails=0
fuzz() { python3 "${here}/diff-fuzz.py" "$@" >"${dir}/out" 2>&1; }
expect() {   # expect <what> <wanted> <got>
    if [[ "$2" == "$3" ]]; then echo "ok    $1"; return; fi
    echo "FAIL  $1: expected '$2', got '$3'"; sed 's/^/      /' "${dir}/out" | tail -15; fails=$((fails + 1))
}
for role in tip base good 1 2 3 4; do
    d="${dir}/${role}"; [[ "${role}" =~ ^[0-9]+$ ]] && d="${dir}/series/${role}-c0ffee${role}"
    mkdir -p "${d}"
    printf '#!/bin/sh\nexec python3 "%s" %s "$@"\n' "${here}/diff_fuzz/fake_cpplet.py" "${role}" >"${d}/cpplet"
    chmod +x "${d}/cpplet"
done
common=(--cache "${dir}/answers.db" --family selftest --reduce-seconds 1 --timeout 10)
verdicts() { python3 -c 'import json,sys; print(" ".join(sorted(f["verdict"] + ("" if f["reduced"] else "(not reduced)") for f in json.load(open(sys.argv[1])))))' "$1/findings.json"; }

fuzz run --tip "${dir}/tip/cpplet" --base "${dir}/base/cpplet" --backend interp,c --count 1 --out "${dir}/r1" "${common[@]}" --reduce-seconds 8
expect "a run with a regression: exit code" 1 $?
expect "one finding per defect, with its verdict" "BACKENDS LOUD LOUD->SILENT REGRESSION REGRESSION REGRESSION SILENT" "$(verdicts "${dir}/r1")"
expect "a check that is wrong only beside another one keeps it" 2 "$(cat $(grep -l 'mark_beside' "${dir}"/r1/*.cpp | grep -v orig) | grep -c 'neighbour = \|()); }')"
expect "a crash is a regression with its message" 1 "$(grep -c '^## REGRESSION: ended by signal' "${dir}/r1/report.md")"
expect "what a compiler refuses, answers differently or stops at is dropped" \
    "3 1 2" "$(for w in 'checks a compiler refuses' 'checks g++ and clang++ answer differently' 'checks that are undefined or stop the program'; do
        sed -n "s/^| ${w} | \([0-9]*\) |$/\1/p" "${dir}/r1/report.md"; done | xargs)"
small="$(grep -l 'mark_regression' "${dir}"/r1/*.cpp | grep -v orig | head -1)"
expect "the reduced program has lost the noise" 0 "$(grep -c 'twice\|A(5)' "${small}")"

fuzz run --tip "${dir}/tip/cpplet" --base "${dir}/base/cpplet" --bisect "${dir}/series" --count 1 --out "${dir}/r2" --save-known "${dir}/known" "${common[@]}"
expect "the first bad binary of a series" 1 "$(grep -c '^# First bad: 3-c0ffee3' "${dir}/r2/report.md")"
fuzz run --tip "${dir}/tip/cpplet" --base "${dir}/base/cpplet" --count 1 --out "${dir}/r3" --known "${dir}/known" "${common[@]}"
expect "known signatures are not reported: exit code" 0 $?
expect "known signatures are not reported" "" "$(verdicts "${dir}/r3")"

fuzz run --tip "${dir}/tip/cpplet" --count 1 --out "${dir}/r4" "${common[@]}"
expect "without a base nothing is a regression: exit code" 0 $?
expect "without a base" "CRASH LOUD SILENT SILENT" "$(verdicts "${dir}/r4")"
fuzz run --tip "${dir}/good/cpplet" --base "${dir}/good/cpplet" --backend interp,c --count 1 --out "${dir}/r5" "${common[@]}"
expect "a right compiler: exit code" 0 $?
expect "a right compiler" "" "$(verdicts "${dir}/r5")"

fuzz run --tip "${dir}/tip/cpplet" --base "${dir}/base/cpplet" --seed 2 --count 1 --out "${dir}/r8" "${common[@]}" --timeout 1.5 --reduce-seconds 1
expect "a hang is a regression: exit code" 1 $?
expect "a hang is a regression with its message" 1 "$(grep -c '^## REGRESSION: timeout' "${dir}/r8/report.md")"

fuzz run --tip "${dir}/nothing/cpplet" --count 1 --out "${dir}/r6" "${common[@]}"
expect "a missing binary" 2 $?
fuzz run --tip /bin/true --count 1 --out "${dir}/r6" "${common[@]}"
expect "a program that is no cpplet" 2 $?
fuzz run --tip "${dir}/good/cpplet" --base "${dir}/nothing/cpplet" --count 1 --out "${dir}/r6" "${common[@]}"
expect "a missing base" 2 $?
fuzz run --tip "${dir}/good/cpplet" --count 0 --out "${dir}/r7" "${common[@]}"
expect "an empty run" 3 $?

fuzz gen --count 2 --seed 5 --out "${dir}/g1"; fuzz gen --count 2 --seed 5 --out "${dir}/g2"
expect "the same seeds give the same programs" "" "$(diff -r "${dir}/g1" "${dir}/g2" 2>&1 | head -3)"
ls "${dir}/g1" | sed 's/-[0-9]*\.cpp$//' | sort -u | xargs -P 8 -I{} python3 "${here}/diff-fuzz.py" gen --family {} --seed 5 --valid \
    --cache "${dir}/answers.db" --out "${dir}/g3" >"${dir}/out" 2>&1
expect "no temporary of a default member initializer that is left to the compilers" 0 \
    "$(for f in "${dir}"/g1/life-*.cpp; do clang++ -std=c++23 -fsyntax-only "${f}" 2>&1; done | grep -c 'using a default member init')"
expect "a class with a deleted special member is not asked whether it is trivial" "00 00 00 01 11" "$(cd "${here}/diff_fuzz" && python3 - "${dir}" <<'END'
import subprocess, sys
from gen_concept import COPYABLE, KEPT, TRIVIAL
classes = {'Ds': '~Ds() = delete;', 'Dc': 'Dc(const Dc&) = delete; Dc() = default;', 'Hd': 'Ds d;', 'Df': 'Df() = delete;', 'Ok': 'int k;'}
text = '#include <cstdio>\n' + KEPT + '\n' + ''.join(f'struct {n} {{ {b} }};\n' for n, b in classes.items()) + 'int main() {\n'
text += ''.join(f'  printf("%d%d ", (int)({TRIVIAL}), (int)({COPYABLE}));\n'.replace('$', n) for n in classes) + '}\n'
exe = sys.argv[1] + '/kept'
subprocess.run(['g++', '-std=c++23', '-w', '-x', 'c++', '-', '-o', exe], input=text, text=True, check=True)
print(subprocess.run([exe], capture_output=True, text=True).stdout.strip())
END
)"
expect "every family makes valid checks" "8 0" "$(grep -c "'checks valid': " "${dir}/out") $(grep -c "'checks valid': 0" "${dir}/out")"

[[ "${fails}" -eq 0 ]] && echo "diff-fuzz-selftest: all as expected" || echo "diff-fuzz-selftest: ${fails} failed"
exit $((fails > 0))
