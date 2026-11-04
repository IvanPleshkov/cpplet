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
  1n. functions that GAIN ` no-body-called` or ` no-body-extern` (#1938: a CALLED Function with
     no body — a silently dropped body, which no Placeholder shows); a
     REJECT like view 1, closures judged on their total;
  3. NEW sites by (reason, file:line:col) absent from BASE — line shifts show
     up as a NEW/GONE pair at neighbouring lines; filter the `stderr (no
     decl)` and STEP-lambda `call target unresolved: ir::/semantics::`
     rows, which move with every edit of compiler.cpp.

A function is CONCRETE unless its `(Function …` header carries the
` dependent-key` token (retired by #1201 — the token is absent since; kept
for older dumps) — or unless the site is [temp.inst]/3-DEAD (#1398).
cpplet instantiates EVERY member of a class-template instance eagerly,
where [temp.inst]/3 instantiates a member function only when it is USED,
so a move-only instance grows bodies clang never builds and cpplet cannot
lower (since #1337 the implicitly-DELETED copy is FOUND and the use is a
loud Placeholder instead of a silent bitwise copy). Such a site is dead
when its enclosing function is a member of a class-template INSTANCE, its
reason is the deleted-COPY family (never the `move` spelling — a refused
MOVE means something did try to move, which is debt), and it is one of
  (i)  the reason names the class of one of the member's own `const E&`
       parameters (`vector<T>::push_back(const T&)`, `pair<A,B>::pair(
       const A&, const B&)`) — the signature demands that copy, so any
       call is ill-formed; or
  (ii) the member IS the instance's COPY ctor / COPY assignment (two
       params, `this` plus `(Reference (Struct <owner>))`).
Either way clang, compiling the same corpus, cannot have instantiated the
body — PROVIDED cpplet's own verdict is right, and the verdict IS the reason
string. So the bucket demands a POSITIVE, independent fact from the dump:
the class the reason names must itself have a DELETED copy constructor /
copy assignment operator, which `--dump-tree-ir` states since #1398 round 3
as a ` deleted` qualifier token on the `(Function` header (a user
`= delete`, or #1337's implicit deletion — `callable_select::
is_deleted_function`, src/ir/dump.cpp). Reading the ABSENCE of a `(Body`
instead — round 2 — was wrong: an `= default`ed copy member is body-less
too and a fully implicit one is not emitted at all, so `struct Outer { C2 m;
int w; };` over the mis-picked `struct C2 { C2(C2&); C2(const C2&); };` was
bucketed dead although the program CALLS the copy and clang accepts it
(review F5). With the positive fact a class cpplet merely MIS-PICKS the copy
for stays CONCRETE, so the judge can only be stricter than before #1398,
never looser, which is exactly the regression class the landing rule exists
to catch. The bucket is counted, printed on its own line and IGNORED by the
verdict, so a silent → loud conversion like #1337 does not read as a
regression. The twin implementation is the awk `dead_site` test in
tools/placeholder-census.sh — change BOTH.

Function names in the dump contain SPACES (`vector<unique_ptr<T,
default_delete<T>>, allocator<…>>::push_back`), so the header is parsed by
stripping the trailing qualifier words, not by `\S+` (which truncated every
templated name at its first `, ` and conflated unrelated functions).

TU-local names ($tuN::) are matched by source path when both dumps have a
sibling tu-list.txt, as self-interp-ladder.sh writes. For other layouts pass
--base-tus and --new-tus explicitly. Lists preserve the original command-line
order, one path per line; use the same path spelling/root in both lists.
Without either list, legacy ordinal matching is retained. A one-sided or
incomplete list is an error: guessing could hide a real regression (#2348).

For an audited canonical-name migration, --base-bodyless-name-map accepts an
explicit JSON object of old-to-new NON-lambda function names. It changes only
the identity used to compare bodyless functions, preserves every occurrence,
and refuses missing names or collisions. Supply it only after verifying the
declaration identities; there is no automatic namespace stripping.
"""
import argparse, collections, json, posixpath, re, sys
from pathlib import Path
from urllib.parse import quote

DEAD_REASON = re.compile(
    r'^(?:.* of )?(?P<cls>.+): (?:no callable copy constructor|deleted copy assignment)$')
QUALIFIERS = re.compile(
    r'(?: (?:constexpr|consteval|inline|virtual|deleted|dependent-key|no-body-called|no-body-extern|no-body))+$')
TU_REFERENCE = re.compile(r'\$tu([1-9][0-9]*)::')


def read_tus(path):
    paths = Path(path).read_text().splitlines()
    if not paths or any(not p.strip() for p in paths):
        raise ValueError(f'{path}: empty TU list or entry')
    paths = [posixpath.normpath(p) for p in paths]
    if len(set(paths)) != len(paths):
        raise ValueError(f'{path}: duplicate TU paths')
    return paths


def stable_tus(text, paths):
    if paths is None:
        return text

    def replace(match):
        index = int(match[1]) - 1  # stamp_tu_index uses command-line index + 1
        if index >= len(paths):
            raise ValueError(f'{match[0]} has no entry in the TU list')
        # Escape punctuation that the function/type-name readers interpret.
        return '$tu{' + quote(paths[index], safe='/.-_') + '}::'

    return TU_REFERENCE.sub(replace, text)


def owner_of(fn):
    """Everything left of the last TOP-LEVEL `::` (a `::` inside `<…>`
    belongs to a template argument), or '' when the name is unqualified.

    Constructors may repeat the fully qualified class name as their member
    name: `std::C<T>::std::C<T>`. Recognize that exact repetition before the
    namespace separators inside the member can overwrite the owner.
    """
    d = cut = 0
    for i, c in enumerate(fn):
        if c == '<':
            d += 1
        elif c == '>':
            d -= 1
        elif c == ':' and d == 0 and fn[i + 1:i + 2] == ':':
            owner, member = fn[:i], fn[i + 2:]
            if member == owner or member == '~' + owner:
                return owner
            cut = i
    return fn[:cut] if cut else ''


def ctor_names(owner):
    """Every spelling the dump can give `owner`'s CONSTRUCTOR. The header is
    `<class name>::<function name>`, and the class name may be qualified by
    namespaces and enclosing classes (`ir::StaticAssert`,
    `ir::Module::StaticLocalDtor`) while the constructor's own name is the
    bare LEAF (`StaticAssert`) — dropping that spelling silently unindexed
    every non-template move-only class (6 sites per TU, round 3)."""
    d = cut = 0
    for i, c in enumerate(owner):
        if c == '<':
            d += 1
        elif c == '>':
            d -= 1
        elif c == ':' and d == 0 and owner[i + 1:i + 2] == ':':
            cut = i
    leaf = owner[cut + 2:] if cut else owner
    return {owner, owner.split('<', 1)[0], leaf, leaf.split('<', 1)[0]}


def dead_site(fn, params, reason, deleted_ctor, deleted_assign,
              live_ctor=frozenset(), live_assign=frozenset()):
    """The [temp.inst]/3-dead predicate — see the module docstring."""
    m = DEAD_REASON.match(reason)
    if not m:
        return False
    owner = owner_of(fn)
    if not owner or '<' not in owner or not owner.endswith('>'):
        return False
    cls = m.group('cls')
    # The POSITIVE FACT: the dump must SAY the class's copy member is
    # deleted. No ` deleted` header for it -> cpplet mis-picked a copy that
    # exists, which is real, reachable debt.
    is_ctor = reason.endswith('copy constructor')
    if cls not in (deleted_ctor if is_ctor else deleted_assign):
        return False
    # The closing veto (round 3 review, F6): the dump spells `C&` and
    # `const C&` alike, so `C(C&) = delete` beside a LIVE `C(const C&)`
    # marks C deleted — a copy-shaped member of C the dump leaves UNMARKED
    # means a usable copy exists and the site is real debt.
    if cls in (live_ctor if is_ctor else live_assign):
        return False
    if ('(Reference (Struct %s))' % cls) in params[1:]:
        return True                                                     # (i)
    member = fn[len(owner) + 2:]
    return (member in (ctor_names(owner) | {'operator='})               # (ii)
            and len(params) == 2
            and params[1] == '(Reference (Struct %s))' % owner)


def param_type(text):
    """`(Param other (Reference (Struct X)))` -> `(Reference (Struct X))`.

    Trims to the type's OWN closing paren rather than to the end of the
    line: a BODY-LESS function — and a deleted special member is exactly
    that — closes on its last `(Param` line, so that line carries one extra
    `)` and a naive `[:-1]` produced `(Reference (Struct X)))`, which
    matched nothing (round 3: it unindexed every deleted copy member whose
    class has no other member printed after it)."""
    inner = text[len('(Param '):]
    inner = re.sub(r'^[A-Za-z_][A-Za-z0-9_]*', '', inner).lstrip()
    if not inner.startswith('('):
        return ''
    d = 0
    for i, c in enumerate(inner):
        if c == '(':
            d += 1
        elif c == ')':
            d -= 1
            if d == 0:
                return inner[:i + 1]
    return inner

def load(path, tu_paths=None):
    cur = None; dep = False; params = []; dele = False
    nobody = collections.Counter()  # #1938 — CALLED functions with no body
    nb_tokens = [0]                 # any ` no-body*` token at all (a #1938-aware dump)
    per_fn = collections.defaultdict(collections.Counter)
    dead_fn = collections.defaultdict(collections.Counter)
    lam = collections.Counter()
    sites = {}
    recs = []                       # (fn, params, reason, loc) — decided below
    # classes whose copy ctor / copy assignment the dump SAYS is deleted
    deleted_ctor = set(); deleted_assign = set()
    # classes with a copy-shaped member the dump leaves UNMARKED (F6 veto)
    live_ctor = set(); live_assign = set()

    def close():
        """Index the function just read: a class C copy ctor / copy assignment
        carrying the ` deleted` token proves C has NO usable copy here; the
        same shape WITHOUT the token proves a usable one exists (F6)."""
        if cur is None or len(params) != 2:
            return
        owner = owner_of(cur)
        if not owner or params[1] != '(Reference (Struct %s))' % owner:
            return
        member = cur[len(owner) + 2:]
        if member in ctor_names(owner):
            (deleted_ctor if dele else live_ctor).add(owner)
        elif member == 'operator=':
            (deleted_assign if dele else live_assign).add(owner)

    for line in open(path, errors='replace'):
        m = re.match(r'^\s*\((?:Function|Class) ([^(].*?)\s*$', line)
        if m:
            close()
            # A templated name carries spaces; strip the trailing qualifier
            # words instead of cutting at the first one — and read them,
            # they carry the ` deleted` fact.
            raw = stable_tus(m.group(1), tu_paths)
            q = QUALIFIERS.search(raw)
            quals = q.group(0) if q else ''
            cur = QUALIFIERS.sub('', raw)
            dep = 'dependent-key' in quals
            if re.search(r' no-body(?:-called|-extern)?\)?\s*$', line): nb_tokens[0] += 1
            if re.search(r' no-body-(?:called|extern)\)?\s*$', line): nobody[cur] += 1
            dele = ' deleted' in quals
            params = []
            continue
        t = line.strip()
        if t.startswith('(Param ') and t.endswith(')'):
            params.append(stable_tus(param_type(t), tu_paths)); continue
        p = re.search(r'\(Placeholder "([^"]*)"(?: @(\S+?))?\)', line)
        if p and cur is not None and not dep:
            recs.append((cur, params, stable_tus(p.group(1), tu_paths), p.group(2)))
    close()

    for fn, prm, reason, loc in recs:
        # #1398 — the eager-instantiation bucket, kept out of the debt.
        if dead_site(fn, prm, reason, deleted_ctor, deleted_assign,
                     live_ctor, live_assign):
            dead_fn[fn][reason] += 1
            continue
        per_fn[fn][reason] += 1
        if '__lambda_' in fn: lam[reason] += 1
        if loc: sites.setdefault((reason, loc), []).append(fn)
    return per_fn, lam, sites, dead_fn, (nobody, nb_tokens[0] > 0)

def remap_bodyless_base(base, current, path):
    def unique_object(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError('duplicate bodyless mapping key: ' + key)
            result[key] = value
        return result

    with open(path) as source:
        names = json.load(source, object_pairs_hook=unique_object)
    if not isinstance(names, dict) or not names:
        raise ValueError('bodyless name map must be a nonempty JSON object')
    if any(not isinstance(old, str) or not old or not isinstance(new, str) or not new
           for old, new in names.items()):
        raise ValueError('bodyless name map needs nonempty string names')
    if len(set(names.values())) != len(names):
        raise ValueError('bodyless name map targets must be unique')
    for old, new in names.items():
        if '__lambda_' in old or '__lambda_' in new:
            raise ValueError('bodyless name map cannot rename closures')
        if old not in base or new not in current:
            raise ValueError('bodyless mapping source or target is absent: ' + old + ' -> ' + new)
        if new in base:
            raise ValueError('bodyless mapping target already exists in baseline: ' + new)
    renamed = collections.Counter()
    for name, count in base.items():
        renamed[names.get(name, name)] += count
    for old, new in names.items():
        print('bodyless identity map (%d occurrence(s)): %s -> %s' % (base[old], old, new))
    return renamed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base')
    parser.add_argument('new')
    parser.add_argument('--base-tus', type=Path)
    parser.add_argument('--new-tus', type=Path)
    parser.add_argument('--base-bodyless-name-map', type=Path)
    args = parser.parse_args()
    base_tus = args.base_tus or Path(args.base).with_name('tu-list.txt')
    new_tus = args.new_tus or Path(args.new).with_name('tu-list.txt')
    use_base = args.base_tus is not None or base_tus.exists()
    use_new = args.new_tus is not None or new_tus.exists()
    if use_base != use_new:
        parser.error('TU lists must be supplied for both dumps or neither')
    try:
        a_paths = read_tus(base_tus) if use_base else None
        b_paths = read_tus(new_tus) if use_new else None
        a_fn, a_lam, a_sites, a_dead, (a_nb, a_aware) = load(args.base, a_paths)
        b_fn, b_lam, b_sites, b_dead, (b_nb, b_aware) = load(args.new, b_paths)
        if args.base_bodyless_name_map is not None:
            a_nb = remap_bodyless_base(a_nb, b_nb, args.base_bodyless_name_map)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    tot = lambda d: sum(sum(c.values()) for c in d.values())
    print("concrete Placeholders: base=%d new=%d" % (tot(a_fn), tot(b_fn)))
    print("[temp.inst]/3-dead (excluded from the verdict): base=%d new=%d"
          % (tot(a_dead), tot(b_dead)))
    gained = []
    for fn in set(a_fn) | set(b_fn):
        d = b_fn.get(fn, collections.Counter()) - a_fn.get(fn, collections.Counter())
        if d: gained.append((fn, d))
    non_lambda = [(fn, d) for fn, d in gained if '__lambda_' not in fn]
    print("\n== 1. functions GAINING a concrete Placeholder: %d non-lambda (%d incl. lambdas)"
          % (len(non_lambda), len(gained)))
    for fn, d in sorted(non_lambda):
        for txt, n in d.items(): print("  +%d  %s  ||  %s" % (n, fn[:90], txt[:90]))
    dead_gained = []
    for fn in set(a_dead) | set(b_dead):
        d = b_dead.get(fn, collections.Counter()) - a_dead.get(fn, collections.Counter())
        if d: dead_gained.append((fn, d))
    print("\n== 1d. [temp.inst]/3-dead functions gaining: %d — NOT a regression,"
          " these bodies are never instantiated by [temp.inst]/3 (#1398)"
          % len(dead_gained))
    for fn, d in sorted(dead_gained)[:20]:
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
    # 1n (#1938) — a body the lowering silently DROPPED is no Placeholder;
    # the dump marks the Function ` no-body-called` / ` no-body-extern` instead (src/ir/dump.cpp
    # `unexpectedly_bodyless` + a callee walk by pointer). A function that
    # GAINS it is a landing REJECT exactly like a gained Placeholder.
    # Closures renumber, so they are judged on their total, like view 2.
    nb_gain = b_nb - a_nb
    nb_non_lambda = sorted(fn for fn in nb_gain if '__lambda_' not in fn)
    nb_lam = lambda c: sum(v for fn, v in c.items() if '__lambda_' in fn)
    nb_lam_up = nb_lam(b_nb) > nb_lam(a_nb)
    print("\n== 1n. CALLED functions with no body (#1938): base=%d new=%d;"
          " gaining: %d non-lambda, closures %d -> %d"
          % (sum(a_nb.values()), sum(b_nb.values()), len(nb_non_lambda),
             nb_lam(a_nb), nb_lam(b_nb)))
    for fn in nb_non_lambda[:30]:
        print("  +%d  %s" % (nb_gain[fn], fn[:120]))
    # A BASE dumped by a binary older than #1938 carries no token at all, so
    # every called body-less function would read as a gain. Say so and keep
    # 1n out of the verdict instead of failing every first comparison.
    # (Any real dump of cpplet's own src/ carries dozens of ` no-body`
    # redeclarations, so a token-free BASE there means an old binary.)
    nb_judged = a_aware or not b_aware
    if not nb_judged:
        print("  (BASE carries no ` no-body*` token — dumped by a binary"
              " older than #1938; view 1n NOT judged: re-dump BASE)")
    nb_fail = nb_judged and (nb_non_lambda or nb_lam_up)
    sys.exit(1 if non_lambda or up or nb_fail else 0)

if __name__ == '__main__':
    main()
