"""Family `coro`: suspension between operands, in declarations, loops, handlers
and conditions; what is destroyed when a coroutine ends early.

The order of evaluation of function arguments is not fixed, so a call has at
most one argument that does something visible. When a parameter of class type
ends is not fixed either: the call that has one is a statement of its own."""
from engine import Case

PRE = [
    'struct S { int id; S(int k) : id(k) { pf("+%d ", id); } S(const S& o) : id(o.id) { pf("c%d ", id); } S(S&& o) : id(o.id) { pf("m%d ", id); } S& operator=(const S& o) { id = o.id; pf("=%d ", id); return *this; } ~S() { pf("-%d ", id); id = -1; } };',
    'struct Err { int k; }; using IL = std::initializer_list<S>; struct Ag { S a; int b; S c; }; struct Rf { const S& a; const S& b; }; struct Tr { const char* s; ~Tr() { pf("%s ", s); } };',
    'struct T { struct promise_type { int y = 0; T get_return_object() { return T{std::coroutine_handle<promise_type>::from_promise(*this)}; } std::suspend_always initial_suspend() { return {}; } std::suspend_always final_suspend() noexcept { return {}; } '
    'std::suspend_always yield_value(int k) { pf("y%d ", k); y = k; return {}; } std::suspend_never yield_value(const S& s) { pf("Y%d ", s.id); return {}; } void return_value(int r) { pf("ret%d ", r); } void unhandled_exception() { try { throw; } catch (Err& e) { pf("U%d ", e.k); } } }; '
    'std::coroutine_handle<promise_type> h; void run(int n = 1000) { while (!h.done() && n-- > 0) { pf(". "); h.resume(); } pf("| "); h.destroy(); } };',
    'struct A { int k; bool ready = false; bool fail = false; bool await_ready() { return ready; } void await_suspend(std::coroutine_handle<>) { pf("s%d ", k); } int await_resume() { if (fail) throw Err{k}; pf("r%d ", k); return k; } };',
    'struct AS { int k; bool await_ready() { return k % 3 == 0; } bool await_suspend(std::coroutine_handle<>) { pf("s%d ", k); return k % 2 == 0; } S await_resume() { return S(k); } };',
    'struct AT { S s; AT(int k) : s(k) {} bool await_ready() { return false; } void await_suspend(std::coroutine_handle<>) { pf("s%d ", s.id); } const S& await_resume() { return s; } ~AT() { pf("~AT "); } };',
    'struct W { int k; auto operator co_await() const { return A{k}; } }; int val(const S& s) { return s.id; } int add(int a, int b) { return a * 3 + b; } S mk(int k) { return S(k); } int sum(IL l) { int t = 0; for (auto& e : l) t = t * 3 + e.id; return t; }']


class Gen:
    def __init__(self, R):
        self.R = R
        self.k = 0
        self.v = 0

    def id(self):
        self.k += 1
        return self.k % 90 + 1

    def name(self):
        self.v += 1
        return f'v{self.v}'

    def quiet(self, vs):
        """An int nobody can see being computed."""
        return self.R.choice([str(self.id()), 'z', 'x'] + vs)

    def i(self, vs, d=2):
        R = self.R
        if d <= 0:
            return R.choice([f'co_await A{{{self.id()}}}', f'co_await A{{{self.id()}, true}}', f'co_await W{{{self.id()}}}', f'co_await A{{{self.id()}, false, z == {R.randint(0, 3)}}}', 'z', 'x', str(self.id())] + vs)
        a, b = self.i(vs, d - 1), self.i(vs, d - 1)
        q = self.quiet(vs)
        return R.choice([a, a, f'({a}, {b})', f'({a} && {b})', f'({a} || {b})', f'({a} > {R.randint(1, 40)} ? {b} : {self.i(vs, 0)})', f'add({a}, {q})', f'add({q}, {a})', f'val({self.s(vs, d - 1)})',
                         f'(x = {a})', f'arr[({a}) & 3]', f'({a} + {q})', f'sum({{S({self.id()}), mk({self.id()})}})', f'({self.s(vs, d - 1)}).id', f'(co_await AT{{{self.id()}}}).id', f'[](int q) {{ return q + 1; }}({a})',
                         f'(x += {a})', f'Ag{{{self.s(vs, d - 1)}, {b}, {self.s(vs, 0)}}}.b', f'-({a})', f'int(({a}) << 1)'])

    def s(self, vs, d=1):
        R = self.R
        if d <= 0:
            return R.choice([f'S({self.id()})', f'mk({self.id()})', f'co_await AS{{{self.id()}}}', f'S(co_await A{{{self.id()}}})'])
        return R.choice([f'S({self.i(vs, d - 1)})', f'mk({self.i(vs, d - 1)})', f'({self.i(vs, d - 1)} > 5 ? {self.s(vs, d - 1)} : {self.s(vs, d - 1)})', f'co_await AS{{{self.id()}}}', f'({self.i(vs, d - 1)}, {self.s(vs, 0)})', f'S({self.s(vs, 0)})', f'S(co_await AT{{{self.id()}}})'])

    def decl(self, vs):
        R = self.R
        n = self.name()
        k = R.randrange(11)
        s, u = [(f'const S& {n} = {self.s(vs)};', f'{n}.id'), (f'S {n} = {self.s(vs)};', f'{n}.id'), (f'S {n}({self.i(vs, 1)});', f'{n}.id'), (f'int {n} = {self.i(vs)};', n), (f'IL {n} = {{S({self.id()}), mk({self.quiet(vs)})}};', f'sum({n})'),
                (f'Rf {n}{{{self.s(vs, 0)}, {self.s(vs, 0)}}};', f'{n}.b.id'), (f'Ag {n}{{{self.s(vs, 0)}, {self.i(vs, 0)}, {self.s(vs, 0)}}};', f'{n}.b + {n}.c.id'), (f'S {n}[2] = {{{self.s(vs, 0)}, {self.s(vs, 0)}}};', f'{n}[1].id'),
                (f'auto [{n}, {n}b, {n}c] = Ag{{{self.s(vs, 0)}, {self.i(vs, 0)}, S({self.id()})}};', f'{n}.id + {n}b'), (f'auto&& {n} = {self.s(vs)};', f'{n}.id'), (f'Tr {n}{{"t"}};', None)][k]
        if u:
            vs.append(u)
        return s

    def block(self, vs, d, loop, n=None):
        R = self.R
        vs, out = list(vs), []
        out_ = lambda: f'pf("%d ", {R.choice(vs) if vs else "x"});'
        for _ in range(n or R.randint(1, 3)):
            k = R.randrange(15)
            if k < 5 or d <= 0:
                out += [self.decl(vs), out_()]
            elif k == 5:
                out.append(f'pf("%d ", {self.i(vs)});')
            elif k == 6:
                out.append(f'co_yield {self.i(vs, 1)};' if R.random() < .6 else f'co_yield {self.s(vs)};')
            elif k == 7:
                out.append(f'{{ {self.block(vs, d - 1, loop)} }}')
            elif k == 8:
                q = self.name()
                out.append(f'for (int {q} = 0; {q} < 2; ++{q}) {{ {self.block(vs + [q], d - 1, True)} }}')
            elif k == 9:
                q = self.name()
                out.append(f'for (const S& {q} : {{S({self.id()}), mk({self.id()})}}) {{ {self.block(vs + [q + ".id"], d - 1, True, 1)} }}')
            elif k == 10:
                out.append(f'try {{ {self.block(vs, d - 1, loop)} }} catch (Err& e) {{ pf("C%d ", e.k); {out_()} }}')
            elif k == 11:
                w = []
                q = self.name()
                out.append(f'if (const S& {q} = {self.s(vs)}; {self.i(vs + [q + ".id"], 1)} > {R.randint(1, 30)}) {{ {self.block(vs + [q + ".id"], d - 1, loop, 1)} }} else {{ pf("else%d ", {q}.id); }}')
            elif k == 12:
                out.append(f'switch (({self.i(vs, 1)}) & 3) {{ case 0: pf("k0 "); break; case 1: {{ {self.block(vs, d - 1, loop, 1)} }} default: pf("kd "); }}')
            elif k == 13:
                q = self.name()
                out.append(f'int {q} = 0; while ({q}++ < 2 && {self.i(vs, 1)}) {{ {self.block(vs, d - 1, True, 1)} }}')
            else:
                out.append(f'{{ Ag* p = new Ag{{{self.s(vs, 0)}, {self.i(vs, 0)}, {self.s(vs, 0)}}}; pf("%d ", p->b); delete p; }}')
        if R.random() < .35:
            out.append(f'if (z == {R.randint(0, 3)}) {R.choice(["break;", "continue;"]) if loop and R.random() < .6 else R.choice([f"co_return {self.quiet(vs)};", "throw Err{77};", f"co_return {self.i(vs, 1)};"])}')
        return ' '.join(out)


def generate(R):
    decls = list(PRE)
    checks = []
    for f in range(R.randint(3, 5)):
        g = Gen(R)
        kind = R.randrange(6)
        body = f'int x = 3; int arr[4] = {{1, 2, 3, 4}}; {g.block([], 2, False)} co_return {g.quiet([])};'
        if kind < 3:
            decls.append(f'T f{f}(int z) {{ {body} }}')
            call = f'f{f}($)'
        elif kind == 3:
            decls.append(f'T f{f}(S p, const int z) {{ {body.replace("int x = 3;", "int x = p.id;", 1)} }}')
            checks.append(f'for (int z = 0; z < 4; ++z) {{ pf("/ "); T t = f{f}(S(7), z); t.run(); }}')
            checks.append(f'{{ T t = f{f}(S(7), 1); t.h.destroy(); }}')
            continue
        elif kind == 4:
            decls.append(f'struct M{f} {{ int m = 4; T go(int z) {{ {body.replace("int x = 3;", "int x = m;", 1)} }} }}; M{f} o{f};')
            call = f'o{f}.go($)'
        else:
            decls.append(f'template <class Q> T f{f}(Q z) {{ {body} }}')
            call = f'f{f}<int>($)'
        checks.append(f'for (int z = 0; z < 4; ++z) {{ pf("/ "); {call.replace("$", "z")}.run(); }}')
        checks.append(f'for (int n = 1; n < {R.randint(4, 8)}; ++n) {{ pf("/ "); {call.replace("$", str(R.randint(0, 3)))}.run(n); }}')
    return Case(decls, checks, ['initializer_list', 'coroutine'])
