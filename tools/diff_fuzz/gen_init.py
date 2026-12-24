"""Family `init`: which constructor an initializer runs, and what an
aggregate gets from its braces."""
from engine import Case
from vocab import World

IL = ['std::initializer_list<{}> l'] * 5 + ['const std::initializer_list<{}>& l'] * 2 + \
     ['std::initializer_list<{}>&& l', 'std::initializer_list<{}>& l', 'Il<{}> l', 'std::initializer_list<{}> l, int = 0']


def element(R, w):
    t = w.type(.45)
    if R.random() < .1:
        t = w.ptr_to_class()
    return t


def constructors(R, w, n):
    """A class with list constructors and rivals. Returns the types its
    constructors take: what the arguments are chosen near to."""
    near, lines, used = [], [], set()
    ex = lambda p=.12: 'explicit ' if R.random() < p else ''

    def add(par, count='', tp=''):
        if par in used:
            return
        used.add(par)
        k = len(lines) + 1
        body = f' : n({k}{count}) {{}}' if R.random() > .06 else ' = delete;'
        lines.append(f'{tp}{ex()}{n}({par}){body}')
    for _ in range(R.choice([0, 1, 1, 1, 2, 2, 3])):
        t = element(R, w)
        near.append(t)
        add(R.choice(IL).format(t), ' + 100 * (int)l.size()')
    for _ in range(R.choice([0, 1, 1, 2, 3])):
        a, b = R.choice(near) if near and R.random() < .3 else element(R, w), element(R, w)
        x = R.random()
        if x < .42:
            near.append(a)
            add(w.decorate(a) + ' p')
        elif x < .7:
            near += [a, b]
            add(f'{w.decorate(a)} p, {w.decorate(b)} q')
        elif x < .8:
            add('int p, int q')
        elif x < .86:
            add('T p, T q', tp='template <class T> ')
        elif x < .92:
            add('T&& p', tp='template <class T> ')
        elif x < .96:
            add('T&&... p', tp='template <class... T> ')
        else:
            add('int p = 1, int q = 2')
    if R.random() < .5:
        add('')
    if R.random() < .1:
        lines.append(f'{n}(const {n}& o) : n(o.n + 1000) {{}}')
    R.shuffle(lines)
    w.add(f'struct {n} {{ int n; {" ".join(lines)} }};')
    return near or ['int']


def arguments(R, w, near):
    def one():
        x = R.random()
        if x < .68:
            return w.value(R.choice(near))
        if x < .74:
            return R.choice(['0', 'nullptr', '1', '{}', '{1}', '{1, 2}'])
        return w.any_value(.4)
    return ', '.join(one() for _ in range(R.choice([0, 1, 1, 1, 2, 2, 2, 3])))


def list_forms(R, c, a):
    """Statements that initialise a `c` with the arguments a and print n."""
    b = '{' + a + '}'
    return R.choice([
        f'{c} x{b}; pf("%d", x.n);', f'{c} x{b}; pf("%d", x.n);', f'{c} x = {b}; pf("%d", x.n);', f'pf("%d", {c}{b}.n);',
        f'{c} x({a}); pf("%d", x.n);' if a else f'{c} x; pf("%d", x.n);', f'auto g = []() -> {c} {{ return {b}; }}; pf("%d", g().n);',
        f'auto g = [](const {c}& x) {{ return x.n; }}; pf("%d", g({b}));', f'auto g = []({c} x) {{ return x.n; }}; pf("%d", g({b}));',
        f'{c}* x = new {c}{b}; pf("%d", x->n); delete x;', f'{c} x[2] = {{{b}, {b}}}; pf("%d %d", x[0].n, x[1].n);', f'{c} x[] = {{{b}}}; pf("%d", x[0].n);',
        f'struct M {{ {c} m = {b}; }}; pf("%d", M{{}}.m.n);', f'struct M {{ {c} m{b}; }}; M x; pf("%d", x.m.n);',
        f'struct M {{ {c} m; M() : m{b} {{}} }}; pf("%d", M().m.n);', f'struct M : {c} {{ M() : {c}{b} {{}} }}; pf("%d", M().n);',
        f'struct M : {c} {{ using {c}::{c}; }}; M x{b}; pf("%d", x.n);', f'{c} x({c}{b}); x = {b}; pf("%d", x.n);',
        f'struct M {{ int k; {c} m; }}; M x{{1, {b}}}; pf("%d %d", x.k, x.m.n);', f'struct M {{ {c} m; int k; }}; M x = {{.m = {b}, .k = 2}}; pf("%d %d", x.m.n, x.k);',
        f'static {c} x{b}; pf("%d", x.n);', f'const {c}& x = {b}; pf("%d", x.n);', f'{c}&& x = {c}{b}; pf("%d", x.n);',
        f'{c}* x = new {c}[2]{{{b}, {b}}}; pf("%d %d", x[0].n, x[1].n); delete[] x;', f'try {{ throw {c}{b}; }} catch ({c}& x) {{ pf("%d", x.n); }}',
        f'pf("%d", (vi ? {c}{b} : {c}{b}).n);', f'{c} x = {c}({a}); pf("%d", x.n);', f'pf("%d", (int)requires {{ {c}{b}; }});', f'auto [q] = {c}{b}; pf("%d", q);'])


def lists(R):
    w = World(R).populate(1, 4, templates=.35)
    w.decls.insert(0, 'template <class T> using Il = std::initializer_list<T>;')
    checks = []
    for k in range(R.randint(1, 3)):
        c = f'V{k}'
        near = constructors(R, w, c)
        for _ in range(R.randint(5, 8)):
            checks.append(list_forms(R, c, arguments(R, w, near)))
        w.classes.append(c)
        w.vals[c] = ([], [], [f'{c}{{{w.value(R.choice(near))}}}'])
    return Case(w.decls, checks, ['initializer_list'])


# -- aggregates: every leaf is printed, so a clause that goes elsewhere shows

LEAVES = ['int', 'int', 'int', 'int', 'long', 'char', 'short', 'bool', 'double', 'E', 'const char*', 'K', 'K', 'Q', 'B3']


def leaf(R, t):
    n = R.randint(1, 99)
    return {'int': str(n), 'long': R.choice([f'{n}L', str(n)]), 'char': R.choice([str(n), "'x'"]), 'short': str(n), 'bool': R.choice(['true', 'false']),
            'double': R.choice([f'{n}.0', str(n)]), 'E': 'E::e1', 'const char*': '"s"', 'K': R.choice([f'K({n})', f'K({n})', str(n), 'K{%d}' % n]),
            'Q': R.choice(['Q{%d, 2}' % n, '{%d, 3}' % n, 'Q()', '{}']), 'B3': R.choice(['{%d}' % n, '{}'])}[t]


def clause(R, types, t, dims, depth=0):
    """A clause for an object of the type t with the array bounds dims."""
    if dims:
        if t == 'char' and len(dims) == 1 and R.random() < .5:
            return '"' + 'abcdefg'[:R.randint(0, dims[0] - 1)] + '"'
        n = R.choice([dims[0], dims[0], R.randint(0, dims[0])])
        items = [clause(R, types, t, dims[1:], depth + 1) for _ in range(n)]
        return '{' + ', '.join(items) + '}'
    if t not in types:
        return leaf(R, t)
    fields = types[t]
    n = R.choice([len(fields), len(fields), R.randint(0, len(fields))])
    items = [clause(R, types, f[0], f[1], depth + 1) for f in fields[:n]]
    x = R.random()
    if x < .15 and n and all(f[3] for f in fields):          # designators, some left out
        keep = [i for i in range(len(fields)) if R.random() < .7]
        body = '{' + ', '.join(f'.{fields[i][3]} = {clause(R, types, fields[i][0], fields[i][1], depth + 1)}' for i in keep) + '}'
    elif x < .27 and depth and items and not items[0].startswith(('{', '.')):   # brace elision
        return ', '.join(items) if n == len(fields) else '{' + ', '.join(items) + '}'
    else:
        body = '{' + ', '.join(items) + '}'
    return (t + body) if R.random() < .2 else body


def show(types, e, t, dims, depth=0):
    if dims:
        i = f'i{depth}'
        if t == 'char' and len(dims) == 1:
            return f'for (int {i} = 0; {i} < {dims[0]}; ++{i}) pf("%d.", (int){e}[{i}]);'
        return f'for (int {i} = 0; {i} < {dims[0]}; ++{i}) {{ {show(types, f"{e}[{i}]", t, dims[1:], depth + 1)} }}'
    if t in types:
        return f'show({e});'
    return {'E': f'pf("%d ", (int){e});', 'K': f'pf("k%d ", {e}.k);', 'Q': f'pf("q%d,%d ", {e}.a, {e}.b);', 'B3': f'pf("b%d ", {e}.k);', 'double': f'pf("%d ", (int)({e} * 2));',
            'const char*': f'pf("%s ", {e} ? {e} : "-");', 'char': f'pf("%d ", (int){e});'}.get(t, f'pf("%d ", {e});')


def aggregates(R):
    decls = ['enum class E { e0, e1 };', 'int live = 0;', 'struct K { int k; K(int a = 7) : k(a) { ++live; } K(const K& o) : k(o.k) { ++live; } ~K() { --live; } };',
             'struct Q { int a = 5, b = 6; };', 'struct B3 { int k = 8; };', 'int vi = 3;']
    types, names = {}, []
    for k in range(R.randint(2, 4)):
        n = f'A{k}'
        fields = []
        base = R.choice(names) if names and R.random() < .25 else None
        if base:
            fields.append((base, [], '', ''))
        texts = []
        for j in range(R.choice([1, 2, 2, 3])):
            t = R.choice(LEAVES + names * 4)
            dims = R.choice([[], [], [], [2], [3], [2, 2]])
            init = ''
            if R.random() < .3:
                init = ' = ' + clause(R, types, t, dims, 1)
                if not dims and t in types and init[3] != '{' and not init[3:].startswith(t):
                    init = ''
            f = f'f{j}'
            fields.append((t, dims, init, f))
            texts.append(f'{t} {f}{"".join(f"[{d}]" for d in dims)}{init};')
        types[n] = fields
        names.append(n)
        tail = R.choice(['', '', '', '', f' ~{n}() {{}}', ' int get() const { return 1; }', ' static inline int s = 4;', ' using type = int;', f' bool operator==(const {n}&) const = delete;'])
        decls.append(f'struct {n}{" : " + base if base else ""} {{ {" ".join(texts)}{tail} }};')
        body = (f'show(static_cast<const {base}&>(o)); ' if base else '') + ' '.join(show(types, f'o.{f[3]}', f[0], f[1]) for f in fields if f[3])
        decls.append(f'void show(const {n}& o) {{ pf("[ "); {body} pf("] "); }}')
    checks = []
    for g in range(R.randint(7, 11)):
        t = R.choice(names[-2:] + names)
        dims = R.choice([[], [], [], [2], [3]])
        ds = ''.join(f'[{d}]' for d in dims)
        c = clause(R, types, t, dims)
        if not c.startswith(('{', t)):
            c = '{' + c + '}'
        eq = R.choice([' = ', ' = ', '']) if c.startswith('{') else ' = '
        s = lambda v: show(types, v, t, dims, 0)
        T1 = c if c.startswith(t) else t + c
        x = R.randrange(14)
        if dims and x in (3, 4, 7, 8, 9, 10, 11):
            x = 0
        if x <= 2:
            checks.append(f'{{ {t} v{ds}{eq}{c}; {s("v")} }} pf("%d", live);')
        elif x == 3:
            checks.append(f'show({T1}); pf("%d", live);')
        elif x == 4:
            checks.append(f'{{ {t}* v = new {T1}; show(*v); delete v; }} pf("%d", live);')
        elif x == 5:
            decls.append(f'{t} g{g}{ds}{eq}{c};')
            checks.append(s(f'g{g}'))
        elif x == 6:
            checks.append(f'static {t} v{ds}{eq}{c}; {s("v")}')
        elif x == 7:
            checks.append(f'{{ auto z = [&]() -> {t} {{ return {c}; }}; show(z()); }} pf("%d", live);')
        elif x == 8:
            checks.append(f'{{ struct Z {{ int q; {t} v; K k; }}; Z z{{1, {c}, 4}}; show(z.v); pf("%d ", z.k.k); }} pf("%d", live);')
        elif x == 9:
            checks.append(f'{{ {t} v{eq}{c}; {t} u = v; v = {T1}; show(u); show(v); }} pf("%d", live);')
        elif x == 10:
            checks.append(f'{{ {t}* v = new {t}[2]{{{c}}}; show(v[0]); show(v[1]); delete[] v; }} pf("%d", live);')
        elif x == 11:
            checks.append(f'{{ const {t}& v = vi ? {T1} : {t}{{}}; show(v); }} pf("%d", live);')
        elif x == 12:
            checks.append(f'{{ struct Z {{ {t} v{ds}{eq}{c}; int q = 2; }}; Z z{R.choice(["", "{}", " = {}"])}; {s("z.v")} pf("%d ", z.q); }} pf("%d", live);')
        else:
            checks.append(f'{{ struct Z {{ {t} v{ds}; Z() : v{c if c.startswith("{") else "{" + c + "}"} {{}} }}; Z z; {s("z.v")} }} pf("%d", live);')
    # a check must not depend on the ones before it
    return Case(decls, [f'live = 0; {c}' if 'live' in c else c for c in checks])


def generate(R):
    return R.choice([lists, lists, lists, aggregates, aggregates])(R)
