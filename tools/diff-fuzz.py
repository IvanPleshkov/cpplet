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
import collections
import contextlib
import functools
import hashlib
import json
import os
import re
import shutil
import signal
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


def form(check):
    """What kind of statement a check is: without names, numbers and the insides
    of its brackets. `try { S a = {f(1), 2}; { … } show(a); } …` is `_ _ = {}; {} show();`"""
    t = re.sub(r'\b[A-Za-z]\w?\d*\b|\d+', '_', re.sub(r'^try \{ ', '', check))
    out, depth, keep = '', 0, 2 if t.startswith('_("%_"') else 0
    for c in t:
        if c in ')}':
            depth -= 1
        if depth < 0:
            break
        if depth <= keep:
            out += c
        if c in '({':
            depth += 1
    return out[:70]


class Finding:
    def __init__(self, family, origin, text, verdict, check=''):
        self.family, self.origin, self.text, self.verdict = family, origin, text, verdict
        self.check = form(check)
        self.reduced = None
        self.tries = self.rounds = 0
        self.finished = False                   # the reducer had time to finish
        self.key = None                         # its place in Run.reports
        self.grouped = None, None, ''
        self.history = []                       # what the binaries of --bisect say, change by change
        self.confirmed = False                  # judged as a program of its own
        self.generated = None                   # the verdict then
        self.together = False                   # right alone, wrong beside others of its batch

    def group(self):
        v = self.verdict
        if self.grouped[0] is not v or self.grouped[1] is not v.first_bad:      # asked for every waiting finding at every step
            self.grouped = v, v.first_bad, self.new_group(v)
        return self.grouped[2]

    def new_group(self, v):
        return (v.first_bad.name + '|' if v.first_bad else '') + self.kind()

    def kind(self):
        v = self.verdict
        head = f'{v.name}|{self.family}|{v.backend}|{v.tip.kind}|{v.message()}'
        if v.tip.kind != 'ran':
            return head
        right, wrong = (re.sub(r'@\S+|\s', '', o.out) for o in (v.ref, v.tip))
        return head + f'|{self.check}' + (f'|{right}->{wrong}' if len(right + wrong) < 5 else '')

    def signature(self, phase):
        v = self.verdict
        feats = reducer.features(self.reduced or self.text) + ['beside others'] * self.together
        return f'{v.name} | {self.family} | {phase} | {v.message()} | {", ".join(feats)}'


class Run:
    def __init__(self, a):
        self.a = a
        self.jobs = a.jobs
        self.lock = threading.RLock()
        self.counts = Counter()
        self.per_family = Counter()
        self.seconds = Counter()                # what the jobs did with their time
        self.fresh = collections.deque()        # worse than the base in a batch, not judged alone yet
        self.ready, self.old = [], []           # judged alone, to be reduced; old defects
        self.partial = []                       # reduced as far as its time allowed
        self.started = Counter()                # reductions begun, per family and per group
        self.groups = Counter()                 # findings seen per group
        self.reports = {}                       # signature -> list of findings
        self.known = set() if a.known == a.save_known and a.known and not os.path.exists(a.known) else read_known(a.known)
        self.known_hits = Counter()
        self.reducing = 0
        self.active = 0
        self.failed = []
        self.start = time.monotonic()
        self.due = 0.0                          # when to write the report again
        self.files = set()                      # the programs in the output directory
        self.hard = self.start + a.minutes * 60 if a.minutes else None
        self.made, self.turns = Counter(), Counter()    # batches begun and turns taken, per family
        self.found = Counter()                  # findings worse than the base, per family and per kind
        self.exhausted = False
        self.long = not a.base or a.reduce_old or (a.minutes or 0) >= 60    # old defects matter too
        os.makedirs(a.out, exist_ok=True)
        self.work = tempfile.mkdtemp(prefix='diff-fuzz-', dir=a.work or None)

    def setup(self):
        a = self.a
        self.tip = Compiler('tip', a.tip, a.timeout)
        self.base = Compiler('base', a.base, a.timeout) if a.base else None
        for c in (self.tip, self.base):
            if c:
                check_binary(c, self.work, a.backend, a.target)
        self.refs = References(self.work, a.cache, a.target)
        self.bisection = Bisection(a.bisect, a.timeout, self.base) if a.bisect else None
        self.bisected = set()                   # the backends that the binaries of the series can run
        for backend in a.backend if a.bisect else ():
            try:
                for c in (self.bisection.series[1 if self.base else 0], self.bisection.series[-1]):
                    check_binary(c, self.work, [backend], a.target)
                self.bisected.add(backend)
            except SystemExit as e:
                print(f'{e}\ndiff-fuzz: --bisect is off for --backend {backend}', file=sys.stderr)
        self.judge = Judge(self.tip, self.base, self.refs, self.work, a.backend, a.target)

    # -- the queues of the findings
    def push(self, f):
        with self.lock:
            bad = f.verdict.name in BAD
            if bad and f.confirmed:
                self.found[f.family, f.verdict.name] += 1
                self.found[f.kind()] += 1
            if not bad or f.confirmed:
                g = f.group()
                self.groups[g] += 1
                if self.groups[g] > (20 if bad else self.a.per_group):
                    self.counts['findings of a full group'] += 1
                    return
            (self.ready if f.confirmed else self.fresh if bad else self.old).append(f)

    def pop(self):
        """The next finding to work on. What is worse than the base is judged
        alone at once, then reduced: the commit, the family and the group with
        the fewest reductions so far first."""
        with self.lock:
            if self.fresh:
                f = self.fresh.popleft()
            else:
                generating = self.generating()
                if generating and self.reducing >= max(1, self.jobs // 2):      # the others make new programs
                    return None
                for q, among in self.choices(generating):
                    if among:
                        break
                else:
                    return None
                f = min(among, key=self.urgency)
                q.remove(f)
                w = first_bad(f)
                self.started.update([w, (w, f.family), f.group(), f.verdict.name])
            self.reducing += 1
            return f

    def choices(self, generating):
        """(queue, the findings in it that are worth a reduction now), best
        first. A short run makes programs rather than look twice at one kind
        of finding; one of an hour or more does all of it."""
        brief = generating and not self.long
        yield self.ready, [f for f in self.ready if self.started[f.group()] < (1 if brief else 3)]
        if not brief:
            new = [f for f in self.old if not self.started[f.group()]]
            yield self.old, [f for f in new if f.verdict.name in ('CRASH', 'BACKENDS')]
            yield self.partial, self.partial
            yield self.old, new
            yield self.ready, self.ready
            yield self.old, self.old

    def generating(self):
        """The last quarter of the time belongs to the findings, less when they need less."""
        if self.hard and not self.exhausted:
            need = max(2 * self.a.reduce_seconds, len(self.ready + (self.old if self.long else [])) * 20 / self.jobs)
            self.exhausted = time.monotonic() > self.hard - min(self.a.minutes * 15, need)
        return not self.exhausted

    def budget(self, f):
        """Seconds for one reduction: what is worse than the base gets little at first,
        so that each cause is seen before one of them is perfect."""
        if not self.hard:
            return self.a.reduce_seconds
        left = max(1.0, self.hard - time.monotonic())
        if f.key:                                       # goes on: there is nothing else to do
            return min(left, self.a.reduce_seconds * f.rounds)
        if f.verdict.name not in BAD:
            return min(left, self.a.reduce_seconds)
        return min(left, self.a.reduce_seconds, 20.0, max(10.0, left * self.jobs / (len(self.ready) + 1)))

    def urgency(self, f):
        w = first_bad(f)
        common = f.verdict.name in ('SILENT', 'LOUD')           # after CRASH and BACKENDS
        return common, self.started[w] if w else 0, self.started[w, f.family], self.started[f.group()], self.started[f.verdict.name]

    def queued(self):
        return len(self.fresh) + len(self.ready) + len(self.partial) + len(self.old)

    def next_batch(self):
        with self.lock:
            if not self.generating():
                return None
            if self.a.count is not None and self.made.total() >= self.a.count:
                self.exhausted = True
                return None
            # The families take turns. When it is the time that ends the run, one that
            # found a REGRESSION gets three, one that found a LOUD->SILENT two.
            name = min(self.a.families, key=lambda f: self.turns[f])
            many = 3 if self.found[name, 'REGRESSION'] else 2 if self.found[name, 'LOUD->SILENT'] else 1
            self.turns[name] += 1 / many if self.hard else 1
            self.made[name] += 1
            return name, self.a.seed + self.made[name] - 1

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
                elif not self.queued() and not self.active and not self.reducing:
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

    @contextlib.contextmanager
    def timed(self, what):
        t = time.monotonic()
        try:
            yield
        finally:
            with self.lock:
                self.seconds[what] += time.monotonic() - t

    def late(self):
        return self.hard is not None and time.monotonic() > self.hard

    # -- one batch
    def batch(self, family, seed):
        with self.timed('g++ and clang++ on batches'):
            cases = families.batch(family, seed)
            answers = self.refs.validate(cases)
        counts = Counter(batches=1)
        self_checks = len(answers)
        seen = set()
        for backend in self.a.backend if answers else ():
            counts[f'checks compared ({backend})'] += len(answers)
            with self.timed('tip and base on batches'):
                bad = failing_checks(self.tip, self.work, cases, answers, backend, self.a.target, counts)
                old = {}
                if bad and self.base:
                    old = failing_checks(self.base, self.work, cases, {k: answers[k] for k in bad}, backend, self.a.target, counts,
                                         every=True)
            for k in sorted(set(bad) - seen):
                seen.add(k)
                self.suspect(family, seed, cases, answers, set(bad), k, backend, bad[k], old.get(k), counts)
        with self.lock:
            self.counts.update(counts)
            self.per_family[family] += self_checks

    def suspect(self, family, seed, cases, answers, bad, k, backend, tip, base, counts):
        """A check that is wrong in its batch: what is it as a program of its own?"""
        ref = engine.Outcome('ran', 42, answers[k])
        guess = engine.Verdict(engine.name_verdict(tip, (base or ref) if self.base else None, ref if backend != 'interp' else None, ref),
                               backend, self.a.target, tip, None, None, ref)
        counts['wrong in a batch: ' + guess.name] += 1
        check = cases[k[0]].checks[k[1]]
        probe = Finding(family, '', '', guess, check)
        with self.lock:
            full = self.found[probe.kind()] >= 20 if guess.name in BAD else self.groups[probe.group()] >= self.a.per_group
            if full:
                counts['findings of a full group'] += 1
                return
        text, _ = render(cases, {k})
        f = Finding(family, f'{family}:{seed} check {k[0]}.{k[1]}', text, guess, check)
        f.answer = engine.expected(answers, {k})
        f.batch = lambda: self.beside(cases, answers, bad, k, tip, backend)
        self.push(f)

    def beside(self, cases, answers, bad, k, tip, backend):
        """(program, answer) with the check `k` among others of its batch, which
        may be what makes it wrong: an instance made earlier, an answer kept.
        The others are there and do not run: those of its own case, or all that
        were beside it. What the base refuses would hide what it says about `k`."""
        def base_without(checks, kinds):
            off = failing_checks(self.base, self.work, cases, {q: answers[q] for q in checks}, backend, self.a.target, Counter(), every=True) \
                if self.base else {}
            return checks - {q for q, o in off.items() if o.kind in kinds} | {k}
        right = engine.expected(answers, {k})

        def verdict(checks):
            v = self.judge.verdict(render(cases, checks, {k})[0], right)
            return v and v.name
        for near in ({q for q in tip.beside if q[0] == k[0]}, set(tip.beside)):
            near = base_without(near, ('refused', 'crash'))
            name = verdict(near)
            if name:
                near = smaller(near, k, lambda checks: verdict(checks) == name)
                yield render(cases, near, {k})[0], right
        near = base_without(set(answers) - bad | {k}, engine.LOUD_KINDS + ('ran', 'died'))
        yield render(cases, near)[0], engine.expected(answers, near)

    def confirm(self, f):
        """The verdict of the finding as a program of its own, or beside others of
        its batch when only that shows it, against what g++ and clang++ say about
        that very program. False when there is none."""
        v = self.against_references(f.text, f.answer)
        if v is None:
            self.count('wrong in the batch, right alone')
            for text, answer in f.batch():
                w = self.against_references(text, answer)
                if w and (v is None or w.name in BAD):
                    v, f.text, f.together = w, text, True
                if w and (w.name in BAD or f.verdict.name not in BAD):
                    break
            if v is None:
                self.count('wrong once, right when run again')
        if not v:
            return False
        self.count(v.name)
        f.verdict = f.generated = v
        f.confirmed = True
        if v.name in BAD and v.backend in self.bisected:
            v.first_bad = self.bisection.find(self.work, f.text, v)
        return True

    def against_references(self, text, answer):
        """The verdict, None when tip is right, False when the program proves
        nothing. `answer`: what it should print, from the batch, to ask tip first."""
        if self.judge.verdict(text, answer) is None:
            return None
        ref = self.refs.answer(text, strict=True)
        if ref is None:
            self.count('findings the sanitizers or -O2 object to')
            return False
        return self.judge.verdict(text, ref)

    def work_on(self, f):
        old = f.verdict.name not in BAD
        if not f.confirmed:
            with self.timed('judging alone'):
                if not self.confirm(f):
                    return
            if not old:
                return self.push(f)
        with self.timed('reducing'):
            self.reduce(f)

    def count(self, what, n=1):
        with self.lock:
            self.counts[what] += n

    # -- one reduction
    def reduce(self, f):
        tries, before = 0, f.reduced
        f.rounds += 1
        if f.verdict.name in BAD or not self.a.no_reduce_old:
            f.reduced, tries, f.finished = reducer.reduce_text(
                f.reduced or f.text, lambda t, quick: not self.late() and self.judge.same(t, f.verdict, quick) is not None, self.budget(f))
            f.tries += tries
        text = f.reduced or f.text
        v = self.judge.same(text, f.verdict) or self.judge.same(text, f.verdict)
        if v is None:                                   # not stable: count it, or keep what was reported before
            self.count('findings that did not repeat')
            f.reduced = before
            return
        f.verdict = v
        if f.verdict.first_bad and f.verdict.first_bad.bad:
            f.history, blame = self.bisection.history(self.work, text, f.verdict)
            f.verdict.first_bad = blame or f.verdict.first_bad
        phase = self.phase(text, f.verdict)
        sig = f.signature(phase)
        with self.lock:
            self.counts['programs tried by the reducer'] += tries
            same = self.reports.pop(f.key, []) if f.key else [f]    # those with the same signature move with it
            if self.is_known(sig, f.finished):
                self.known_hits[sig] += len(same)
                return
            if f.finished or f.verdict.name not in BAD or not self.hard or f.rounds > 2:
                pass
            elif f.key or (first_bad(f), sig) not in self.reports:  # one of a signature goes on
                self.partial.append(f)
            for g in same:
                g.key = first_bad(f), sig
            self.reports.setdefault((first_bad(f), sig), []).extend(same)
            due = time.monotonic() > self.due
            if due:
                self.due = time.monotonic() + 1e9
        if due:
            t = time.monotonic()
            self.write_report()
            self.due = time.monotonic() + max(15, 30 * (time.monotonic() - t))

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
        for f in list(self.fresh) + self.ready:
            k = (first_bad(f) if f.confirmed else 'not judged alone', f.group())
            n[k] += 1
            one.setdefault(k, f)
        return n, one

    def write_report(self, final=False):
        with self.lock:
            rows = self.findings()
            text = self.report(rows, final)
            files = {}
            for where, sig, best, fs in rows:
                name = sig_id(where + sig)
                files[name + '.cpp'] = header(sig, best) + (best.reduced or best.text)
                files[name + '.orig.cpp'] = header(sig, best, best.generated) + best.text
            if final:
                for k, f in self.waiting()[1].items():
                    files[f'unreduced-{sig_id(k[0] + k[1])}.cpp'] = header(k[1], f) + f.text
            for name in self.files - set(files):                    # a signature that changed since
                os.unlink(os.path.join(self.a.out, name))
            self.files = set(files)
            for name, body in files.items():
                write_if_new(os.path.join(self.a.out, name), body)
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
        L += ['| verdict | failing checks in the batches (first guess) | judged as a program | signatures reported |', '|---|---|---|---|']
        L += [f'| {n} | {self.counts["wrong in a batch: " + n]} | {self.counts[n]} | {names[n]} |' for n in engine.SEVERITY]
        L += ['', '| count | |', '|---|---|']
        merged = self.counts + self.refs.counts
        L += [f'| {k} | {merged[k]} |' for k in sorted(merged) if k not in engine.SEVERITY and not k.startswith('wrong in a batch: ')]
        if self.known_hits:
            L.append(f'| findings with a known signature | {sum(self.known_hits.values())} |')
        L.append(f'| reductions left in the queue | {self.queued()} |')
        L += ['', 'Seconds of the jobs: ' + ', '.join(f'{k} {v:.0f}' for k, v in self.seconds.most_common())]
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
        if len(rows) > 5:
            L += ['| section | verdict | family | findings | message | tokens |', '|---|---|---|---|---|---|']
            L += [f'| {sig_id(w + s)} | {b.verdict.name} | {b.family} | {len(fs)} | {b.verdict.message().replace("|", " / ")[:110]} | '
                  f'{len(reducer.tokens(reducer.body_of(b.reduced or b.text)))} |' for w, s, b, fs in rows]
            L.append('')
        together = [(w, s) for w, s, b, fs in rows if any(f.together for f in fs)]
        if together:
            L += ['Right as a program of their own, wrong beside other declarations of the batch: ' + ', '.join(sig_id(w + s) for w, s in together) + '.', '']
        last = None
        for where, sig, b, fs in rows:
            if where and where != last and b.verdict.name in BAD:
                L += [f'# First bad: {where} {subject(where)}', '']
                last = where
            v = b.verdict
            L += [f'## {v.name}: {v.message()} ({sig_id(where + sig)})', '', f'`{sig}`', '',
                  f'{len(fs)} finding(s); first {fs[0].origin}; '
                  + ('**right alone, wrong beside other declarations**; ' if b.together else '')
                  + ('reduced' if b.finished else 'reduced as far as the time allowed' if b.reduced else 'NOT reduced') + f' in {b.tries} tries', '', '```cpp',
                  reducer.body_of(b.reduced or b.text), '```', '',
                  '```', f'g++, clang++: rc={v.ref.rc} {short(v.ref.out)!r}', f'tip  ({v.backend}): {describe(v.tip)}']
            if v.base:
                L.append(f'base ({v.backend}): {describe(v.base)}')
            if v.interp and v.backend != 'interp':
                L.append(f'tip  (interp): {describe(v.interp)}')
            L += ['```', '']
            if len(b.history) > 2:
                L += ['The binaries of the series change their mind: ' + ', '.join(f'{s} from {n}' for n, s in b.history) + '.', '']
        if waiting:
            L += ['# Worse than the base, not reduced', '', '| findings | first bad | group | one of them | its program |', '|---|---|---|---|---|']
            L += [f'| {n} | {k[0]} | `{k[1].replace("|", " / ")}` | {one[k].origin} | unreduced-{sig_id(k[0] + k[1])}.cpp |' for k, n in waiting.most_common()]
        return '\n'.join(L) + '\n'

    def stop(self, signum, frame):
        """Ctrl-C or SIGTERM: end now, with a report. A second one kills."""
        self.hard = time.monotonic()
        signal.signal(signum, signal.SIG_DFL)

    def go(self):
        try:
            self.setup()
            for s in (signal.SIGINT, signal.SIGTERM):
                signal.signal(s, self.stop)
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
                  + ', '.join(f'{n} {c["wrong in a batch: " + n]}' for n in engine.SEVERITY if c["wrong in a batch: " + n]) + f'; signatures {len(self.reports)}, queue {self.queued()}', flush=True)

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


def smaller(checks, k, test):
    """The checks without the cases, then without the checks, that `test` does
    not need; `k` stays."""
    for part in (lambda q: q[0], lambda q: q):
        parts = sorted({part(q) for q in checks} - {part(k)})
        size = len(parts)
        while size and parts:
            i = 0
            while i < len(parts):
                rest = parts[:i] + parts[i + size:]
                fewer = {q for q in checks if part(q) in rest or part(q) == part(k)}
                if test(fewer):
                    parts, checks = rest, fewer
                else:
                    i += size
            size //= 2
    return checks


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
        out = engine.run_process(['git', 'log', '-1', '--format=%s', m.group(1)], 10, cwd=HERE)[1] if m else ''
        return out.encode('latin1').decode('utf-8', 'replace').strip().replace('|', '\\|')
    except OSError:
        return ''


def describe(o):
    if o.kind == 'ran':
        return f'rc={o.rc} {short(o.out)!r}'
    msg = engine.first_message(o.msg)
    return f'{o.kind}: {short(msg, 300)}' + (f' after {short(o.out)!r}' if o.out.strip() else '')


def header(sig, f, v=None):
    """`v`: the verdict of the program that follows."""
    v = v or f.verdict
    start = f'// {sig}\n// found by tools/diff-fuzz.py, {f.origin}\n'
    if not f.confirmed:
        return start + '// not judged as a program of its own\n'
    return (start + f'// right: {short(v.ref.out)!r} rc={v.ref.rc}\n'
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
    if not os.path.isfile(path):
        raise SystemExit(f'diff-fuzz: no file {path}')
    with open(path) as fd:
        return {l.rstrip('\n') for l in fd if l.strip() and not l.startswith('#')}


def check_binary(c, work, backends, target):
    """A binary that cannot run the prelude would make every answer wrong; so
    would one without the runtime library of generated C."""
    if not os.path.isfile(c.path) or not os.access(c.path, os.X_OK):
        raise SystemExit(f'diff-fuzz: {c.name}: {c.path} is no program')
    with Source(work, engine.PRELUDE + 'int main() { pf("%d%s", 4, "x"); return 42; }\n') as path:
        for backend in backends:
            try:
                r = c.run(path, backend, target)
            except OSError as e:
                raise SystemExit(f'diff-fuzz: {c.name}: cannot run {c.path}: {e.strerror}')
            if (r.kind, r.rc, r.out) != ('ran', 42, '4x'):
                raise SystemExit(f'diff-fuzz: {c.name}: {c.path} does not run a simple program ({backend}): {r!r}')


def seed(s):
    return int(time.strftime('%Y%m%d')) * 100000 if s == 'today' else int(s)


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
                check_binary(c, work, a.backend, a.target)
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
        q.add_argument('--seed', type=seed, default=1, help='the first seed; `today` makes one from the date')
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
    q.add_argument('--reduce-old', action='store_true', help='look at old defects also in a run of less than an hour with a base')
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
