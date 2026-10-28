#!/usr/bin/env python3
"""target-macro-oracle.py [triple...]   (#2300 T1, docs/design/target-abi.md §3.2)

Checks every macro cpplet predefines against the real compilers, macro by
macro, BY VALUE AND TYPE — the second half of tools/target-oracle.sh (which
runs this script; CI runs that one). For each triple (default: both
descriptions) it reads

    ./cpplet --target=<triple> -std=c++23 --dump-predefined-macros

and writes, per oracle (clang++ --target=<triple>, g++ [-m32]), one file in
which every cpplet macro M becomes a tagged check against the ORACLE's own M:

    #define CPPLET_M <cpplet's body>         // macro:M
    #ifdef M
    static_assert(<M agrees with CPPLET_M>); // macro:M
    #else
    #error absent                            // absent:M
    #endif

"Agrees" by kind of macro: a `*_TYPE__` names the same type (`tgt_same`);
a `*_C_SUFFIX__` gives `1` the same type when pasted; a string literal
(clang's `__INT64_FMTd__ "ld"`) has the same characters; a function-like macro
gives the same value and type at `M(1)`; anything else is an expression of
the same value and the same type — floating constants included, compared
exactly by the oracle's own constant evaluation, which is what makes
cpplet's hex-float spelling (0x1.fffffep+127F) provably equal to the
oracle's decimal one (3.40282346638528859811704183484516925e+38F).

Verdicts, per oracle:
  - a failing `macro:M`     FAIL unless listed below as a divergence;
  - a failing `absent:M`    the oracle does not define M. Known when the
                            OTHER oracle defines M for the same triple
                            (cpplet publishes the union of both spellings —
                            g++'s `__INT64_C(c)` and clang's
                            `__INT64_C_SUFFIX__`); else FAIL unless listed;
  - a macro the oracle defines and cpplet does not publish: FAIL when it is
    in the T1 set (`T1_SET` below), listed report-only otherwise;
  - a listed divergence that no longer fails is STALE — FAIL, so the table
    cannot outlive the reason for an entry (the T0 script's rule).

Env: CPPLET (default ./cpplet), CLANGXX (clang++), GXX (g++).
Exit: 0 every macro agrees or is a documented divergence; 1 otherwise.
"""
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CPPLET = os.environ.get('CPPLET', './cpplet')
CLANGXX = os.environ.get('CLANGXX', 'clang++')
GXX = os.environ.get('GXX', 'g++')
TRIPLES = ['x86_64-unknown-linux-gnu', 'i386-unknown-linux-gnu']

# oracle|triple|tag|reason — `triple` may be `*`; `tag` is macro:M,
# absent:M or missing:M (a T1-set macro deliberately not published).
DIVERGENCES = '''
gcc|*|macro:__STDCPP_DEFAULT_NEW_ALIGNMENT__|g++: plain 16, an int; [cpp.predefined] says size_t: 16UL / 16U (clang)
gcc|*|macro:__cplusplus|g++ 13 -std=c++23: 202100L (not yet the C++23 value)
clang|i386-unknown-linux-gnu|macro:__STDCPP_DEFAULT_NEW_ALIGNMENT__|clang 18: 8U; g++ and glibc >= 2.26 malloc: 16
clang|i386-unknown-linux-gnu|macro:__WCHAR_TYPE__|clang: int; g++/glibc i386: long
clang|i386-unknown-linux-gnu|macro:__WCHAR_MAX__|follows __WCHAR_TYPE__: clang int, g++ long
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST16_TYPE__|clang: short; glibc: long
clang|x86_64-unknown-linux-gnu|macro:__UINT_FAST16_TYPE__|clang: unsigned short; glibc: unsigned long
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST16_MAX__|follows __INT_FAST16_TYPE__
clang|x86_64-unknown-linux-gnu|macro:__UINT_FAST16_MAX__|follows __UINT_FAST16_TYPE__
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST16_WIDTH__|follows __INT_FAST16_TYPE__
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST32_TYPE__|clang: int; glibc: long
clang|x86_64-unknown-linux-gnu|macro:__UINT_FAST32_TYPE__|clang: unsigned int; glibc: unsigned long
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST32_MAX__|follows __INT_FAST32_TYPE__
clang|x86_64-unknown-linux-gnu|macro:__UINT_FAST32_MAX__|follows __UINT_FAST32_TYPE__
clang|x86_64-unknown-linux-gnu|macro:__INT_FAST32_WIDTH__|follows __INT_FAST32_TYPE__
clang|i386-unknown-linux-gnu|macro:__INT_FAST16_TYPE__|clang: short; glibc: int
clang|i386-unknown-linux-gnu|macro:__UINT_FAST16_TYPE__|clang: unsigned short; glibc: unsigned int
clang|i386-unknown-linux-gnu|macro:__INT_FAST16_MAX__|follows __INT_FAST16_TYPE__
clang|i386-unknown-linux-gnu|macro:__UINT_FAST16_MAX__|follows __UINT_FAST16_TYPE__
clang|i386-unknown-linux-gnu|macro:__INT_FAST16_WIDTH__|follows __INT_FAST16_TYPE__
clang|i386-unknown-linux-gnu|macro:__*INT_FAST16_FMT?__|follows __INT_FAST16_TYPE__: clang "h", glibc ""
clang|x86_64-unknown-linux-gnu|macro:__*INT_FAST16_FMT?__|follows __INT_FAST16_TYPE__: clang "h", glibc "l"
clang|x86_64-unknown-linux-gnu|macro:__*INT_FAST32_FMT?__|follows __INT_FAST32_TYPE__: clang "", glibc "l"
*|*|absent:__cpplet__|cpplet's self-identification (like __clang__)
*|*|absent:__STDC_EMBED_NOT_FOUND__|[cpp.embed] result constants; neither oracle implements #embed yet
*|*|absent:__STDC_EMBED_FOUND__|[cpp.embed] result constants; neither oracle implements #embed yet
*|*|absent:__STDC_EMBED_EMPTY__|[cpp.embed] result constants; neither oracle implements #embed yet
'''

# The macros T1 must publish (the issue's list): one the oracle defines
# and cpplet does not is a FAIL, not a report.
T1_SET = [re.compile('^(' + p + ')$') for p in [
    r'__SIZEOF_(SHORT|INT|LONG|LONG_LONG|POINTER|FLOAT|DOUBLE|LONG_DOUBLE|SIZE_T|PTRDIFF_T|WCHAR_T|WINT_T|INT128)__',
    r'__CHAR_BIT__', r'_?_LP64(__)?', r'_?_ILP32(__)?',
    r'__x86_64(__)?', r'__amd64(__)?', r'__i386(__)?', r'__i686(__)?',
    r'__linux(__)?', r'__gnu_linux__', r'__unix(__)?', r'__ELF__',
    r'__BYTE_ORDER__', r'__ORDER_(LITTLE|BIG|PDP)_ENDIAN__', r'__CHAR_UNSIGNED__',
    r'__(SIZE|PTRDIFF|INTPTR|UINTPTR|INTMAX|UINTMAX|WCHAR|WINT|CHAR16|CHAR32)_TYPE__',
    r'__U?INT(8|16|32|64)_TYPE__', r'__U?INT_(LEAST|FAST)(8|16|32|64)_TYPE__',
    r'__(SCHAR|SHRT|INT|LONG|LONG_LONG|WCHAR|WINT|PTRDIFF|SIZE|INTMAX|UINTMAX|INTPTR|UINTPTR)_(MAX|MIN)__',
    r'__U?INT(8|16|32|64)_MAX__', r'__U?INT_(LEAST|FAST)(8|16|32|64)_MAX__',
    r'__(SCHAR|SHRT|INT|LONG|LONG_LONG|LLONG|WCHAR|WINT|PTRDIFF|SIZE|INTMAX|UINTMAX|INTPTR|UINTPTR|POINTER|SIG_ATOMIC)_WIDTH__',
    r'__INT_(LEAST|FAST)(8|16|32|64)_WIDTH__',
    r'__U?INT(8|16|32|64|MAX)_C(_SUFFIX__)?',
    r'__(FLT|DBL|LDBL)_(MANT_DIG|DIG|EPSILON|MAX|MIN|DENORM_MIN|MAX_EXP|MIN_EXP|MAX_10_EXP|MIN_10_EXP|HAS_INFINITY|HAS_QUIET_NAN|HAS_DENORM|DECIMAL_DIG)__',
    r'__FLT_EVAL_METHOD__', r'__FLT_RADIX__', r'__DECIMAL_DIG__',
    r'__STDCPP_DEFAULT_NEW_ALIGNMENT__', r'__BIGGEST_ALIGNMENT__', r'__GCC_ATOMIC_\w+_LOCK_FREE',
]]

DEFINE = re.compile(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?(?: (.*))?$')


def parse_dm(text):
    """-dM -E output -> {name: (params or None, body)}."""
    macros = {}
    for line in text.splitlines():
        m = DEFINE.match(line)
        if m:
            macros[m.group(1)] = (m.group(2), m.group(3) or '')
    return macros


def divergences():
    out = []
    for line in DIVERGENCES.strip().splitlines():
        oracle, triple, tag, reason = line.split('|', 3)
        out.append((oracle, triple, tag, reason))
    return out


def divergence(oracle, triple, tag):
    for o, t, g, reason in divergences():
        if fnmatch.fnmatchcase(oracle, o) and fnmatch.fnmatchcase(triple, t) \
                and fnmatch.fnmatchcase(tag, g):
            return reason
    return None


def check_file(macros):
    lines = [
        '// target-macro-oracle.py: every cpplet macro against the oracle\'s own.',
        'template <class A, class B> struct tgt_same { static constexpr bool value = false; };',
        'template <class A> struct tgt_same<A, A> { static constexpr bool value = true; };',
        '#define TGT_CAT2(a, b) a##b',
        '#define TGT_CAT(a, b) TGT_CAT2(a, b)',
        'constexpr bool tgt_streq(const char* a, const char* b) {',
        '    while (*a != 0 && *a == *b) { ++a; ++b; }',
        '    return *a == *b;',
        '}',
    ]
    for name in sorted(macros):
        params, body = macros[name]
        mine = 'CPPLET_' + name
        tag = '// macro:' + name
        lines.append('#define %s%s %s %s' % (mine, params or '', body, tag))
        if params is not None:
            cond = '(%s(1)) == (%s(1)) && tgt_same<decltype(%s(1)), decltype(%s(1))>::value' % (
                name, mine, name, mine)
        elif name.endswith('_TYPE__'):
            cond = 'tgt_same<%s, %s>::value' % (name, mine)
        elif body.startswith('"'):
            cond = 'tgt_streq(%s, %s)' % (name, mine)
        elif name.endswith('_C_SUFFIX__'):
            cond = 'tgt_same<decltype(TGT_CAT(1, %s)), decltype(TGT_CAT(1, %s))>::value' % (
                name, mine)
        else:
            cond = '(%s) == (%s) && tgt_same<decltype(%s), decltype(%s)>::value' % (
                name, mine, name, mine)
        lines.append('#ifdef ' + name)
        lines.append('static_assert(%s, "%s"); %s' % (cond, name, tag))
        lines.append('#else')
        lines.append('#error absent // absent:' + name)
        lines.append('#endif')
    return '\n'.join(lines) + '\n'


def failing_tags(log, path, source_lines):
    """Tags of the lines the compiler reports an error on; None = an
    error it cannot attribute (outside the file, or untagged)."""
    tags, stray = set(), []
    for e in log.splitlines():
        m = re.match(r'^(.*?):(\d+):(\d+:)? (fatal )?error:', e)
        if not m:
            continue
        if m.group(1) != path:
            stray.append(e)
            continue
        line = source_lines[int(m.group(2)) - 1]
        t = re.search(r'// ((?:macro|absent):\S+)$', line)
        if t:
            tags.add(t.group(1))
        else:
            stray.append(e)
    return tags, stray


def oracle_argv(oracle, triple):
    if oracle == 'clang':
        return [CLANGXX, '--target=' + triple]
    return [GXX] + (['-m32'] if triple.startswith('i386') else [])


def in_t1_set(name):
    return any(p.match(name) for p in T1_SET)


def main(argv):
    os.chdir(ROOT)
    triples = argv or TRIPLES
    status = 0
    tmp = tempfile.mkdtemp(prefix='target-macro-oracle.')
    try:
        for triple in triples:
            r = subprocess.run([CPPLET, '--target=' + triple, '-std=c++23',
                                '--dump-predefined-macros'], capture_output=True, text=True)
            if r.returncode != 0:
                print('%s: FAIL — cpplet --dump-predefined-macros:\n  %s' % (triple, r.stderr))
                status = 1
                continue
            mine = parse_dm(r.stdout)
            print('%s: %d macros published' % (triple, len(mine)))
            oracle_sets = {}
            for oracle in ('clang', 'gcc'):
                argv0 = oracle_argv(oracle, triple)
                if shutil.which(argv0[0]) is None:
                    print('  %s: FAIL — compiler %r not found (prerequisite)' % (oracle, argv0[0]))
                    status = 1
                    continue
                dm = subprocess.run(argv0 + ['-std=c++23', '-dM', '-E', '-x', 'c++', '/dev/null'],
                                    capture_output=True, text=True)
                oracle_sets[oracle] = parse_dm(dm.stdout)
            for oracle in ('clang', 'gcc'):
                if oracle not in oracle_sets:
                    continue
                other = oracle_sets.get('gcc' if oracle == 'clang' else 'clang', {})
                path = os.path.join(tmp, '%s-%s.cpp' % (oracle, triple))
                text = check_file(mine)
                with open(path, 'w') as f:
                    f.write(text)
                r = subprocess.run(oracle_argv(oracle, triple)
                                   + ['-std=c++23', '-fsyntax-only', '-ferror-limit=0'
                                      if oracle == 'clang' else '-fmax-errors=0', path],
                                   capture_output=True, text=True)
                tags, stray = failing_tags(r.stderr, path, text.splitlines())
                bad, known, other_spelling = 0, 0, []
                for e in stray:
                    print('  %s: FAIL — unattributable error: %s' % (oracle, e))
                    bad += 1
                if r.returncode != 0 and not tags and not stray:
                    print('  %s: FAIL — compiler exited %d with no error line' % (oracle, r.returncode))
                    bad += 1
                for tag in sorted(tags):
                    kind, name = tag.split(':', 1)
                    reason = divergence(oracle, triple, tag)
                    if reason is not None:
                        print('  %s: known divergence %s — %s' % (oracle, tag, reason))
                        known += 1
                    elif kind == 'absent' and name in other:
                        other_spelling.append(name)
                    else:
                        what = 'cpplet publishes it, %s does not define it' % oracle \
                            if kind == 'absent' else 'value or type differs'
                        print('  %s: FAIL %s — %s' % (oracle, tag, what))
                        print('      cpplet: #define %s%s %s' % (name, mine[name][0] or '', mine[name][1]))
                        if name in oracle_sets[oracle]:
                            o = oracle_sets[oracle][name]
                            print('      %s: #define %s%s %s' % (oracle, name, o[0] or '', o[1]))
                        bad += 1
                # Stale entries: listed for this oracle and triple, not failing.
                for o, t, g, reason in divergences():
                    if not (fnmatch.fnmatchcase(oracle, o) and fnmatch.fnmatchcase(triple, t)):
                        continue
                    kind, name = g.split(':', 1)
                    if kind == 'missing':
                        if name in mine or name not in oracle_sets[oracle]:
                            print('  %s: FAIL — STALE divergence entry %s' % (oracle, g))
                            bad += 1
                        continue
                    # An entry may be a glob; it is stale when it names a
                    # published macro and none of its tags fails.
                    applies = any(fnmatch.fnmatchcase(m, name) for m in mine)
                    fails = any(fnmatch.fnmatchcase(t, g) for t in tags)
                    if applies and not fails:
                        print('  %s: FAIL — STALE divergence entry %s (it holds now)' % (oracle, g))
                        bad += 1
                # The oracle's macros cpplet does not publish.
                missing = sorted(n for n in oracle_sets[oracle] if n not in mine)
                report, features = [], 0
                for name in missing:
                    if in_t1_set(name):
                        reason = divergence(oracle, triple, 'missing:' + name)
                        if reason is not None:
                            print('  %s: known divergence missing:%s — %s' % (oracle, name, reason))
                            known += 1
                        else:
                            print('  %s: FAIL missing:%s — a T1 macro cpplet does not publish (%s: %s)'
                                  % (oracle, name, oracle, oracle_sets[oracle][name][1]))
                            bad += 1
                    elif name.startswith('__cpp_'):
                        features += 1
                    else:
                        report.append(name)
                if other_spelling:
                    print('  %s: %d macro(s) spelled after the other oracle only: %s'
                          % (oracle, len(other_spelling), ' '.join(other_spelling)))
                print('  %s: %d macro(s) outside the T1 set not published (report-only), '
                      'plus %d __cpp_* feature-test macros:' % (oracle, len(report), features))
                for i in range(0, len(report), 6):
                    print('      ' + ' '.join(report[i:i + 6]))
                checked = len(mine)
                if bad == 0:
                    print('  %s: ok — %d macros checked by value and type, %d known divergence(s)'
                          % (oracle, checked, known))
                else:
                    status = 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
