"""Engine of tools/diff-fuzz.py: programs, reference answers, verdicts.

A program is a list of CASES. A case has declarations and CHECKS, each on one
line of the file, in a namespace of its own. A check prints its result after a
marker `@case.check `. So one compilation answers a few hundred checks, an
error message names the check by its line, and what a reference compiler
refuses is dropped line by line.

docs/diff-fuzz.md describes the whole tool.
"""
import hashlib
import json
import os
import re
import selectors
import signal
import sqlite3
import subprocess
import tempfile
import threading
import time
import zlib
from collections import Counter

# Everything a program needs to print. Values are printed through overloads of
# `pv`, so the guest needs no varargs and no library but putchar.
PRELUDE = r'''#include <cstdio>
void pf1(const char*& f) { while (*f && *f != '%') std::putchar(*f++); if (*f) f += 2; }
void pu(unsigned long long v) { if (v > 9) pu(v / 10); std::putchar((int)('0' + v % 10)); }
void pv(long long v) { if (v < 0) { std::putchar('-'); pu(0ull - (unsigned long long)v); } else pu((unsigned long long)v); }
void pv(int v) { pv((long long)v); }
void pv(long v) { pv((long long)v); }
void pv(unsigned v) { pu(v); }
void pv(unsigned long v) { pu(v); }
void pv(unsigned long long v) { pu(v); }
void pv(bool v) { std::putchar(v ? '1' : '0'); }
void pv(char v) { std::putchar(v); }
void pv(const char* s) { while (*s) std::putchar(*s++); }
template <class... A> void pf(const char* f, A... a) { ((pf1(f), pv(a)), ...); pf1(f); }
'''

STD = '-std=c++23'
UBSAN = ['-fsanitize=undefined', '-fsanitize-recover=undefined']
MAX_OUTPUT = 256 * 1024
UNDEFINED = 'checks that are undefined or stop the program'


class Case:
    """One generated world: `decls` (one line each) and `checks` (statements
    of a function of its own; they print). `includes` are header names."""

    __slots__ = ('decls', 'checks', 'includes', 'dead_decls', 'dead_checks', 'blamed')

    def __init__(self, decls, checks, includes=()):
        self.decls = [one_line(d) for d in decls]
        self.checks = [one_line(c) for c in checks]
        self.includes = tuple(includes)
        self.dead_decls = set()
        self.dead_checks = set()
        self.blamed = set()             # declarations with the error a check was dropped for

    def live(self):
        return [j for j in range(len(self.checks)) if j not in self.dead_checks]

    def drop_unused(self):
        """Drops the blamed declarations that nothing names any more. A template with an
        invalid body is accepted while nobody instantiates it, or refused: either is right."""
        for i in sorted(self.blamed - self.dead_decls, reverse=True):
            name = declared_name(self.decls[i])
            others = [d for k, d in enumerate(self.decls) if k != i and k not in self.dead_decls] + [self.checks[j] for j in self.live()]
            if name and not any(re.search(rf'\b{name}\b', t) for t in others):
                self.dead_decls.add(i)


def declared_name(decl):
    """`f` of `template <class T> int f(T t) {`, `C` of `struct C : B {`, else None."""
    head = re.sub(r'^template <[^<>]*> ', '', decl)
    m = re.match(r'(?:struct|class) (\w+)\b(?! ?<)|(?:const |constexpr |inline |static )*[A-Za-z_]\w* (\w+)\(', head)
    return m and (m.group(1) or m.group(2))


def one_line(s):
    return ' '.join(s.split('\n')).strip()


def render(cases, only=None, call=None):
    """The program of `cases`. `only` = a set of (case, check) to keep, `call` =
    those of them that main runs (all). Returns (text, where), where[line] = ('d' | 'c', case, index)."""
    inc = []
    for ci, c in enumerate(cases):
        if not any(only is None or (ci, j) in only for j in c.live()):
            continue
        for i in c.includes:
            if i not in inc:
                inc.append(i)
    lines = [f'#include <{i}>' for i in inc] + PRELUDE.rstrip('\n').split('\n')
    where, calls = {}, []
    for ci, c in enumerate(cases):
        checks = [j for j in c.live() if only is None or (ci, j) in only]
        if only is not None and not checks:
            continue
        lines.append(f'namespace k{ci} {{')
        for i, d in enumerate(c.decls):
            if i not in c.dead_decls:
                lines.append(d)
                where[len(lines)] = ('d', ci, i)
        for j in checks:
            lines.append(f'void t{j}() {{ {c.checks[j]} }}')
            where[len(lines)] = ('c', ci, j)
            if call is None or (ci, j) in call:
                calls.append(f'  pf("\\n@{ci}.{j} "); k{ci}::t{j}();')
        lines.append('}')
    lines.append('int main() {')
    lines += calls
    lines += ['  pf("\\n@end\\n");', '  return 42;', '}']
    return '\n'.join(lines) + '\n', where


def split_output(out):
    """{(case, check): text} of the finished checks, the unfinished one or
    None, and whether the program came to its end."""
    parts = re.split(r'\n@(\d+\.\d+|end)(?: |\n|$)', '\n' + out if out.startswith('@') else out)
    done, last = {}, None
    names, texts = parts[1::2], parts[2::2]
    for n, t in zip(names, texts):
        if n == 'end':
            return done, None, True
        last = tuple(int(x) for x in n.split('.'))
        done[last] = t
    if last is not None:
        del done[last]
    return done, last, False


def expected(answers, calls):
    """What the program of a batch prints when it runs these checks."""
    return Outcome('ran', 42, ''.join(f'\n@{c}.{j} {answers[c, j]}' for c, j in sorted(calls)) + '\n@end\n')


class Outcome:
    """How one program went. kind:
    ran      it ran and returned `rc`
    refused  cpplet did not accept it (message)
    trap     it stopped while running, with a message of cpplet
    died     the compiled C program was ended by a signal
    todo     the C generator does not support something
    crash    cpplet itself died, hung, or reported an internal error
    `beside`: the checks of the program that showed it, for one check of a batch."""

    __slots__ = ('kind', 'rc', 'out', 'msg', 'beside')

    def __init__(self, kind, rc, out, msg=''):
        self.kind, self.rc, self.out, self.msg, self.beside = kind, rc, out, msg, frozenset()

    def __repr__(self):
        return f'{self.kind} rc={self.rc} {short(self.out)!r}' + (f' {self.msg[:200]!r}' if self.msg else '')

    def same_answer(self, ref):
        return self.kind == 'ran' and self.rc == ref.rc and self.out == ref.out


def short(s, n=160):
    s = ' '.join(s.split())
    return s if len(s) <= n else s[:n] + '...'


def run_process(argv, timeout, env=None, memory_mb=0, cwd=None):
    """(rc, stdout, stderr, how), how in '', 'timeout', 'flood'. The process
    group is killed at the end of the time or of the output it may write."""
    if memory_mb:
        argv = ['/bin/sh', '-c', f'ulimit -v {memory_mb * 1024}; exec "$@"', 'sh'] + argv
    p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, start_new_session=True, env=env, cwd=cwd)
    how = ''
    bufs = {p.stdout: bytearray(), p.stderr: bytearray()}
    end = time.monotonic() + timeout
    with selectors.DefaultSelector() as sel:
        for f in bufs:
            sel.register(f, selectors.EVENT_READ)
        while sel.get_map():
            left = end - time.monotonic()
            if left <= 0:
                how = 'timeout'
                break
            for key, _ in sel.select(left):
                data = os.read(key.fd, 65536)
                if not data:
                    sel.unregister(key.fileobj)
                    continue
                bufs[key.fileobj] += data
                if len(bufs[key.fileobj]) > MAX_OUTPUT * 8:
                    how = 'flood'
            if how:
                break
    if how:
        kill_group(p)
    try:
        p.wait(max(0.1, end - time.monotonic()) if not how else 5)
    except subprocess.TimeoutExpired:
        how = 'timeout'
        kill_group(p)
        p.wait()
    p.stdout.close()
    p.stderr.close()
    return (p.returncode, bufs[p.stdout].decode('latin1')[:MAX_OUTPUT],
            bufs[p.stderr].decode('latin1')[:MAX_OUTPUT], how)


def kill_group(p):
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


class Compiler:
    """A cpplet binary under test."""

    def __init__(self, name, path, timeout=20.0, memory_mb=4096):
        self.name = name
        self.path = os.path.abspath(path)
        self.timeout = timeout
        self.memory_mb = memory_mb
        self.env = dict(os.environ)
        self.env.setdefault('MALLOC_PERTURB_', '165')
        self.std = os.path.join(os.path.dirname(os.path.realpath(self.path)), 'std')

    def run(self, path, backend='interp', target=''):
        argv = [self.path, '--execute']
        if backend != 'interp':
            argv.append('--backend=' + backend)
        if target:
            argv.append('--target=' + target)
        if os.path.isdir(self.std):
            argv += ['-I', self.std]
        argv.append(path)
        rc, out, err, how = run_process(argv, self.timeout, self.env, self.memory_mb)
        return classify(rc, out, err, how)


INTERNAL = re.compile(r'internal (compiler )?(error|invariant)|terminate called|[Aa]ssertion .*failed|std::bad_alloc|'
                      r'std::out_of_range|vector::_M_range_check|basic_string::|map::at')


def classify(rc, out, err, how):
    if how == 'timeout':
        return Outcome('crash', 124, out, 'timeout: no answer in time')
    if how == 'flood':
        return Outcome('died', rc, out, 'endless output')
    msg = first_message(err) or ''
    if 'the generated program was ended by signal' in err:
        return Outcome('died', rc, out, msg)
    if 'code generator does not support' in err:
        return Outcome('todo', rc, out, msg)
    if rc < 0 or rc > 128 or INTERNAL.search(err):
        return Outcome('crash', rc, out, msg or f'ended by signal {-rc if rc < 0 else rc - 128}')
    if rc and msg:
        if re.search(r'^\S*:\d+:\d+: error:', err, re.M) and 'cps-interp:' not in err:
            return Outcome('refused', rc, out, err)
        if 'cps-interp:' in err or out:
            return Outcome('trap', rc, out, err)
        return Outcome('refused', rc, out, err)
    return Outcome('ran', rc, out)


def first_message(err):
    lines = [l for l in err.split('\n') if l.strip()]
    for l in lines:
        if ': error:' in l or l.startswith('cpplet:') or 'error: ' in l:
            return l
    return lines[0] if lines else ''


def normal_message(msg):
    """The message without places, names and numbers: the same for the same
    refusal in another program."""
    m = first_message(msg)
    m = re.sub(r'^\S*?:\d+:\d+: ', '', m)
    m = re.sub(r'\(near \d+:\d+\)', '', m)
    m = re.sub(r"'[^']*'", "'_'", m)
    m = re.sub(r'"[^"]*"', '"_"', m)
    m = re.sub(r'`[^`]*`', '`_`', m)
    m = re.sub(r'\d+', 'N', m)
    return ' '.join(m.split())[:160]


def message_lines(msg):
    return [int(x) for x in re.findall(r'^\S*?:(\d+):\d+: error:', msg, re.M)] or \
           [int(x) for x in re.findall(r'\(near (\d+):\d+\)', msg)] or \
           [int(x) for x in re.findall(r':(\d+):\d+:', msg)[:1]]


class References:
    """g++ and clang++. Their answers are kept in a data base: the same text
    with the same compilers always has the same answer."""

    TOOLS = {
        '': (['g++'], ['clang++'], []),
        'x86_64-unknown-linux-gnu': (['g++'], ['clang++'], []),
        'i386-unknown-linux-gnu': (['g++', '-m32'], ['clang++', '-m32'], []),
        'aarch64-unknown-linux-gnu': (['aarch64-linux-gnu-g++', '-static'],
                                      ['clang++', '--target=aarch64-linux-gnu', '-static'],
                                      ['qemu-aarch64']),
    }

    def __init__(self, workdir, cache_path, target='', timeout=20.0):
        self.workdir = workdir
        self.timeout = timeout
        if target not in self.TOOLS:
            raise SystemExit(f'diff-fuzz: no reference compilers are known for the target {target!r}')
        self.gxx, self.clang, self.runner = self.TOOLS[target]
        ids = []
        for cc in (self.gxx, self.clang):
            try:
                rc, out, _, _ = run_process([cc[0], '--version'], 20)
            except OSError as e:
                raise SystemExit(f'diff-fuzz: cannot run the reference compiler {cc[0]}: {e.strerror}')
            if rc:
                raise SystemExit(f'diff-fuzz: the reference compiler {cc[0]} does not work')
            ids.append(' '.join(cc) + ' ' + out.split('\n')[0])
        # A program that is ended by a signal must not take the output of the
        # checks before it with it: the last marker says which check it was.
        self.unbuffered = os.path.join(workdir, 'unbuffered.h')
        with open(self.unbuffered, 'w') as f:
            f.write('#include <cstdio>\nstatic const int unbuffered = setvbuf(stdout, nullptr, _IONBF, 0);\n')
        self.ident = STD + '|' + '|'.join(ids)
        self.lock = threading.Lock()
        self.counts = Counter()
        self.db = None
        if cache_path:
            os.makedirs(os.path.dirname(cache_path) or '.', exist_ok=True)
            self.db = sqlite3.connect(cache_path, check_same_thread=False, timeout=60)
            self.db.execute('PRAGMA journal_mode=WAL')
            self.db.execute('PRAGMA synchronous=OFF')
            self.db.execute('CREATE TABLE IF NOT EXISTS answers (key TEXT PRIMARY KEY, value BLOB)')
            self.db.commit()
        text = PRELUDE + 'int main() { pf("%d%s", 4, "x"); return 42; }\n'
        r = self.answer(text, strict=True)
        if r is None or r.out != '4x' or r.rc != 42:
            raise SystemExit(f'diff-fuzz: the reference compilers do not answer a simple program for {target or "this machine"}')

    # -- the data base
    def _key(self, kind, text):
        return hashlib.sha256((kind + '\0' + self.ident + '\0' + text).encode()).hexdigest()[:32]

    def get(self, kind, text):
        if not self.db:
            return None
        with self.lock:
            row = self.db.execute('SELECT value FROM answers WHERE key=?', (self._key(kind, text),)).fetchone()
        return json.loads(zlib.decompress(row[0])) if row else None

    def put(self, kind, text, value):
        if not self.db:
            return
        with self.lock:
            self.db.execute('INSERT OR REPLACE INTO answers VALUES (?,?)', (self._key(kind, text), zlib.compress(json.dumps(value).encode())))
            self.db.commit()

    # -- compiling
    def _errors(self, cc, path, extra):
        limit = '-ferror-limit=0' if cc[0].startswith('clang') else '-fmax-errors=0'
        rc, _, err, how = run_process(cc + [STD, '-w', limit, '-fno-diagnostics-color'
                                            if cc[0].startswith('clang') else '-fdiagnostics-color=never']
                                      + extra + [path], self.timeout * 3)
        return rc if not how else 1, err

    def build_and_run(self, cc, path, flags=()):
        """Outcome 'ran', or None when it does not compile, run or end."""
        exe = path + '.' + cc[0][:3] + '.exe'
        rc, _, _, how = run_process(cc + [STD, *(flags if '-Werror=return-type' in flags else ['-w', *flags]), '-o', exe, path], self.timeout * 3)
        if rc or how:
            return None
        try:
            env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1')
            rc, out, _, how = run_process(self.runner + [exe], self.timeout, env)
        finally:
            os.unlink(exe)
        return None if how or rc < 0 or rc > 125 else Outcome('ran', rc, out)

    def answer(self, text, strict=False):
        """What both compilers agree on, or None. 'checked': None also when
        the sanitizers of g++ object. True: and when -O2 changes the answer."""
        kind = 'strict' if strict is True else strict or 'plain'
        hit = self.get(kind, text)
        if hit is None:
            self.counts['ref-programs'] += 1
            hit = self._answer(text, strict)
            self.put(kind, text, hit)
        return Outcome('ran', hit[0], hit[1]) if hit else None

    def quick(self, text):
        with Source(self.workdir, text) as path:
            return self.build_and_run(self.gxx, path)

    def _answer(self, text, strict):
        with Source(self.workdir, text) as path:
            warn = ['-Werror=return-type', '-Werror=uninitialized'] if strict else []
            san = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if strict and not self.runner else []
            a = self.build_and_run(self.gxx, path, san)
            if a is None:
                return False
            b = self.build_and_run(self.clang, path, warn)
            if b is None or (a.rc, a.out) != (b.rc, b.out):
                return False
            if strict is True:
                c = self.build_and_run(self.gxx, path, ['-O2'])
                if c is None or (a.rc, a.out) != (c.rc, c.out):
                    return False
            return [a.rc, a.out]

    # -- a batch: drop what one of the compilers refuses
    def validate(self, cases):
        """Drops the declarations and checks one of the compilers refuses and
        the checks they answer differently. Returns {(case, check): answer}."""
        key, _ = render(cases)
        hit = self.get('batch 2', key)
        if hit is None:
            hit = self._validate(cases)
            self.put('batch 2', key, hit)
        else:
            self.counts['batches from the cache'] += 1
        for c, (dd, dc) in zip(cases, hit['dead']):
            c.dead_decls, c.dead_checks = set(dd), set(dc)
        self.counts.update(hit['counts'])
        return {tuple(int(x) for x in k.split('.')): v for k, v in hit['answers'].items()}

    def _validate(self, cases):
        counts = Counter({'checks generated': sum(len(c.checks) for c in cases), 'cases generated': len(cases)})
        answers = {}
        outs = []
        for cc, stage in ((self.clang, 'syntax'), (self.gxx, 'syntax'), (self.clang, 'run'), (self.gxx, 'run')):
            for _ in range(40):
                text, where = render(cases)
                if not any(k[0] == 'c' for k in where.values()):
                    break
                with Source(self.workdir, text) as path:
                    exe = path + '.exe'
                    rc, err = self._errors(cc, path, ['-fsyntax-only'] if stage == 'syntax' else ['-include', self.unbuffered, '-o', exe] + (UBSAN if cc is self.gxx else []))
                    if rc == 0:
                        if stage == 'run':
                            try:
                                r = run_process(self.runner + [exe], self.timeout)
                            finally:
                                os.unlink(exe)
                            done, last, end = split_output(r[1])
                            if cc is self.gxx and drop_errors(cases, r[2], os.path.basename(path), where, counts, 'runtime error: '):
                                continue        # undefined behaviour: ask again without it
                            if not end and last is None:
                                drop_all(cases)
                                break
                            if not end:     # this check ends the program: no valid one does
                                cases[last[0]].dead_checks.add(last[1])
                                counts[UNDEFINED] += 1
                                continue
                            outs.append(done)
                        break
                    if not drop_errors(cases, err, os.path.basename(path), where, counts):
                        drop_all(cases)
                        counts['batches dropped whole'] += 1
                        break
            else:
                drop_all(cases)
                counts['batches dropped whole'] += 1
        if len(outs) == 2:
            for k, v in outs[0].items():
                if cases[k[0]].dead_checks and k[1] in cases[k[0]].dead_checks:
                    continue
                if outs[1].get(k) == v:
                    answers[k] = v
                else:
                    cases[k[0]].dead_checks.add(k[1])
                    counts['checks g++ and clang++ answer differently'] += 1
        for ci, c in enumerate(cases):
            for j in c.live():
                if (ci, j) not in answers:
                    c.dead_checks.add(j)
            c.drop_unused()
        counts['checks valid'] = len(answers)
        return {'dead': [[sorted(c.dead_decls), sorted(c.dead_checks)] for c in cases],
                'counts': counts, 'answers': {f'{a}.{b}': v for (a, b), v in answers.items()}}


def drop_all(cases):
    for c in cases:
        c.dead_checks = set(range(len(c.checks)))


def drop_errors(cases, err, name, where, counts, mark=r'(fatal )?error: |internal compiler error: '):
    """Reads the messages of g++ or clang++ and drops the checks they are
    about, or the declarations when no check is. False when nothing is."""
    groups, ctx, cur = [], [], None
    place = re.compile(re.escape(name) + r':(\d+)(?::\d+)?:')
    for line in err.split('\n'):
        m = place.search(line)
        if not m:
            continue
        n = int(m.group(1))
        if re.search(': (' + mark + ')', line):
            cur = [n] + ctx
            groups.append(cur)
            ctx = []
        elif 'required from' in line or 'required by' in line or 'In instantiation' in line or 'In substitution' in line:
            ctx.append(n)
        elif ': note: ' in line:
            ctx = []
            if cur and ('requested here' in line or 'in instantiation' in line or 'while ' in line):
                cur.append(n)
    done = 0
    if not groups:                              # the linker names the function, not the line
        for ci, j in re.findall(r"in function `k(\d+)::t(\d+)\(\)", err):
            if int(j) not in cases[int(ci)].dead_checks:
                cases[int(ci)].dead_checks.add(int(j))
                counts['checks the linker refuses'] += 1
                done += 1
    for g in groups:
        hits = [where[n] for n in g if n in where]
        if hits and hits[0][0] == 'd' and any(h[0] == 'c' for h in hits):
            cases[hits[0][1]].blamed.add(hits[0][2])
        for h in [h for h in hits if h[0] == 'c'] or hits[:1]:
            if h[0] == 'c' and h[2] not in cases[h[1]].dead_checks:
                cases[h[1]].dead_checks.add(h[2])
                counts['checks a compiler refuses' if 'runtime' not in mark else UNDEFINED] += 1
                done += 1
            elif h[0] == 'd' and h[2] not in cases[h[1]].dead_decls:
                cases[h[1]].dead_decls.add(h[2])
                counts['declarations a compiler refuses'] += 1
                done += 1
    return done


class Source:
    """A temporary source file."""

    def __init__(self, workdir, text):
        fd, self.path = tempfile.mkstemp(suffix='.cpp', dir=workdir)
        with os.fdopen(fd, 'w') as f:
            f.write(text)

    def __enter__(self):
        return self.path

    def __exit__(self, *a):
        try:
            os.unlink(self.path)
        except FileNotFoundError:
            pass


def failing_checks(compiler, workdir, cases, answers, backend, target, counts, every=False):
    """The checks of a valid batch that `compiler` does not answer like the
    references: {(case, check): Outcome}. What a check does as a program of its
    own is a question for later; this one is cheap. When the declarations of a
    case are refused, one check speaks for all of them, or `every` one does."""
    bad = {}

    def put(k, outcome):
        outcome.beside = frozenset(want)
        bad[k] = outcome
    todo = [set(answers)]
    while todo:
        want = todo.pop()
        if not want:
            continue
        counts['runs of cpplet'] += 1
        text, where = render(cases, want)
        with Source(workdir, text) as path:
            r = compiler.run(path, backend, target)
        done, last, end = split_output(r.out)
        if r.kind == 'ran' and end and r.rc == 42:
            for k in want:
                if done.get(k) != answers[k]:
                    put(k, Outcome('ran', 42, done.get(k, '')))
            continue
        if len(want) == 1:
            put(min(want), r)
            continue
        # One run per case costs little more than one run of the batch, and what
        # stops one case then no longer costs the others a run.
        ids = {k[0] for k in want}
        if len(ids) > 1:
            todo += [{k for k in want if k[0] == i} for i in ids]
            continue
        for k in want & set(done):
            if done[k] != answers[k]:
                put(k, Outcome('ran', 42, done[k]))
        rest = want - set(done)
        if last in rest:                # it stopped while it ran this one
            put(last, r)
            rest.discard(last)
        if len(rest) < len(want):
            todo.append(rest)
            continue
        hit = [where[n] for n in message_lines(r.msg) if n in where]
        named = {(h[1], h[2]) for h in hit if h[0] == 'c'} & want
        if named and named != want:
            todo += [{k} for k in named] + [want - named]
            continue
        keep = min(want)
        text, _ = render(cases, {keep})
        with Source(workdir, text.replace(cases[keep[0]].checks[keep[1]], '')) as path:
            bare = compiler.run(path, backend, target)
        counts['runs of cpplet'] += 1
        if bare.kind != 'ran':
            for k in want if every else [keep]:
                put(k, r)
            counts['checks behind a refused declaration'] += len(want) - 1
            continue
        order = sorted(want)
        todo += [set(order[:len(order) // 2]), set(order[len(order) // 2:])]
    return bad


# -- verdicts ---------------------------------------------------------------

SEVERITY = ['REGRESSION', 'LOUD->SILENT', 'CRASH', 'BACKENDS', 'SILENT', 'LOUD']
LOUD_KINDS = ('refused', 'trap', 'todo', 'crash')


class Verdict:
    """What is wrong with one program under one configuration."""

    def __init__(self, name, backend, target, tip, base, interp, ref):
        self.name, self.backend, self.target = name, backend, target
        self.tip, self.base, self.interp, self.ref = tip, base, interp, ref
        self.first_bad = None           # set by Bisection.find

    def message(self):
        if self.tip.kind == 'ran':
            return 'wrong answer'
        if self.tip.kind == 'died':
            return 'the compiled program dies'
        return normal_message(self.tip.msg) or self.tip.kind


class Judge:
    """Compares one program: tip, base and the references."""

    def __init__(self, tip, base, refs, workdir, backends, target):
        self.tip, self.base, self.refs, self.workdir = tip, base, refs, workdir
        self.backends, self.target = backends, target
        self.counts = Counter()

    def verdict(self, text, ref):
        """The worst verdict of the program `text`, whose right answer is
        `ref`, or None when tip answers right everywhere."""
        worst = None
        with Source(self.workdir, text) as path:
            interp = None
            for b in self.backends:
                tip = self.tip.run(path, b, self.target)
                if b == 'interp':
                    interp = tip
                if tip.same_answer(ref):
                    continue
                base = self.base.run(path, b, self.target) if self.base else None
                v = Verdict(name_verdict(tip, base, interp if b != 'interp' else None, ref), b, self.target,
                            tip, base, interp, ref)
                if worst is None or SEVERITY.index(v.name) < SEVERITY.index(worst.name):
                    worst = v
        return worst

    def same(self, text, v, quick=False):
        """Does `text` show the same defect as the verdict `v`? The order of
        the questions is by cost: tip, base, then the reference compilers
        (`quick`: only g++, without the sanitizers)."""
        with Source(self.workdir, text) as path:
            tip = self.tip.run(path, v.backend, self.target)
            if tip.kind != v.tip.kind:
                return None
            if tip.kind not in ('ran', 'died') and normal_message(tip.msg) != normal_message(v.tip.msg):
                return None
            base = interp = None
            if v.name in ('REGRESSION', 'LOUD->SILENT'):
                base = self.base.run(path, v.backend, self.target)
                if v.name == 'REGRESSION' and (base.kind != 'ran' or tip.same_answer(base)):
                    return None
                if v.name == 'LOUD->SILENT' and base.kind not in LOUD_KINDS:
                    return None
            if v.name == 'BACKENDS':
                interp = self.tip.run(path, 'interp', self.target)
                if interp.kind != 'ran' or tip.same_answer(interp):
                    return None
        ref = self.refs.quick(text) if quick else self.refs.answer(text, 'checked')
        if ref is None or ref.rc == 1 or tip.same_answer(ref):
            return None
        if v.name == 'REGRESSION' and not base.same_answer(ref):
            return None
        if v.name == 'BACKENDS' and not interp.same_answer(ref):
            return None
        new = Verdict(v.name, v.backend, self.target, tip, base, interp, ref)
        new.first_bad = v.first_bad
        if v.first_bad and not quick and not v.first_bad.shows(self.workdir, text, new):
            return None                 # another commit's fault: not the one that was found
        return new


class FirstBad:
    """The neighbours `good` and `bad` in a series of binaries."""

    def __init__(self, good, bad):
        self.good, self.bad = good, bad
        self.name = bad.name if bad else 'after the series'

    def shows(self, workdir, text, v):
        return not self.bad or (is_bad(self.bad, workdir, text, v) and not is_bad(self.good, workdir, text, v))


def state(compiler, workdir, text, v):
    with Source(workdir, text) as path:
        r = compiler.run(path, v.backend, v.target)
    return 'right' if r.same_answer(v.ref) else 'wrong' if r.kind in ('ran', 'died') else 'refused'


def bad_state(s, v):
    return s == 'wrong' or s == 'refused' and v.name != 'LOUD->SILENT'


def is_bad(compiler, workdir, text, v):
    return bad_state(state(compiler, workdir, text, v), v)


class Bisection:
    """A directory of binaries `<number>-<sha>/cpplet`, oldest first, each with
    its std/ beside it. The base goes before them."""

    def __init__(self, directory, timeout, base):
        self.series = [base] if base else []
        names = [n for n in os.listdir(directory) if re.match(r'\d+-\w+$', n)]
        for n in sorted(names, key=lambda n: int(n.split('-')[0])):
            path = os.path.join(directory, n, 'cpplet')
            if os.access(path, os.X_OK):
                self.series.append(Compiler(n, path, timeout))
        if len(self.series) < 2 + bool(base):
            raise SystemExit(f'diff-fuzz: {directory} holds fewer than two binaries <number>-<sha>/cpplet')

    def find(self, workdir, text, v):
        """A binary that is bad after a good one, in log2(n) runs. There may be
        several of them: `history` runs them all."""
        lo, hi = 0, len(self.series) - 1
        bad = lambda i: is_bad(self.series[i], workdir, text, v)
        if bad(lo) or not bad(hi):
            return FirstBad(None, None)
        while hi - lo > 1:
            mid = (lo + hi) // 2
            if bad(mid):
                hi = mid
            else:
                lo = mid
        return FirstBad(self.series[lo], self.series[hi])

    def history(self, workdir, text, v):
        """[(binary, state)] at every change of the answer, and the FirstBad
        nearest to the tip: the commit that is to blame for what the tip does."""
        changes, last, blame = [], None, None
        for k, c in enumerate(self.series):
            now = state(c, workdir, text, v)
            if now != last:
                changes.append((c.name, now))
            if k and bad_state(now, v) and not bad_state(last, v):
                blame = FirstBad(self.series[k - 1], c)
            last = now
        return changes, blame if bad_state(last, v) else None


def name_verdict(tip, base, interp, ref):
    if base and base.same_answer(ref):
        return 'REGRESSION'
    if tip.kind == 'crash':
        return 'CRASH'
    if tip.kind in ('ran', 'died') and base and base.kind in LOUD_KINDS:
        return 'LOUD->SILENT'
    if interp and interp.same_answer(ref):
        return 'BACKENDS'
    return 'SILENT' if tip.kind in ('ran', 'died') else 'LOUD'
