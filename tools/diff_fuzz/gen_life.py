"""Family `life`: how many objects there are and in which order they begin and
end. S writes a word for everything that happens to it. No program returns a
named local of class type or throws an S: how often those are copied is the
compiler's choice. No function takes an S by value: whether a parameter ends
when the function returns or with the full-expression is its choice too.
No list leaves out an element whose default member initializer binds a temporary
to a reference or an initializer_list, and no element is `A{S(1)}` with such a member:
g++ 13 and clang++ 18 end that temporary too early ([class.temporary]/6, CWG 1815)."""
from engine import Case

S = ('struct S { int v; S(int x) : v(x) { if (x == 99) { pf("T "); throw 1; } pf("+%d ", x); } S(const S& o) : v(o.v) { pf("c%d ", v); } S(S&& o) : v(o.v) { pf("m%d ", v); } '
     'S& operator=(const S& o) { v = o.v; pf("=%d ", v); return *this; } S& operator=(S&& o) { v = o.v; pf("~%d ", v); return *this; } ~S() { pf("-%d ", v); v = -1; } };')
HELP = ('using IL = std::initializer_list<S>; struct Tr { const char* s; ~Tr() { pf("%s ", s); } }; int one = 1, zero = 0; int val(const S& s) { return s.v; } '
        'const S& same(const S& s) { return s; } S make(int k) { Tr t{"mk"}; return S(k); }')


BINDS = ('const S&', 'S&&', 'IL')


class Gen:
    def __init__(self, R):
        self.R = R
        self.k = 9
        self.throws = 0
        self.types = {}             # aggregate -> [(type, bound, default, name)]
        self.names = []
        self.classes = []

    def id(self):
        self.k += 1
        if self.k == 99:
            self.k += 1
        return self.k

    def s(self, d=2):
        """An expression of the type S."""
        R = self.R
        x = R.random()
        if self.throws and x < .1:
            self.throws -= 1
            return 'S(99)'
        if d <= 0 or x < .5:
            return R.choice(['S({})', 'S({})', 'S{{{}}}', 'make({})']).format(self.id())
        a = self.s(d - 1)
        return R.choice([f'(one ? {a} : {self.s(d - 1)})', f'(zero ? {a} : {self.s(d - 1)})', f'S(val({a}) + 100)', f'({a}, {self.s(d - 1)})', f'S(same({a}))', 
                         f'S(static_cast<S&&>({a}))', f'S({a})', f'make(val({a}))'])

    def il(self):
        return '{' + ', '.join(self.s(1) if self.R.random() < .85 else str(self.id()) for _ in range(self.R.randint(1, 3))) + '}'

    def binds(self, t):
        """Does the initialization of a `t` bind a temporary to a member?"""
        return t in BINDS or any(self.binds(f[0]) for f in self.types.get(t, []))

    def needed(self, f):
        """Must a list have an element for the field `f`?"""
        t, _, default, _ = f
        if default:
            return self.binds(t)
        return t in ('const S&', 'S&&', 'S') or any(self.needed(g) for g in self.types.get(t, []))

    def value(self, t, bound=0, d=2):
        R = self.R
        if bound:
            n = bound if self.needed((t, 0, '', '')) else R.choice([bound, bound, R.randint(1, bound)])
            return '{' + ', '.join(self.value(t, 0, d - 1) for _ in range(n)) + '}'
        if t in ('S', 'const S&'):
            return self.s(d) if R.random() < .85 else str(self.id())
        if t == 'S&&':
            return f'S({self.id()})'
        if t == 'IL':
            return self.il()
        if t == 'int':
            return str(self.id()) if R.random() < .6 else f'val({self.s(1)})'
        if t in self.classes:
            return R.choice([f'{t}{self.il()}', self.il(), f'{t}({self.id()})'])
        return self.braces(t, d - 1)

    def braces(self, t, d=2):
        if t == 'S':
            return '{' + str(self.id()) + '}'
        if t in self.classes:
            return self.il()
        fs = self.types[t]
        must = max([i + 1 for i, f in enumerate(fs) if self.needed(f)] + [0])
        n = self.R.randint(must, len(fs))
        b = '{' + ', '.join(self.value(f[0], f[1], d) for f in fs[:n]) + '}'
        return (t if self.R.random() < .25 and not self.binds(t) else '') + b

    def world(self):
        R = self.R
        decls = [S, HELP]
        if R.random() < .5:
            decls.append('struct L { S s; int n; L(IL l) : s((int)l.size() + 200), n(0) { for (auto& e : l) { pf("e%d ", e.v); n += e.v; } } L(int k) : s(k), n(1) {} ~L() { pf("~L "); } }; void show(const L& l) { pf("L%d,%d ", l.s.v, l.n); }')
            self.classes.append('L')
        for k in range(R.randint(2, 4)):
            n = f'A{k}'
            fields = []
            base = R.choice(self.names) if self.names and R.random() < .2 else None
            if base:
                fields.append((base, 0, '', ''))
            text = []
            for j in range(R.choice([1, 2, 2, 3])):
                t = R.choice(['S', 'S', 'const S&', 'const S&', 'S&&', 'IL', 'IL', 'int'] + self.names * 2 + self.classes)
                b = R.choice([0, 0, 0, 0, 2]) if t in ('S', 'IL', 'int') or t in self.names else 0
                init = f' = {self.value(t, b, 1)}' if R.random() < .3 else ''
                fields.append((t, b, init, f'f{j}'))
                text.append(f'{t} f{j}{f"[{b}]" if b else ""}{init};')
            self.types[n] = fields
            self.names.append(n)
            decls.append(f'struct {n}{" : " + base if base else ""} {{ {" ".join(text)} }};')
            show = [f'show(static_cast<const {base}&>(o));'] if base else []
            for t, b, _, f in fields:
                if not f:
                    continue
                e = f'o.{f}' + ('[i]' if b else '')
                if t in ('S', 'const S&', 'S&&'):
                    p = f'pf("%d ", {e}.v);'
                elif t == 'int':
                    p = f'pf("%d ", {e});'
                elif t == 'IL':
                    p = f'for (auto& q : {e}) pf("%d ", q.v);'
                else:
                    p = f'show({e});'
                show.append(f'for (int i = 0; i < {b}; ++i) {{ {p} }}' if b else p)
            decls.append(f'void show(const {n}& o) {{ pf("[ "); {" ".join(show)} pf("] "); }}')
        decls.insert(2, 'void show(const S& s) { pf("[%d] ", s.v); }')
        return decls

    def statement(self):
        R = self.R
        t = R.choice(self.names * 2 + self.classes + ['S'])
        self.throws = 1 if R.random() < .25 else 0

        def plain():                        # a braced list without the type before it
            b = self.braces(t)
            return b[len(t):] if b.startswith(t + '{') else b
        i, j = plain(), plain()
        T = t + i
        ref = self.binds(t)
        mid = '{ Tr z{"|"}; }'
        late = '' if ref else 'show(*a); '  # its references may be gone by now
        p, q, r = self.s(), self.s(), self.s(1)
        n1, n2 = self.id(), self.id()
        return 'try { ' + R.choice([
            f'{t} a{R.choice(["", " = "])}{i}; {mid} show(a);',
            f'{t} a = {T}; {mid} show(a);',
            f'const {t}& a = {T}; {mid} show(a);',
            f'{t}&& a = {T}; {mid} show(a);',
            f'auto a = {T}; {mid} show(a);',
            f'{t} a[2] = {{{i}, {j}}}; {mid} show(a[0]); show(a[1]);',
            f'{t} a[1] = {{{i}}}; {mid} show(a[0]);',
            f'for (int q = 0; q < 3; ++q) {{ {t} a = {i}; if (q == {R.randint(0, 2)}) {R.choice(["continue", "break"])}; show(a); }}',
            f'show({T}); {mid}',
            f'int q = 0; again: {{ {t} a = {i}; show(a); if (q++ < 1) goto again; }} {mid}',
            f'if (const {t}& a = {T}; one) {{ show(a); }} {mid}',
            f'{t} a = {i}, b = {j}; {mid} show(b);',
            f'const {t}& a = one ? {T} : {t}{j}; {mid} show(a);',
            f'{t}* a = new {T}; {mid} {late}delete a;',
            f'{t}* a = new {t}[2]{{{i}, {j}}}; {mid} delete[] a;',
            f'auto f = []() -> {t} {{ Tr z{{"r"}}; return {i}; }}; {{ {t} a = f(); {mid} {late.replace("*a", "a")}}}',
            f'auto f = [a = {T}] {{ return 1; }}; {mid} f();',
            f'auto f = [](const {t}& a) {{ Tr z{{"p"}}; show(a); }}; f({i}); {mid}',
            f'auto f = [](int q) {{ {t} a = {i}; if (q) return 1; show(a); return 0; }}; f(0); f(1);',
            f'{t} a = {i}; show(a); throw 2;',
            f'struct M {{ {t} m; S t; M() : m{i}, t({n1}) {{ pf("B "); }} ~M() {{ pf("~M "); }} }}; {{ M a; }} {mid}',
            f'struct M {{ {t} m = {i}; S t{{{n1}}}; }}; {{ M a{{{i if ref else ""}}}; {mid} }}',
            f'switch ({t} a = {i}; one) {{ case 1: show(a); break; default: pf("d "); }}',
            f'struct M {{ S a{{{n1}}}; S b; S c{{{n2}}}; M(int k) : b(k ? 99 : 5) {{}} }}; M m({R.choice(["0", "1"])}); pf("%d ", m.b.v);',
            f'struct B {{ S x{{{n1}}}; ~B() {{ pf("~B "); }} }}; struct M : B {{ {t} m = {i}; ~M() {{ pf("~M "); }} }}; M m; B* p = &m; pf("%d ", p->x.v);',
            f'for (const S& e : {{{p}, {r}}}) {{ {mid} pf("%d ", e.v); }}',
            f'pf("%d ", val({p}) + 1); {mid} pf("%d ", val({q}));',
            f'S a({n1}); a = {p}; {mid} S b = a; b = static_cast<S&&>(a); show(b);',
            f'if (val({p}) > 0 && val({r}) > 0) {{ {t} a = {i}; {mid} }} else pf("no ");',
            f'int q = 0; while (q++ < 2) {{ S a({n1}); if (q == 1) continue; {t} b = {i}; show(b); }}',
            f'do {{ {t} a = {i}; show(a); break; }} while (one);',
            f'int k = [&] {{ S a({n1}); try {{ {t} b = {i}; return a.v; }} catch (int) {{ pf("C "); return -a.v; }} }}(); pf("%d ", k);',
            f'struct N {{ {t} m; int k; }}; N n{{{i}, 5}}; {mid} show(n.m); pf("%d ", n.k);',
            f'union U {{ int z; S s; U() : s({n1}) {{}} ~U() {{ s.~S(); }} }}; {{ U u; pf("%d ", u.s.v); }} {mid}',
            f'alignas(S) char raw[sizeof(S)]; S* p = new (raw) S({p}); {mid} pf("%d ", p->v); p->~S();',
            f'auto [x, y] = Pr{{{p}, {q}}}; {mid} pf("%d %d ", x.v, y.v);',
            f'const auto& [x, y] = Pr{{{p}, {q}}}; {mid} pf("%d %d ", x.v, y.v);',
            f'S a[2][2] = {{{{{p}, {r}}}, {{{q}, S({n1})}}}}; {mid} pf("%d ", a[1][0].v);',
        ]) + ' } catch (int) { pf("X "); }'


def generate(R):
    g = Gen(R)
    decls = g.world()
    decls.append('struct Pr { S a; S b; };')
    checks = []
    for _ in range(R.randint(7, 11)):
        g.k = 9
        checks.append(g.statement())
    if R.random() < .3:
        t = R.choice(g.names)
        g.k, g.throws = 9, 0
        decls.append(f'{t} g0 = {g.braces(t)};')
        checks.append('show(g0);')
    return Case(decls, checks, ['initializer_list', 'new'])
