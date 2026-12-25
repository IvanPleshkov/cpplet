"""Family `lambda`: captures, nesting, generic lambdas, decltype of captures."""
from engine import Case

PRE = ['template <class A, class B> constexpr int Same = 0; template <class A> constexpr int Same<A, A> = 1;', 'template <int N> struct Iq { static constexpr int m = N; };',
       'int pick(int&) { return 1; } int pick(const int&) { return 2; } int pick(int&&) { return 3; }', 'int gv = 4; const int gc = 5; template <int N> int nf(int q) { return N + q; }',
       'int cp = 0; struct S { int v; S(int a) : v(a) {} S(const S& o) : v(o.v) { cp += 1; } S(S&& o) : v(o.v) { cp += 100; o.v = -1; } }; struct Ag { int a; int b; };',
       'template <class F> int call(F f) { return f(); } template <class F, class... A> int with(F&& f, A... a) { return f(a...); }',
       'template <class... F> struct Ov : F... { using F::operator()...; }; template <class... F> Ov(F...) -> Ov<F...>;']


class Gen:
    def __init__(self, R):
        self.R = R
        self.n = 0

    def new(self):
        self.n += 1
        return f'v{self.n}'

    def use(self, scope):
        """An int expression over the variables in scope: (name, kind)."""
        R = self.R
        if not scope:
            return str(R.randint(1, 9))
        n, k = R.choice(scope)
        # 'cint', an int behind a reference to const: its copy in a closure is const, no `++` ([expr.prim.lambda.capture]/10)
        return R.choice({
            'cint': [n, f'{n} * 2', f'pick({n})', f'Same<decltype(({n})), const int&>', f'(int)sizeof({n})', f'[&] {{ return {n}; }}()', f'[{n}] {{ return {n} + 1; }}()', f'[&{n}] {{ return pick({n}); }}()',
                     f'[=]() mutable {{ return pick({n}); }}()', f'[z = {n}]() mutable {{ return ++z; }}()'],
            'const': [n, f'{n} + 1', f'Iq<{n}>::m', f'Iq<{n} * 2>::m', f'nf<{n}>({n})', f'(int)sizeof(int[{n}])', f'Iq<({n} > 1)>::m', f'pick({n})', f'Same<decltype({n}), const int>', f'({n})', f'[&] {{ return {n}; }}()',
                      f'[=] {{ return {n} * 2; }}()', f'Same<decltype(({n})), const int&>'],
            'int': [n, n, f'{n} * 2', f'pick({n})', f'pick(({n}))', f'Same<decltype({n}), int>', f'Same<decltype(({n})), int&>', f'Same<decltype(({n})), const int&>', f'(int)sizeof({n})', f'[&] {{ return {n}; }}()',
                    f'[{n}] {{ return {n} + 1; }}()', f'[&{n}] {{ return pick({n}); }}()', f'[=]() mutable {{ return ++{n}; }}()', f'[z = {n}] {{ return z; }}()'],
            'S': [f'{n}.v', f'[&] {{ return {n}.v; }}()', f'[=] {{ return {n}.v; }}()', f'[{n}] {{ return {n}.v; }}()', f'[z = {n}] {{ return z.v; }}()', f'Same<decltype({n}), S>'],
            'arr': [f'{n}[1]', f'(int)sizeof({n})', f'[=] {{ return {n}[0]; }}()', f'[&] {{ return {n}[1]; }}()', f'[{n}] {{ return (int)sizeof({n}); }}()'],
            'ag': [f'{n}.b', f'[=] {{ return {n}.a; }}()', f'[&{n}] {{ return {n}.b; }}()'],
            'fn': [f'{n}(3)'],
            'ptr': [f'*{n}', f'[=] {{ return *{n}; }}()', f'[{n}] {{ return {n}[0]; }}()'],
        }[k])

    def stm(self, scope, inside, d):
        R = self.R
        y = self.new()
        x = R.randrange(16)
        ints = [n for n, k in scope if k == 'int']
        readable = [(n, k) for n, k in scope if k in ('int', 'cint')]
        consts = [n for n, k in scope if k == 'const']
        if x < 2:
            s = f'int {y} = {self.use(scope)};'
            scope.append((y, 'int'))
            return s
        if x < 4:
            s = f'{R.choice(["constexpr int", "const int", "constexpr auto", "const auto", "static constexpr int"])} {y} = {R.choice(["2", "3", "Iq<2>::m", "1 + 1"] + consts)};'
            scope.append((y, 'const'))
            return s
        if x < 7:
            s, k = {4: (f'S {y}({self.use(scope)});', 'S'), 5: (f'int {y}[2] = {{{self.use(scope)}, {self.use(scope)}}};', 'arr'), 6: (f'Ag {y}{{{self.use(scope)}, 7}};', 'ag')}[x]
            scope.append((y, k))
            return s
        if x == 7 and ints and not inside:
            return f'{R.choice(ints)} += {self.use(scope)};'
        if x == 8 and readable:
            n, k = R.choice(readable)
            s = f'decltype({n}) {y} = 3; r += pick({y});'
            scope.append((y, k))
            return s
        if x == 9 and consts:
            c = R.choice(consts)
            return R.choice([f'static_assert({c} > 0);', f'if constexpr ({c} == 2) r += 20; else r += 30;', f'switch (r % 3) {{ case {c}: r += 7; break; default: r += 1; }}', f'int {y}[{c}] = {{}}; r += (int)sizeof({y});',
                             f'constexpr int {y} = {c} * 3; r += Iq<{y}>::m;'])
        if x == 10:
            s = f'auto {y} = {self.lam(scope, d + 1, "a")};'
            scope.append((y, 'fn'))
            return s
        if x == 11:
            return f'{{ auto [p, q] = Ag{{{self.use(scope)}, 2}}; r += [{R.choice(["=", "&", "p, q", "&p, q", "p"])}] {{ return p; }}(); }}'
        if x == 12:
            return f'r += with({self.lam(scope, d + 1, "a")}, {self.use(scope)});'
        if x == 13:
            return f'r += call({self.lam(scope, d + 1, "")});'
        if x == 14 and readable:
            return f'const auto& {y} = {R.choice(readable)[0]}; r += [&] {{ return {y} + (int)sizeof({y}); }}();'
        if x == 15:
            return f'r += Ov{{[&](int a) {{ return a + {self.use(scope)}; }}, [=](const char*) {{ return {self.use(scope)}; }}}}({R.choice(["1", chr(34) + "a" + chr(34)])});'
        return f'r += {self.use(scope)};'

    def lam(self, scope, d, par):
        """A lambda over `scope`; `par` = '' for no parameter, 'a' for one int."""
        R = self.R
        inner = list(scope)
        if R.random() < .6 or not scope:
            cap = [R.choice(['=', '&'])]
            if R.random() < .15 and scope:
                cap.append(('&' if cap[0] == '=' else '') + R.choice(scope)[0])
        else:
            some = R.sample(scope, R.randint(1, min(3, len(scope))))
            cap = [('&' if R.random() < .4 else '') + n for n, k in some]
            inner = some + [x for x in scope if x[1] == 'const' and x not in some and R.random() < .5]
        if R.random() < .25:
            y = self.new()
            cap.append(f'{y} = {self.use(scope)}')
            inner.append((y, 'int'))
        p = ''
        if par:
            p = R.choice(['int a', 'auto a', 'auto a', 'auto&& a', 'const auto& a', 'auto... a', 'int a, auto... b'])
            if p != 'auto... a':
                inner.append(('a', 'cint' if p.startswith('const') else 'int'))
        return (f'[{", ".join(cap)}]({p}){R.choice(["", "", "", " mutable", " mutable", " noexcept", " constexpr"])}{R.choice(["", "", "", " -> int"])} '
                f'{{ {self.body(inner, d)} }}')

    def body(self, scope, d):
        R = self.R
        scope = list(scope)
        out = ['int r = 0;']
        for _ in range(R.randint(1, 3 if d < 2 else 1)):
            out.append(self.stm(scope, d > 0, d) if d < 3 else f'r += {self.use(scope)};')
        if d < 2 and R.random() < .6:
            par = R.choice(['', 'a'])
            out.append(f'r += {self.lam(scope, d + 1, par)}({self.use(scope) if par else ""});')
        out += [f'r += {self.use(scope)};', 'return r;']
        return ' '.join(out)


def generate(R):
    decls = list(PRE)
    checks = []
    for k in range(R.randint(5, 8)):
        g = Gen(R)
        scope, head = [], []
        for _ in range(R.randint(1, 4)):
            y = g.new()
            t = R.choice(['int', 'int', 'const', 'const', 'S', 'arr', 'ag', 'ptr'])
            head.append({'int': f'int {y} = {R.randint(1, 9)};', 'const': f'{R.choice(["constexpr int", "const int", "constexpr auto"])} {y} = {R.choice(["2", "3", "Iq<2>::m"])};', 'S': f'S {y}({R.randint(1, 9)});',
                         'arr': f'int {y}[2] = {{3, 4}};', 'ag': f'Ag {y}{{5, 6}};', 'ptr': f'int* {y} = &gv;'}[t])
            scope.append((y, t))
        b = ' '.join(head) + ' ' + g.body(scope, 0)
        x = R.randrange(9)
        if x < 3:
            decls.append(f'int f{k}() {{ {b} }}')
            checks.append(f'cp = 0; pf("%d ", f{k}()); pf("%d", cp);')
        elif x == 3:
            decls.append(f'template <class T> int f{k}(T t) {{ int w = [=] {{ return (int)t; }}(); return w + [&] {{ {b} }}(); }}')
            checks.append(f'pf("%d ", f{k}(1)); pf("%d", f{k}(2L));')
        elif x == 4:
            decls.append(f'struct C{k} {{ int m = 5; int g() {R.choice(["", "const "])}{{ int w = [this] {{ return m; }}(); return w + [&] {{ {b} }}(); }} }};')
            checks.append(f'cp = 0; pf("%d ", C{k}().g()); pf("%d", cp);')
        elif x == 5:
            decls.append(f'struct C{k} {{ int m = 5; int h() const {{ return m * 2; }} auto g() {{ return [{R.choice(["this", "=, this", "*this", "&"])}](int a) {R.choice(["", "mutable "])}{{ {R.choice(["m += a; ", "", ""])}return m + h() + a; }}; }} }};')
            checks.append(f'C{k} c; auto l = c.g(); c.m = 9; pf("%d ", l(1)); pf("%d ", l(2)); pf("%d", c.m);')
        elif x == 6:
            decls.append(f'template <class T> struct C{k} {{ T m = 5; int g() {{ {b} }} int z = [this] {{ return (int)m + 1; }}(); }};')
            checks.append(f'pf("%d ", C{k}<int>().g()); pf("%d", C{k}<char>().z);')
        elif x == 7:
            decls.append(f'auto f{k}(auto w) {{ return [w](auto... a) mutable {{ w += (0 + ... + a); return [=](auto b) {{ return w * b; }}; }}; }}')
            checks.append(f'auto l = f{k}({R.choice(["2", "2L", "short(3)"])}); auto n = l({R.choice(["", "1", "1, 2"])}); pf("%d ", (int)n(2)); pf("%d ", (int)l(1)(3)); pf("%d", (int)sizeof(n(2)));')
        else:
            u = R.choice(['=', '&', 't...', '&t...', '...u = t'])
            v = 'u' if 'u' in u else 't'
            decls.append(f'template <class... T> int f{k}(T... t) {{ auto l = [{u}] {{ return (0 + ... + (int){v}); }}; return l() + [](auto&&... a) {{ return (int)sizeof...(a); }}(t...); }}')
            checks.append(f'pf("%d ", f{k}(1, 2L, char(3))); pf("%d", f{k}());')
    return Case(decls, checks)
