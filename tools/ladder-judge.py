#!/usr/bin/env python3
"""ladder-judge.py BASE.ir NEW.ir — the per-FUNCTION judge for a whole-program
ladder (or a single-TU --dump-tree-ir): the rule since 2026-09-06 is that a
key / lookup / IR change lands only when NO pre-existing function GAINS a
concrete Placeholder, never on the pair total (the #1192 lesson: the total
fell by 52 while ten real regressions hid inside it; the #1203 landing: +1
own code, attributed). Three views, all from the same two dumps:

  1. functions that GAIN a concrete Placeholder (matched by NAME; a
     `__lambda_N` name is unstable across builds — closures renumber when
     a decoy disappears — so lambdas are judged by view 2, not by view 1);
  2. the multiset of Placeholder REASONS inside all closures: a reason with
     MORE occurrences in NEW than in BASE is a real gain, a "+N __lambda_K"
     row in view 1 with an unchanged multiset is renumbering;
  3. NEW sites by (reason, file:line:col) absent from BASE — line shifts show
     up as a NEW/GONE pair at neighbouring lines; filter the `stderr (no
     decl)` and STEP-lambda `call target unresolved: ir::/semantics::`
     rows, which move with every edit of compiler.cpp.

A function is CONCRETE unless its `(Function …` header carries the
` dependent-key` token (retired by #1201 — the token is absent since; kept
for older dumps)."""
import re, sys, collections

def load(path):
    cur = None; dep = False
    per_fn = collections.defaultdict(collections.Counter)
    lam = collections.Counter()
    sites = {}
    for line in open(path, errors='replace'):
        m = re.match(r'^\s*\((?:Function|Class) (\S+)(.*)$', line)
        if m:
            cur = m.group(1); dep = 'dependent-key' in m.group(2); continue
        p = re.search(r'\(Placeholder "([^"]*)"(?: @(\S+?))?\)', line)
        if p and cur is not None and not dep:
            reason = p.group(1)
            per_fn[cur][reason] += 1
            if '__lambda_' in cur: lam[reason] += 1
            if p.group(2): sites.setdefault((reason, p.group(2)), []).append(cur)
    return per_fn, lam, sites

def main():
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(2)
    a_fn, a_lam, a_sites = load(sys.argv[1]); b_fn, b_lam, b_sites = load(sys.argv[2])
    tot = lambda d: sum(sum(c.values()) for c in d.values())
    print("concrete Placeholders: base=%d new=%d" % (tot(a_fn), tot(b_fn)))
    gained = []
    for fn in set(a_fn) | set(b_fn):
        d = b_fn.get(fn, collections.Counter()) - a_fn.get(fn, collections.Counter())
        if d: gained.append((fn, d))
    non_lambda = [(fn, d) for fn, d in gained if '__lambda_' not in fn]
    print("\n== 1. functions GAINING a concrete Placeholder: %d non-lambda (%d incl. lambdas)"
          % (len(non_lambda), len(gained)))
    for fn, d in sorted(non_lambda):
        for txt, n in d.items(): print("  +%d  %s  ||  %s" % (n, fn[:90], txt[:90]))
    up = {k: b_lam[k] - a_lam[k] for k in b_lam if b_lam[k] > a_lam.get(k, 0)}
    print("\n== 2. closures' reason multiset: base=%d new=%d; reasons with MORE in new: %d"
          % (sum(a_lam.values()), sum(b_lam.values()), len(up)))
    for k, v in sorted(up.items(), key=lambda kv: -kv[1])[:20]: print("  +%d %s" % (v, k[:100]))
    noise = ('stderr (no decl)', 'call target unresolved: ir::', 'call target unresolved: semantics::')
    new = [(k, v) for k, v in b_sites.items() if k not in a_sites]
    gone = [k for k in a_sites if k not in b_sites]
    subst = [(k, v) for k, v in new if not any(n in k[0] for n in noise)]
    print("\n== 3. new sites: %d (gone: %d); excluding the line-shift noise: %d" % (len(new), len(gone), len(subst)))
    for (reason, loc), fns in sorted(subst)[:30]:
        print("  NEW %s | %s | in %s" % (loc, reason[:70], ",".join(f[:50] for f in fns[:2])))
    sys.exit(1 if non_lambda or up else 0)

if __name__ == '__main__':
    main()
