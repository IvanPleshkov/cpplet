#!/usr/bin/env python3
"""Differential tester of cpplet: generated programs, compared with g++ and
clang++ and with an older cpplet. docs/diff-fuzz.md is the description.

  tools/diff-fuzz.py run --tip ./cpplet --base OLD/cpplet --minutes 10
  tools/diff-fuzz.py run --tip ./cpplet --minutes 480 --known known.txt
  tools/diff-fuzz.py judge --tip ./cpplet --base OLD/cpplet FILE.cpp...
  tools/diff-fuzz.py reduce --tip ./cpplet --base OLD/cpplet FILE.cpp
  tools/diff-fuzz.py gen --family init --seed 7

Exit code of `run` and `judge`: 0 nothing new is worse than the base, 1 a
REGRESSION or a LOUD->SILENT was found, 2 the call or the set-up is wrong,
3 nothing was compared.
"""
import argparse
import functools
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
import threading
import time
from collections import Counter

sys.path.insert(0, os.path.join(os.path.dirname(os.path.realpath(__file__)), 'diff_fuzz'))
import engine                                   # noqa: E402
from engine import Bisection, Compiler, Judge, References, Source, failing_checks, render, short  # noqa: E402
import families                                 # noqa: E402
import reduce as reducer                        # noqa: E402

TRIPLES = {'': '', 'x86_64': '', 'i386': 'i386-unknown-linux-gnu', 'i686': 'i386-unknown-linux-gnu',
           'aarch64': 'aarch64-unknown-linux-gnu', 'x86_64-unknown-linux-gnu': '',
           'i386-unknown-linux-gnu': 'i386-unknown-linux-gnu', 'aarch64-unknown-linux-gnu': 'aarch64-unknown-linux-gnu'}
BAD = ('REGRESSION', 'LOUD->SILENT')
HERE = os.path.dirname(os.path.realpath(__file__))


class Finding:
    def __init__(self, family, origin, text, verdict, check=''):
        self.family, self.origin, self.text, self.verdict = family, origin, text, verdict
        self.check = re.sub(r'\b[A-Za-z]\w?\d*\b|\d+', '_', check)[:90]
        self.reduced = None
        self.tries = 0
        self.finished = False                   # the reducer had time to finish
        self.confirmed = False                  # judged as a program of its own

    def group(self):
        v = self.verdict
        return (v.first_bad.name + '|' if v.first_bad else '') + f'{v.name}|{self.family}|{v.backend}|{v.tip.kind}|{v.message()}' + (f'|{self.check}' if v.tip.kind == 'ran' else '')

    def signature(self, phase):
        v = self.verdict
        feats = reducer.features(self.reduced or self.text)
        return f'{v.name} | {self.family} | {phase} | {v.message()} | {", ".join(feats)}'


class Run:
    def __init__(self, a):
        self.a = a
        self.jobs = a.jobs
        self.lock = threading.RLock()
        self.counts = Counter()
        self.per_family = Counter()
        self.queue = []
        self.started = Counter()                # reductions begun, per family and per group
        self.groups = Counter()                 # findings seen per group
        self.reports = {}                       # signature -> list of findings
        self.known = read_known(a.known)
        self.known_hits = Counter()
        self.reducing = 0
        self.active = 0
        self.failed = []
        self.start = time.monotonic()
        self.hard = self.start + a.minutes * 60 if a.minutes else None
        self.soft = self.start + a.minutes * 60 * 0.75 if a.minutes else None
        self.batches = batch_order(a)
        self.exhausted = False
        os.makedirs(a.out, exist_ok=True)
        self.work = tempfile.mkdtemp(prefix='diff-fuzz-', dir=a.work or None)

    def setup(self):
        a = self.a
        self.tip = Compiler('tip', a.tip, a.timeout)
        self.base = Compiler('base', a.base, a.timeout) if a.base else None
        for c in (self.tip, self.base):
            if c:
                check_binary(c, self.work, a.target)
        self.refs = References(self.work, a.cache, a.target)
        self.bisection = Bisection(a.bisect, a.timeout) if a.bisect else None
        self.judge = Judge(self.tip, self.base, self.refs, self.work, a.backend, a.target)

    # -- the queue of the findings
    def push(self, f):
        with self.lock:
            if f.verdict.name not in BAD:
                self.groups[f.group()] += 1
                if self.groups[f.group()] > self.a.per_group:
                    self.counts['findings of a full group'] += 1
                    return
            self.queue.append(f)

    def pop(self):
        """The next finding. What is worse than the base comes first: all of it
        is judged alone, then reduced, the commit, the family and the group with
        the fewest reductions so far first. Old defects wait until there is nothing else to do."""
        with self.lock:
            if not self.queue:
                return None
            k = min(range(len(self.queue)), key=lambda i: self.urgency(self.queue[i]) + (i,))
            f = self.queue[k]
            step = self.urgency(f)[0]
            generating = not self.exhausted and (not self.soft or time.monotonic() < self.soft)
            if step and generating and (self.reducing >= max(1, self.jobs // 2) or step == 2 and self.base):
                return None
            del self.queue[k]
            self.reducing += 1
            if step:
                self.started[step, f.family] += 1
                self.started[f.group()] += 1
                self.started[first_bad(f)] += 1
                self.started[first_bad(f), f.family] += 1
            return f

    def urgency(self, f):
        if f.verdict.name in BAD:
            w = first_bad(f)
            return (1, self.started[w], self.started[w, f.family], self.started[f.group()], self.started[1, f.family]) if f.confirmed else (0,)
        return (2, engine.SEVERITY.index(f.verdict.name) // 4, self.started[f.group()], self.started[2, f.family])

    def next_batch(self):
        with self.lock:
            if self.exhausted or self.soft and time.monotonic() >= self.soft:
                self.exhausted = True
                return None
            try:
                return next(self.batches)
            except StopIteration:
                self.exhausted = True
                return None

    def worker(self):
        while not self.late():
            f = self.pop()
            if f:
                try:
                    self.work_on(f)
                except Exception as e:                  # a defect of the tool must not end a night run
                    self.trouble(e)
                finally:
                    with self.lock:
                        self.reducing -= 1
                continue
            with self.lock:
                b = self.next_batch()
                if b:
                    self.active += 1
                elif not self.queue and not self.active and not self.reducing:
                    return
            if b:
                try:
                    self.batch(*b)
                except Exception as e:
                    self.trouble(e)
                finally:
                    with self.lock:
                        self.active -= 1
            else:
                time.sleep(0.05)

    def trouble(self, e):
        import traceback
        with self.lock:
            self.failed.append(''.join(traceback.format_exception(e))[-1500:])

    def late(self):
        return self.hard is not None and time.monotonic() > self.hard

    # -- one batch
    def batch(self, family, seed):
        cases = families.batch(family, seed)
        answers = self.refs.validate(cases)
        counts = Counter(batches=1)
        self_checks = len(answers)
        seen = set()
        for backend in self.a.backend if answers else ():
            counts[f'checks compared ({backend})'] += len(answers)
            bad = failing_checks(self.tip, self.work, cases, answers, backend, self.a.target, counts)
            old = {}
            if bad and self.base:
                old = failing_checks(self.base, self.work, cases, {k: answers[k] for k in bad}, backend, self.a.target, counts,
                                     every=True)
            for k in sorted(set(bad) - seen):
                seen.add(k)
                self.suspect(family, seed, cases, answers, k, backend, bad[k], old.get(k), counts)
        with self.lock:
            self.counts.update(counts)
            self.per_family[family] += self_checks

    def suspect(self, family, seed, cases, answers, k, backend, tip, base, counts):
        """A check that is wrong in its batch: what is it as a program of its own?"""
        ref = engine.Outcome('ran', 42, answers[k])
        guess = engine.Verdict(engine.name_verdict(tip, (base or ref) if self.base else None, ref if backend != 'interp' else None, ref),
                               backend, self.a.target, tip, None, None, ref)
        counts['wrong in a batch: ' + guess.name] += 1
        check = cases[k[0]].checks[k[1]]
        probe = Finding(family, '', '', guess, check)
        with self.lock:
            if guess.name not in BAD and self.groups[probe.group()] >= self.a.per_group:
                counts['findings of a full group'] += 1
                return
        text, _ = render(cases, {k})
        f = Finding(family, f'{family}:{seed} check {k[0]}.{k[1]}', text, guess, check)
        f.answer = engine.Outcome('ran', 42, f'\n@{k[0]}.{k[1]} {answers[k]}\n@end\n')
        f.batch = lambda: render(cases)[0]
        self.push(f)

    def confirm(self, f):
        """The verdict of the finding as a program of its own, or as its whole
        batch when only that shows it. False when neither does."""
        v = self.judge.verdict(f.text, f.answer)
        if v is None:
            self.count('wrong in the batch, right alone')
            f.text = f.batch()
            f.origin = f.origin.split(' ')[0] + ' (the whole batch)'
            ref = self.refs.answer(f.text)
            v = ref and self.judge.verdict(f.text, ref, [f.verdict.backend])
            if v is None:
                self.count('wrong once, right when run again')
                return False
        self.count(v.name)
        f.verdict = v
        f.confirmed = True
        if v.name in BAD and self.bisection:
            v.first_bad = self.bisection.find(self.work, f.text, v)
        return True

    def work_on(self, f):
        if f.confirmed:
            return self.reduce(f)
        old = f.verdict.name not in BAD
        if self.confirm(f):
            if old:
                self.reduce(f)
            else:
                self.push(f)

    def count(self, what, n=1):
        with self.lock:
            self.counts[what] += n

    # -- one reduction
    def reduce(self, f):
        if self.refs.answer(f.text, strict=True) is None:
            self.count('findings the sanitizers or -O2 object to')
            return
        if f.verdict.name not in BAD and self.a.no_reduce_old:
            pass
        else:
            seconds = self.a.reduce_seconds
            if self.hard:
                seconds = min(seconds, max(1.0, self.hard - time.monotonic()))
            text, f.tries, f.finished = reducer.reduce_text(f.text, lambda t, quick: self.judge.same(t, f.verdict, quick) is not None, seconds)
            f.reduced = text
        text = f.reduced or f.text
        v = self.judge.same(text, f.verdict)
        if v is None:                                   # not stable: say so and keep the original
            self.count('findings that did not repeat')
            f.reduced = None
        else:
            f.verdict = v
        phase = self.phase(text, f.verdict)
        sig = f.signature(phase)
        with self.lock:
            self.counts['programs tried by the reducer'] += f.tries
            if self.is_known(sig, f.finished):
                self.known_hits[sig] += 1
                return
            self.reports.setdefault((first_bad(f), sig), []).append(f)
        self.write_report()

    def is_known(self, sig, finished):
        """In the file of known signatures? The features of a program that was
        not reduced to its end depend on where the time ran out: then it is
        enough that one set of features holds the other."""
        if sig in self.known:
            return True
        head, _, feats = sig.rpartition(' | ')
        mine = set(feats.split(', ')) - {''}
        for k in self.known if not finished else ():
            head2, _, feats2 = k.rpartition(' | ')
            other = set(feats2.split(', ')) - {''}
            if head == head2 and (mine <= other or other <= mine):
                return True
        return False

    PHASES = [('parser', '--dump-ast'), ('scopes', '--dump-symbols'), ('resolve', '--dump-resolved-ast'),
              ('instantiate', '--dump-instantiations'), ('lowering', '--dump-tree-ir')]

    def phase(self, text, v):
        """The first pass that refuses the program, or 'run'."""
        if v.tip.kind in ('ran', 'died'):
            return v.backend
        if v.tip.kind == 'todo':
            return 'C generator'
        with Source(self.work, text) as path:
            for name, flag in self.PHASES:
                argv = [self.tip.path, flag] + (['--target=' + self.a.target] if self.a.target else []) + ['-I', self.tip.std, path]
                rc, _, _, how = engine.run_process(argv, self.tip.timeout, self.tip.env, self.tip.memory_mb)
                if rc or how:
                    return name
        return 'run' if v.backend == 'interp' else 'C backend'

    # -- output
    def findings(self):
        """(first bad commit, signature, smallest finding, all findings), what
        is worse than the base first, commit by commit."""
        out = []
        for (where, sig), fs in self.reports.items():
            best = min(fs, key=lambda f: (f.reduced is None, len(reducer.body_of(f.reduced or f.text))))
            old = best.verdict.name not in BAD
            out.append(((old, number(where) if not old else 0, engine.SEVERITY.index(best.verdict.name), -len(fs), sig), where, sig, best, fs))
        return [r[1:] for r in sorted(out, key=lambda r: r[0])]

    def waiting(self):
        """What is worse than the base and was not reduced: Counter of
        (first bad commit, group), and one origin of each."""
        n, one = Counter(), {}
        for f in self.queue:
            if f.verdict.name in BAD:
                k = (first_bad(f) if f.confirmed else 'not judged alone', f.group())
                n[k] += 1
                one.setdefault(k, f)
        return n, one

    def write_report(self, final=False):
        with self.lock:
            rows = self.findings()
            text = self.report(rows, final)
            for where, sig, best, fs in rows:
                name = sig_id(where + sig)
                write_if_new(os.path.join(self.a.out, name + '.cpp'), header(sig, best) + (best.reduced or best.text))
                write_if_new(os.path.join(self.a.out, name + '.orig.cpp'), header(sig, best) + best.text)
            tmp = os.path.join(self.a.out, 'report.md.tmp')
            with open(tmp, 'w') as fd:
                fd.write(text)
            os.replace(tmp, os.path.join(self.a.out, 'report.md'))
            with open(os.path.join(self.a.out, 'findings.json'), 'w') as fd:
                json.dump([{'id': sig_id(w + s), 'signature': s, 'first bad': w, 'verdict': b.verdict.name, 'family': b.family,
                            'origins': [f.origin for f in fs], 'reduced': b.reduced is not None} for w, s, b, fs in rows], fd, indent=1)

    def report(self, rows, final):
        a = self.a
        secs = time.monotonic() - self.start
        L = ['# diff-fuzz report', '',
             f'- tip: `{self.tip.path}`', f'- base: `{self.base.path if self.base else "none"}`',
             f'- references: {self.refs.ident}', f'- backends: {", ".join(a.backend)}; target: {a.target or "x86_64"}; seeds from {a.seed}; '
             f'{self.jobs} jobs; {secs:.0f} s' + ('' if final else ' (still running)'), '']
        names = Counter()
        for _, _, b, _ in rows:
            names[b.verdict.name] += 1
        L += ['| verdict | failing checks in the batches | judged alone | signatures reported |', '|---|---|---|---|']
        L += [f'| {n} | {self.counts["wrong in a batch: " + n]} | {self.counts[n]} | {names[n]} |' for n in engine.SEVERITY]
        L += ['', '| count | |', '|---|---|']
        merged = self.counts + self.refs.counts
        L += [f'| {k} | {merged[k]} |' for k in sorted(merged) if k not in engine.SEVERITY and not k.startswith('wrong in a batch: ')]
        if self.known_hits:
            L.append(f'| findings with a known signature | {sum(self.known_hits.values())} |')
        L.append(f'| reductions left in the queue | {len(self.queue)} |')
        L += ['', 'Valid checks per family: ' + ', '.join(f'{k} {v}' for k, v in sorted(self.per_family.items())), '']
        for e in self.failed[:5]:
            L += ['Error inside the tool:', '```', e, '```']
        waiting, one = self.waiting()
        if self.bisection:
            L += ['Findings worse than the base, by the first bad binary:', '', '| first bad | reduced | waiting | signatures | commit |', '|---|---|---|---|---|']
            for w in sorted({r[0] for r in rows if r[2].verdict.name in BAD} | {k[0] for k in waiting}, key=number):
                mine = [r for r in rows if r[0] == w and r[2].verdict.name in BAD]
                L.append(f'| {w} | {sum(len(r[3]) for r in mine)} | {sum(n for k, n in waiting.items() if k[0] == w)} | {len(mine)} | {subject(w)} |')
            L.append('')
        last = None
        for where, sig, b, fs in rows:
            if where and where != last and b.verdict.name in BAD:
                L += [f'# First bad: {where} {subject(where)}', '']
                last = where
            v = b.verdict
            L += [f'## {v.name}: {v.message()} ({sig_id(where + sig)})', '', f'`{sig}`', '',
                  f'{len(fs)} finding(s); first {fs[0].origin}; '
                  + ('reduced' if b.finished else 'reduced as far as the time allowed' if b.reduced else 'NOT reduced') + f' in {b.tries} tries', '', '```cpp',
                  reducer.body_of(b.reduced or b.text), '```', '',
                  '```', f'g++, clang++: rc={v.ref.rc} {short(v.ref.out)!r}', f'tip  ({v.backend}): {describe(v.tip)}']
            if v.base:
                L.append(f'base ({v.backend}): {describe(v.base)}')
            if v.interp and v.backend != 'interp':
                L.append(f'tip  (interp): {describe(v.interp)}')
            L += ['```', '']
        if waiting:
            L += ['# Worse than the base, not reduced', '', '| findings | first bad | group | one of them |', '|---|---|---|---|']
            L += [f'| {n} | {k[0]} | `{k[1].replace("|", " / ")}` | {one[k].origin} |' for k, n in waiting.most_common(200)]
        return '\n'.join(L) + '\n'

    def go(self):
        try:
            self.setup()
            ts = [threading.Thread(target=self.worker, daemon=True) for _ in range(self.jobs)]
            for t in ts:
                t.start()
            last = time.monotonic()
            for t in ts:
                while t.is_alive():
                    t.join(1.0)
                    if time.monotonic() - last > 60:
                        last = time.monotonic()
                        self.progress()
            self.write_report(final=True)
        finally:
            shutil.rmtree(self.work, ignore_errors=True)
        return self.verdict()

    def progress(self):
        with self.lock:
            c = self.counts
            print(f'[{time.monotonic() - self.start:5.0f} s] batches {c["batches"]}, checks {sum(self.per_family.values())}, '
                  + ', '.join(f'{n} {c["wrong in a batch: " + n]}' for n in engine.SEVERITY if c["wrong in a batch: " + n]) + f'; signatures {len(self.reports)}, queue {len(self.queue)}', flush=True)

    def verdict(self):
        self.progress()
        rows = self.findings()
        for where, sig, b, fs in rows:
            if b.verdict.name in BAD or not self.base:
                print(f'{sig_id(where + sig)} x{len(fs)} {where + " " if where else ""}{sig[:200]}')
        if self.a.save_known:
            with open(self.a.save_known, 'a') as fd:
                for _, sig, _, _ in rows:
                    fd.write(sig + '\n')
        print(f'report: {os.path.join(self.a.out, "report.md")}')
        for e in self.failed[:3]:
            print('error inside the tool:\n' + e, file=sys.stderr)
        compared = sum(v for k, v in self.counts.items() if k.startswith('checks compared'))
        if not compared:
            print('diff-fuzz: NOTHING WAS COMPARED: this run says nothing', file=sys.stderr)
            return 3
        new = sum(b.verdict.name in BAD for _, _, b, _ in rows)
        waiting = sum(self.waiting()[0].values())
        if waiting:
            print(f'{waiting} findings worse than the base were not reduced in time: see the end of the report')
        return 1 if new or waiting else 0


def first_bad(f):
    return f.verdict.first_bad.name if f.verdict.first_bad else ''


def number(where):
    m = re.match(r'\d+', where)
    return int(m.group()) if m else 1 << 30


@functools.lru_cache(None)
def subject(where):
    """The subject of the commit <number>-<sha>, when git knows it."""
    m = re.match(r'\d+-(\w+)$', where)
    try:
        return engine.run_process(['git', 'log', '-1', '--format=%s', m.group(1)], 10, cwd=HERE)[1].strip().replace('|', '\\|') if m else ''
    except OSError:
        return ''


def describe(o):
    if o.kind == 'ran':
        return f'rc={o.rc} {short(o.out)!r}'
    msg = engine.first_message(o.msg)
    return f'{o.kind}: {short(msg, 300)}' + (f' after {short(o.out)!r}' if o.out.strip() else '')


def header(sig, f):
    v = f.verdict
    return (f'// {sig}\n// found by tools/diff-fuzz.py, {f.origin}\n// right: {short(v.ref.out)!r} rc={v.ref.rc}\n'
            f'// tip ({v.backend}): {describe(v.tip)}\n' + (f'// base: {describe(v.base)}\n' if v.base else ''))


def sig_id(sig):
    return hashlib.sha256(sig.encode()).hexdigest()[:10]


def write_if_new(path, text):
    try:
        with open(path) as fd:
            if fd.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as fd:
        fd.write(text)


def read_known(path):
    if not path:
        return set()
    with open(path) as fd:
        return {l.rstrip('\n') for l in fd if l.strip() and not l.startswith('#')}


def batch_order(a):
    """The batches (family, seed): the families take turns."""
    names = a.families
    n = 0
    while a.count is None or n < a.count:
        yield names[n % len(names)], a.seed + n // len(names)
        n += 1


def check_binary(c, work, target):
    """A binary that cannot run the prelude would make every answer wrong."""
    if not os.path.isfile(c.path) or not os.access(c.path, os.X_OK):
        raise SystemExit(f'diff-fuzz: {c.name}: {c.path} is no program')
    with Source(work, engine.PRELUDE + 'int main() { pf("%d%s", 4, "x"); return 42; }\n') as path:
        try:
            r = c.run(path, 'interp', target)
        except OSError as e:
            raise SystemExit(f'diff-fuzz: {c.name}: cannot run {c.path}: {e.strerror}')
    if (r.kind, r.rc, r.out) != ('ran', 42, '4x'):
        raise SystemExit(f'diff-fuzz: {c.name}: {c.path} does not run a simple program: {r!r}')


def cmd_run(a):
    return Run(a).go()


def cmd_judge(a, reduce_it=False):
    work = tempfile.mkdtemp(prefix='diff-fuzz-', dir=a.work or None)
    worst = judged = 0
    try:
        tip = Compiler('tip', a.tip, a.timeout)
        base = Compiler('base', a.base, a.timeout) if a.base else None
        for c in (tip, base):
            if c:
                check_binary(c, work, a.target)
        refs = References(work, a.cache, a.target)
        judge = Judge(tip, base, refs, work, a.backend, a.target)
        for path in a.files:
            with open(path) as fd:
                text = fd.read()
            ref = refs.answer(text, strict=True)
            if ref is None:
                print(f'{path}: INVALID (g++ and clang++ do not both accept it, or do not agree)')
                continue
            judged += 1
            v = judge.verdict(text, ref)
            if v is None:
                print(f'{path}: ok')
                continue
            worst = worst or v.name in BAD
            print(f'{path}: {v.name}\n  right: rc={ref.rc} {short(ref.out)!r}\n  tip ({v.backend}): {describe(v.tip)}'
                  + (f'\n  base: {describe(v.base)}' if v.base else ''))
            if reduce_it:
                small, tries, _ = reducer.reduce_text(text, lambda t, quick: judge.same(t, v, quick) is not None, a.reduce_seconds)
                print(f'  reduced in {tries} tries:\n{reducer.body_of(small)}')
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if not judged:
        print('diff-fuzz: NOTHING WAS COMPARED', file=sys.stderr)
        return 3
    return 1 if worst else 0


def cmd_gen(a):
    for fam in a.families:
        for s in range(a.seed, a.seed + (a.count or 1)):
            cases = families.batch(fam, s)
            if a.valid:
                work = tempfile.mkdtemp(prefix='diff-fuzz-')
                try:
                    refs = References(work, a.cache, a.target)
                    refs.validate(cases)
                finally:
                    shutil.rmtree(work, ignore_errors=True)
                print(f'{fam}:{s}: {dict(refs.counts)}', file=sys.stderr)
            text, _ = render(cases)
            if a.out:
                os.makedirs(a.out, exist_ok=True)
                with open(os.path.join(a.out, f'{fam}-{s}.cpp'), 'w') as fd:
                    fd.write(text)
            else:
                sys.stdout.write(text)
    return 0


def main():
    p = argparse.ArgumentParser(description='differential tester of cpplet (docs/diff-fuzz.md)')
    sub = p.add_subparsers(dest='cmd', required=True)

    def common(q, tip=True):
        if tip:
            q.add_argument('--tip', required=True, help='the cpplet under test; the std/ beside it is used')
            q.add_argument('--base', help='an older cpplet: tells a regression from an old defect')
            q.add_argument('--backend', default='interp', help='interp, c or interp,c')
            q.add_argument('--timeout', type=float, default=20.0, help='seconds for one run of cpplet')
            q.add_argument('--reduce-seconds', type=float, default=60.0, help='at most this long per reduction')
        q.add_argument('--target', default='', help='x86_64, i386 or aarch64')
        q.add_argument('--cache', default=os.path.join(os.path.expanduser('~'), '.cache', 'cpplet-diff-fuzz', 'answers.db'),
                       help="the answers of g++ and clang++ ('' = none)")
        q.add_argument('--work', default='', help='where the temporary files go')

    def pick(q):
        q.add_argument('--families', '--family', default='', help=', '.join(families.FAMILIES))
        q.add_argument('--seed', type=int, default=1, help='the first seed')
        q.add_argument('--count', type=int, help='batches')

    q = sub.add_parser('run')
    common(q)
    pick(q)
    q.add_argument('--minutes', type=float)
    q.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 1)
    q.add_argument('--out', default='', help='the directory of report.md (default run/diff-fuzz/<time>)')
    q.add_argument('--bisect', help='a directory of binaries <number>-<sha>/cpplet between base and tip: names the first bad one')
    q.add_argument('--known', help='a file of signatures not to report')
    q.add_argument('--save-known', help='append the signatures of this run to the file')
    q.add_argument('--per-group', type=int, default=3, help='reduce so many findings of one group of old defects (what is worse than the base has no limit)')
    q.add_argument('--no-reduce-old', action='store_true', help='reduce regressions only')
    for name in ('judge', 'reduce'):
        q = sub.add_parser(name)
        common(q)
        q.add_argument('files', nargs='+')
    q = sub.add_parser('gen')
    common(q, tip=False)
    pick(q)
    q.add_argument('--out', default='')
    q.add_argument('--valid', action='store_true', help='drop what g++ or clang++ refuses')
    a = p.parse_args()

    if a.target not in TRIPLES:
        p.error(f'unknown target {a.target}')
    a.target = TRIPLES[a.target]
    if hasattr(a, 'backend'):
        a.backend = a.backend.split(',')
        if any(b not in ('interp', 'c') for b in a.backend):
            p.error('--backend: interp, c or interp,c')
    if hasattr(a, 'families'):
        a.families = [f for f in a.families.split(',') if f] or list(families.FAMILIES)
        for f in a.families:
            if f not in families.FAMILIES and f != families.SELFTEST:
                p.error(f'unknown family {f}: ' + ', '.join(families.FAMILIES))
    if a.cmd == 'run':
        if a.minutes is None and a.count is None:
            p.error('run needs --minutes or --count')
        if a.jobs < 1:
            p.error('-j must be at least 1')
        if not a.out:
            a.out = os.path.join('run', 'diff-fuzz', time.strftime('%Y%m%d-%H%M%S'))
        return cmd_run(a)
    if a.cmd == 'gen':
        return cmd_gen(a)
    return cmd_judge(a, a.cmd == 'reduce')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except SystemExit as e:
        if isinstance(e.code, str):
            print(e.code, file=sys.stderr)
            sys.exit(2)
        raise
