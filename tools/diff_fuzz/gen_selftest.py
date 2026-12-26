"""The family of tools/diff-fuzz-selftest.sh: fixed cases, each about one of
the defects of fake_cpplet.py, and checks that no compiler may let through."""
from engine import Case

MARKS = ['regression', 'later', 'silent', 'loud', 'crash', 'backend']
NOISE = ['struct A { int a; A(int x) : a(x) {} };', 'template <class T> T twice(T t) { return t + t; }']


def cases(seed):
    """Seed 2 is the program that hangs: it alone costs many timeouts."""
    out = [Case(NOISE + [f'int mark_{m}() {{ return 777; }}'], ['pf("%d", twice(4));', f'A b(3); int k = b.a; pf("%d", mark_{m}());', 'pf("%d", A(5).a);']) for m in (MARKS if seed != 2 else ['hang'])]
    if seed == 2:
        return out
    out.append(Case(NOISE + ['int mark_beside() { return 777; }'], ['int neighbour = 3; pf("%d", twice(neighbour));', 'pf("%d", mark_beside());', 'pf("%d", A(6).a);']))
    out.append(Case(NOISE + ['int broken() { return undeclared_name; }'], [
        'pf("%d", 1);',
        'pf("%d", also_undeclared);',                                   # refused
        'pf("%d", broken());',                                          # its declaration is refused
        'pf("%d", (int)__GNUC__);',                                     # g++ 13, clang++ 4: they differ
        'int k = 2147483647; k += A(1).a; pf("%d", k);',            # undefined
        'pf("%d", 1); __builtin_trap();',                               # ends the program
    ]))
    # Nothing calls `never` once its check is dropped: then a compiler may refuse it or not.
    out.append(Case(NOISE + ['int mark_uncalled() { return 777; }', 'template <class T> int never(T t) { return t.nothing + mark_uncalled(); }'],
                    ['pf("%d", never(4));', 'pf("%d", twice(5));']))
    return out
