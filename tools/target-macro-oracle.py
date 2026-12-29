#!/usr/bin/env python3
"""target-macro-oracle.py [triple...]   (#2300 T1, docs/design/target-abi.md §3.2)

Checks every macro cpplet predefines against the real compilers, macro by
macro, BY VALUE AND TYPE — the second half of tools/target-oracle.sh (which
runs this script; CI runs that one). For each triple (default: both
descriptions) it reads

    ./cpplet --target=<triple> -std=c++23 --dump-predefined-macros

and writes, per oracle (clang++ --target=<triple>, the triple's g++ from
tools/target-oracles.txt), one file in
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
  - a failing `absent:M`    the oracle does not define M. Known only when
                            the OTHER oracle defines M for the same triple
                            AND its `macro:M` check PASSED (cpplet publishes
                            the union of both spellings — g++'s
                            `__INT64_C(c)`, clang's `__INT64_C_SUFFIX__`);
                            a macro the other oracle disagrees on is never
                            accepted that way — FAIL unless listed;
  - every `__X_FMTy__` is also checked MECHANICALLY against cpplet's own
    `__X_TYPE__` by each oracle's format checker (`-Werror=format` on
    `scanf("%" __X_FMTy__, &v)` on a `__X_TYPE__ v`, exact for the length
    modifier): a `fmt:M` failure is always a FAIL;
  - a macro the oracle defines and cpplet does not publish: FAIL when it is
    in the T1 set (`T1_SET` below) unless listed as `missing:M`, listed
    report-only otherwise;
  - a listed divergence that no longer fails is STALE — FAIL, so the table
    cannot outlive the reason for an entry (the T0 script's rule). A glob
    entry is checked PER MEMBER: every published macro it matches must
    still fail.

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


def registry_triples():
    """Every canonical triple the driver's registry knows, default first —
    no triple is spelled here (#2300 T6 S1)."""
    dt = subprocess.run([CPPLET, '--dump-target'], capture_output=True, text=True).stdout
    default = dt.split('\n', 1)[0].replace('// cpplet --dump-target: ', '')
    err = subprocess.run([CPPLET, '--target=cpplet-no-such-triple', '--dump-target'],
                         capture_output=True, text=True).stderr
    m = re.search(r'\(use (.*)\)$', err.strip())
    if not default or not m:
        raise SystemExit('FAIL: cannot read the target registry from %s' % CPPLET)
    known = m.group(1).replace(' or ', ' ').split()
    return [default] + [t for t in known if t != default]


def gxx_argv(triple):
    """tools/target-oracles.txt's g++ for the triple (GXX = $GXX); None for
    a triple with no line, which the caller FAILs."""
    with open(os.path.join(ROOT, 'tools', 'target-oracles.txt')) as f:
        for line in f:
            if line.startswith('#') or '|' not in line:
                continue
            t, argv, _ = line.rstrip('\n').split('|', 2)
            if t == triple:
                return [GXX if w == 'GXX' else w for w in argv.split()]
    return None

# oracle|triple|tag|reason — `oracle` and `triple` may be `*`; `tag` is
# macro:M, absent:M or missing:M (a T1-set macro deliberately not
# published); M may be a glob, checked per member for staleness.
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
gcc|i386-unknown-linux-gnu|absent:__*INT_FAST16_FMT?__|g++ has no FMT macros and clang's diverge (short fast16); the format check verifies them against __INT_FAST16_TYPE__
gcc|x86_64-unknown-linux-gnu|absent:__*INT_FAST16_FMT?__|g++ has no FMT macros and clang's diverge (short fast16); the format check verifies them against __INT_FAST16_TYPE__
gcc|x86_64-unknown-linux-gnu|absent:__*INT_FAST32_FMT?__|g++ has no FMT macros and clang's diverge (int fast32); the format check verifies them against __INT_FAST32_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST16_TYPE__|clang: short; glibc: long
clang|aarch64-unknown-linux-gnu|macro:__UINT_FAST16_TYPE__|clang: unsigned short; glibc: unsigned long
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST16_MAX__|follows __INT_FAST16_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__UINT_FAST16_MAX__|follows __UINT_FAST16_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST16_WIDTH__|follows __INT_FAST16_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST32_TYPE__|clang: int; glibc: long
clang|aarch64-unknown-linux-gnu|macro:__UINT_FAST32_TYPE__|clang: unsigned int; glibc: unsigned long
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST32_MAX__|follows __INT_FAST32_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__UINT_FAST32_MAX__|follows __UINT_FAST32_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__INT_FAST32_WIDTH__|follows __INT_FAST32_TYPE__
clang|aarch64-unknown-linux-gnu|macro:__*INT_FAST16_FMT?__|follows __INT_FAST16_TYPE__: clang "h", glibc "l"
clang|aarch64-unknown-linux-gnu|macro:__*INT_FAST32_FMT?__|follows __INT_FAST32_TYPE__: clang "", glibc "l"
gcc|aarch64-unknown-linux-gnu|absent:__*INT_FAST16_FMT?__|g++ has no FMT macros and clang's diverge (short fast16); the format check verifies them against __INT_FAST16_TYPE__
gcc|aarch64-unknown-linux-gnu|absent:__*INT_FAST32_FMT?__|g++ has no FMT macros and clang's diverge (int fast32); the format check verifies them against __INT_FAST32_TYPE__
*|*|absent:__cpp_explicit_this_parameter|a parameter `this S&& s` works; g++ 13 has none, clang 18 has it and does not define the macro
*|*|macro:__cpp_range_based_for|P2718 (C++23), the temporaries of the range live as long as the loop; g++ 13 and clang 18 have it not
*|*|macro:__cpp_static_assert|P2741 (C++26), a message that is an object, works in every mode; g++ 13 has it not, clang 18 in C++26 only
gcc|*|macro:__cpp_consteval|P2564 (C++23), `consteval` goes up through a template; g++ 13 says 201811L, clang 18 the same as cpplet
gcc|*|macro:__cpp_unicode_characters|the standard says 200704L ([cpp.predefined]); g++ has 201411L since C++17
clang|*|macro:__cpp_concepts|P0848, special members with a clause: 202002L as g++; clang 18 says 201907L
clang|*|macro:__cpp_deduction_guides|P1814, P1816: 201907L as g++; clang 18 says 201703L
clang|*|macro:__cpp_implicit_move|P2266 (C++23): 202207L as g++; clang 18 says 202011L
clang|*|macro:__cpp_nontype_template_args|P1907, a class or a `double` as an argument: 201911L as g++; clang 18 says 201411L
*|*|absent:__CPPLET_*|cpplet-namespaced C-library typedef facts (design §3.2); checked against glibc by the target corpus
*|*|absent:__cpplet__|cpplet's self-identification (like __clang__)
*|*|absent:__STDC_EMBED_NOT_FOUND__|[cpp.embed] result constants; neither oracle implements #embed yet
*|*|absent:__STDC_EMBED_FOUND__|[cpp.embed] result constants; neither oracle implements #embed yet
*|*|absent:__STDC_EMBED_EMPTY__|[cpp.embed] result constants; neither oracle implements #embed yet
'''

# The macros T1 must publish (the issue's list): one the oracle defines
# and cpplet does not is a FAIL, not a report.
T1_SET = [re.compile('^(' + p + ')$') for p in [
    r'__SIZEOF_(SHORT|INT|LONG|LONG_LONG|POINTER|FLOAT|DOUBLE|LONG_DOUBLE|SIZE_T|PTRDIFF_T|WCHAR_T|WINT_T|INT128|FLOAT128)__',
    r'__CHAR_BIT__', r'_?_LP64(__)?', r'_?_ILP32(__)?',
    r'__x86_64(__)?', r'__amd64(__)?', r'__i386(__)?', r'__i686(__)?',
    r'__aarch64__', r'__AARCH64EL__', r'__ARM_64BIT_STATE', r'__ARM_ARCH', r'__ARM_ARCH_ISA_A64',
    r'__ARM_PCS_AAPCS64',
    r'__linux(__)?', r'__gnu_linux__', r'__unix(__)?', r'__ELF__',
    r'__BYTE_ORDER__', r'__ORDER_(LITTLE|BIG|PDP)_ENDIAN__', r'__CHAR_UNSIGNED__',
    r'__WCHAR_UNSIGNED__', r'__WINT_UNSIGNED__',
    r'__(SIZE|PTRDIFF|INTPTR|UINTPTR|INTMAX|UINTMAX|WCHAR|WINT|CHAR16|CHAR32|SIG_ATOMIC)_TYPE__',
    r'__U?INT(8|16|32|64)_TYPE__', r'__U?INT_(LEAST|FAST)(8|16|32|64)_TYPE__',
    r'__(SCHAR|SHRT|INT|LONG|LONG_LONG|WCHAR|WINT|PTRDIFF|SIZE|INTMAX|UINTMAX|INTPTR|UINTPTR|SIG_ATOMIC)_(MAX|MIN)__',
    r'__U?INT(8|16|32|64)_MAX__', r'__U?INT_(LEAST|FAST)(8|16|32|64)_MAX__',
    r'__(SCHAR|SHRT|INT|LONG|LONG_LONG|LLONG|WCHAR|WINT|PTRDIFF|SIZE|INTMAX|UINTMAX|INTPTR|UINTPTR|POINTER|SIG_ATOMIC)_WIDTH__',
    r'__INT_(LEAST|FAST)(8|16|32|64)_WIDTH__',
    r'__U?INT(8|16|32|64|MAX)_C(_SUFFIX__)?',
    r'__(FLT|DBL|LDBL)_(MANT_DIG|DIG|EPSILON|MAX|MIN|DENORM_MIN|MAX_EXP|MIN_EXP|MAX_10_EXP|MIN_10_EXP|HAS_INFINITY|HAS_QUIET_NAN|HAS_DENORM|DECIMAL_DIG)__',
    # #2603: the extended floating types' families and [cpp.predefined]/2's
    # __STDCPP_FLOATN_T__ (each where the oracle defines it)
    r'__(FLT16|FLT32|FLT64|FLT128|BFLT16)_(MANT_DIG|DIG|EPSILON|MAX|MIN|DENORM_MIN|MAX_EXP|MIN_EXP|MAX_10_EXP|MIN_10_EXP|HAS_INFINITY|HAS_QUIET_NAN|HAS_DENORM|DECIMAL_DIG)__',
    r'__STDCPP_(FLOAT16|FLOAT32|FLOAT64|FLOAT128|BFLOAT16)_T__',
    r'__FLT_EVAL_METHOD__', r'__FLT_RADIX__', r'__DECIMAL_DIG__',
    r'__STDCPP_DEFAULT_NEW_ALIGNMENT__', r'__BIGGEST_ALIGNMENT__', r'__GCC_ATOMIC_\w+_LOCK_FREE',
]]

DEFINE = re.compile(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?(?: (.*))?$')
FMT = re.compile(r'^__(\w+)_FMT([diouxX])__$')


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


def fmt_file(macros):
    """Each `__X_FMTy__` against cpplet's own `__X_TYPE__`, through the
    oracle's format checker. scanf's check is exact for the length
    modifier (a pointer to the type itself); printf's catches a modifier
    wider than the promoted argument."""
    lines = ['// target-macro-oracle.py: the FMT macros against the TYPE macros.',
             'void tgt_fmt_check() {']
    for name in sorted(macros):
        m = FMT.match(name)
        if not m:
            continue
        ty = '__%s_TYPE__' % m.group(1)
        tag = '// fmt:' + name
        if ty not in macros:
            lines.append('#error no %s for %s %s' % (ty, name, tag))
            continue
        lines.append('    { %s v; __builtin_scanf("%%" %s, &v); __builtin_printf("%%" %s, v); } %s'
                     % (macros[ty][1], macros[name][1], macros[name][1], tag))
    lines.append('}')
    return '\n'.join(lines) + '\n'


def failing_tags(log, path, source_lines):
    """Tags of the lines the compiler reports an error on; `stray` = an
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
        t = re.search(r'// ((?:macro|absent|fmt):\S+)$', line)
        if t:
            tags.add(t.group(1))
        else:
            stray.append(e)
    return tags, stray


def oracle_argv(oracle, triple):
    if oracle == 'clang':
        return [CLANGXX, '--target=' + triple]
    argv = gxx_argv(triple)
    if argv is None:
        raise SystemExit('FAIL: no oracle line for %s in tools/target-oracles.txt' % triple)
    return argv


def in_t1_set(name):
    return any(p.match(name) for p in T1_SET)


def compile_tags(oracle, triple, path, text, extra):
    with open(path, 'w') as f:
        f.write(text)
    limit = '-ferror-limit=0' if oracle == 'clang' else '-fmax-errors=0'
    r = subprocess.run(oracle_argv(oracle, triple) + ['-std=c++23', '-fsyntax-only', limit]
                       + extra + [path], capture_output=True, text=True)
    tags, stray = failing_tags(r.stderr, path, text.splitlines())
    if r.returncode != 0 and not tags and not stray:
        stray.append('compiler exited %d with no error line' % r.returncode)
    return tags, stray


def judge(oracle, triple, mine, oracle_sets, tags, strays, fmt_tags):
    """One oracle's verdict for one triple; returns (bad, lines)."""
    other = 'gcc' if oracle == 'clang' else 'clang'
    other_set = oracle_sets.get(other, {})
    other_tags = tags.get(other, set())
    bad, known, other_spelling, out = 0, 0, [], []
    for e in strays:
        out.append('  %s: FAIL — unattributable error: %s' % (oracle, e))
        bad += 1
    for tag in sorted(fmt_tags):
        name = tag.split(':', 1)[1]
        m = FMT.match(name)
        ty = '__%s_TYPE__' % m.group(1) if m else '?'
        out.append('  %s: FAIL %s — %s is not the conversion of %s (%s)' % (
            oracle, tag, mine[name][1], ty, mine.get(ty, (None, '?'))[1]))
        bad += 1
    for tag in sorted(tags[oracle]):
        kind, name = tag.split(':', 1)
        reason = divergence(oracle, triple, tag)
        if reason is not None:
            out.append('  %s: known divergence %s — %s' % (oracle, tag, reason))
            known += 1
        elif kind == 'absent' and name in other_set and ('macro:' + name) not in other_tags:
            other_spelling.append(name)
        else:
            if kind == 'absent' and name in other_set:
                what = '%s does not define it and %s DISAGREES with it' % (oracle, other)
            elif kind == 'absent':
                what = 'cpplet publishes it, %s does not define it' % oracle
            else:
                what = 'value or type differs'
            out.append('  %s: FAIL %s — %s' % (oracle, tag, what))
            out.append('      cpplet: #define %s%s %s' % (name, mine[name][0] or '', mine[name][1]))
            for o in (oracle, other):
                if name in oracle_sets.get(o, {}):
                    d = oracle_sets[o][name]
                    out.append('      %s: #define %s%s %s' % (o, name, d[0] or '', d[1]))
            bad += 1
    # Stale entries, per member.
    for o, t, g, reason in divergences():
        if not (fnmatch.fnmatchcase(oracle, o) and fnmatch.fnmatchcase(triple, t)):
            continue
        kind, pat = g.split(':', 1)
        if kind == 'missing':
            members = [n for n in oracle_sets[oracle] if fnmatch.fnmatchcase(n, pat)]
            if not members:
                out.append('  %s: FAIL — STALE divergence entry %s (%s does not define it)'
                           % (oracle, g, oracle))
                bad += 1
            for n in members:
                if n in mine:
                    out.append('  %s: FAIL — STALE divergence entry %s: %s is published now'
                               % (oracle, g, n))
                    bad += 1
            continue
        for n in sorted(m for m in mine if fnmatch.fnmatchcase(m, pat)):
            if '%s:%s' % (kind, n) not in tags[oracle]:
                out.append('  %s: FAIL — STALE divergence entry %s: %s holds now' % (oracle, g, n))
                bad += 1
    # The oracle's macros cpplet does not publish.
    report, features = [], 0
    for name in sorted(n for n in oracle_sets[oracle] if n not in mine):
        if in_t1_set(name):
            reason = divergence(oracle, triple, 'missing:' + name)
            if reason is not None:
                out.append('  %s: known divergence missing:%s — %s' % (oracle, name, reason))
                known += 1
            else:
                out.append('  %s: FAIL missing:%s — a T1 macro cpplet does not publish (%s: %s)'
                           % (oracle, name, oracle, oracle_sets[oracle][name][1]))
                bad += 1
        elif name.startswith('__cpp_'):
            features += 1
        else:
            report.append(name)
    if other_spelling:
        out.append('  %s: %d macro(s) spelled after %s only (and agreed there): %s'
                   % (oracle, len(other_spelling), other, ' '.join(other_spelling)))
    out.append('  %s: %d macro(s) outside the T1 set not published (report-only), '
               'plus %d __cpp_* feature-test macros:' % (oracle, len(report), features))
    for i in range(0, len(report), 6):
        out.append('      ' + ' '.join(report[i:i + 6]))
    if bad == 0:
        nfmt = sum(1 for n in mine if FMT.match(n))
        out.append('  %s: ok — %d macros checked by value and type, %d FMT macros by the '
                   'format checker, %d known divergence(s)' % (oracle, len(mine), nfmt, known))
    return bad, out


def main(argv):
    os.chdir(ROOT)
    triples = argv or registry_triples()
    status = 0
    tmp = tempfile.mkdtemp(prefix='target-macro-oracle.')
    oracles = ('clang', 'gcc')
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
            oracle_sets, tags, strays, fmt_tags = {}, {}, {}, {}
            for oracle in oracles:
                argv0 = oracle_argv(oracle, triple)
                if shutil.which(argv0[0]) is None:
                    print('  %s: FAIL — compiler %r not found (prerequisite)' % (oracle, argv0[0]))
                    status = 1
                    continue
                dm = subprocess.run(argv0 + ['-std=c++23', '-dM', '-E', '-x', 'c++', '/dev/null'],
                                    capture_output=True, text=True)
                oracle_sets[oracle] = parse_dm(dm.stdout)
                base = os.path.join(tmp, '%s-%s' % (oracle, triple))
                tags[oracle], strays[oracle] = compile_tags(
                    oracle, triple, base + '.cpp', check_file(mine), [])
                fmt_tags[oracle], fstray = compile_tags(
                    oracle, triple, base + '-fmt.cpp', fmt_file(mine),
                    ['-Wformat', '-Werror=format'])
                strays[oracle] += fstray
            for oracle in oracles:
                if oracle not in oracle_sets:
                    continue
                bad, out = judge(oracle, triple, mine, oracle_sets, tags, strays[oracle],
                                 fmt_tags[oracle])
                print('\n'.join(out))
                if bad:
                    status = 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
