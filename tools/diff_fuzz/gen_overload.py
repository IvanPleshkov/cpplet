"""Family `overload`: which function a call selects."""
from engine import Case
from vocab import World, template_param

FORMS = ['free'] * 6 + ['member'] * 3 + ['ctor'] * 3 + ['operator', 'operator', 'call', 'adl', 'adl', 'friend', 'inherited', 'static']


def signatures(R, w, count, arity):
    """Parameter lists: (template header, parameters, constraint)."""
    out, seen = [], set()
    # Rivals differ little: most of them are about the same one or two types.
    focus = [w.type(.6) for _ in range(R.choice([1, 2, 2]))]
    for _ in range(count):
        tp, req, ps = '', '', []
        x = R.random()
        if x < .30:
            tp = 'template <class T> '
            ps = [template_param(R, w)]
            if R.random() < .2:
                req = R.choice([' requires (sizeof(T) > 1)', ' requires true', ' requires (sizeof(T) < 4)', ' requires requires(T t) { t + 1; }',
                                ' requires requires(T t) { t.a; }', ' requires (!__is_class(T))'])
            if arity == 2:
                y = R.random()
                if y < .35:
                    ps.append(template_param(R, w))
                elif y < .6:
                    tp = 'template <class T, class U> '
                    ps.append(template_param(R, w, 'U'))
                else:
                    ps.append(w.decorate(R.choice(focus)))
                if R.random() < .3:
                    ps.reverse()
        elif x < .34:
            tp, ps = 'template <class... T> ', [R.choice(['T...', 'T&&...', 'const T&...'])]
        elif x < .37:
            ps = ['...']
        else:
            for _ in range(arity):
                t = R.choice(focus) if R.random() < .7 else (w.type(.5) if R.random() < .85 else w.ptr_to_class())
                ps.append(w.decorate(t))
            if arity == 1 and R.random() < .08:
                ps.append('int = 0')
            if arity == 2 and R.random() < .06:
                ps[1] = '...'
        key = tuple(ps)
        if key in seen:
            continue
        seen.add(key)
        out.append((tp, ', '.join(ps), req))
    return out


def generate(R):
    w = World(R).populate(1, 4, templates=.45)
    form = R.choice(FORMS)
    arity = R.choice([1, 1, 1, 2])
    if form == 'operator':
        arity = 1
    sigs = signatures(R, w, R.randint(2, 6), arity)
    deleted = lambda: R.random() < .08
    call = None
    own = w.cls()
    if form in ('free', 'adl', 'friend'):
        for k, (tp, ps, req) in enumerate(sigs):
            body = ' = delete;' if deleted() else f' {{ return {k + 1}; }}'
            line = f'{tp}{R.choice(["", "", "constexpr ", "inline "])}int f({ps}){req}{body}'
            if form == 'adl':
                line = f'namespace a {{ {line} }}'
            w.add(line)
        call = lambda a: f'f({a})'
        if form == 'adl':
            w.decls.insert(1, 'namespace a { struct Z { int z = 0; operator int() const { return z; } }; struct Y : Z {}; Z z; const Z cz; Y y; template <class T> struct V { T t; }; V<int> v; }')
            w.vals['a::Z'] = (['a::z'], ['a::cz'], ['a::Z()'])
            w.vals['a::Y'] = (['a::y'], [], ['a::Y()'])
            w.vals['a::V<int>'] = (['a::v'], [], ['a::V<int>()'])
            w.classes = ['a::Z', 'a::Y', 'a::V<int>'] + w.classes
            tp, ps, req = R.choice(sigs)
            w.add(f'{tp}int f({ps}){req} {{ return 90; }}')
            w.add('namespace a { int f(const Z&) { return 91; } }' if R.random() < .4 else 'namespace a { template <class T> int f(const V<T>&) { return 92; } }')
    elif form in ('member', 'static', 'inherited', 'call'):
        name = 'operator()' if form == 'call' else 'f'
        lines = []
        for k, (tp, ps, req) in enumerate(sigs):
            q = '' if form == 'static' else R.choice(['', '', '', ' const', ' const', ' &', ' &&', ' const &', ' volatile'])
            body = ' = delete;' if deleted() else f' {{ return {k + 1}; }}'
            lines.append(f'{tp}{"static " if form == "static" else ""}int {name}({ps}){q}{req}{body}')
        if form == 'inherited':
            cutp = R.randint(1, max(1, len(lines) - 1))
            w.add(f'struct M0 {{ {" ".join(lines[:cutp])} }};')
            w.add(f'struct M : M0 {{ {R.choice(["using M0::f; ", "using M0::f; ", ""])}{" ".join(lines[cutp:])} }};')
        else:
            w.add(f'struct M {{ {" ".join(lines)} }};')
        w.add('M om; const M cm{}; M* pm = &om;')
        n = '' if form == 'call' else '.f'
        obj = lambda: R.choice(['om', 'om', 'cm', 'M()', 'static_cast<M&&>(om)', '(*pm)'])
        call = lambda a: f'{obj()}{n}({a})'
        if form == 'static':
            call = lambda a: R.choice([f'M::f({a})', f'om.f({a})'])
    elif form == 'ctor':
        lines = []
        for k, (tp, ps, req) in enumerate(sigs):
            e = R.choice(['', '', '', '', 'explicit '])
            body = ' = delete;' if deleted() else f' : n({k + 1}) {{}}'
            lines.append(f'{tp}{e}M({ps}){req}{body}')
        base = f' : {R.choice(["M0"])}' if R.random() < .15 else ''
        if base:
            w.add('struct M0 { int z; M0(int = 2) {} };')
        w.add(f'struct M{base} {{ int n; {" ".join(lines)} }};')
        w.add('int tk(const M& m) { return m.n; }')
        w.add('int tv(M m) { return m.n; }')
        call = lambda a: R.choice([f'M({a}).n', f'M{{{a}}}.n', f'tk({a})', f'tv({a})', f'tk({{{a}}})', f'static_cast<M>({a}).n', f'(new M({a}))->n * 1'])
    elif form == 'operator':
        op = R.choice(['+', '+', '==', '<', '<<', '[]', '=', '+=', '*', ',', '&&', '->*', '<=>'])
        memb = op in ('[]', '=') or R.random() < .4
        lines = []
        for k, (tp, ps, req) in enumerate(sigs):
            ps = ps.split(', int = 0')[0]
            if ps == '...' or '...' in ps:
                ps = 'int'
            q = R.choice(['', ' const', ' const', '']) if op != '=' else ''
            if memb:
                lines.append(f'{tp}int operator{op}({ps}){q}{req} {{ return {k + 1}; }}')
            else:
                lines.append(f'{tp}int operator{op}({R.choice(["M", "const M&", "const M&", "M&", "M&&"])}, {ps}){req} {{ return {k + 1}; }}')
        fr = R.random() < .4
        w.add(f'struct M {{ {" ".join(("" if memb else "friend ") + l for l in lines) if memb or fr else ""} int q = 0; }};')
        if not memb and not fr:
            for l in lines:
                w.add(l)
        w.add('M om; const M cm{};')
        obj = lambda: R.choice(['om', 'om', 'cm', 'M()'])
        call = (lambda a: f'{obj()}[{a}]') if op == '[]' else (lambda a: f'({obj()} {op} ({a}))' if not a.startswith('{') else f'({obj()} {op} vi)')

    def args():
        a = [w.any_value(.6) for _ in range(arity)]
        if form == 'ctor' and R.random() < .1:
            a.append('1')
        return ', '.join(a)

    checks = []
    if form in ('free', 'friend', 'adl') and arity == 1:
        w.add('template <class T> int via(T&& t) { return f(static_cast<T&&>(t)); }')
        w.add('template <class T> concept Can = requires(T&& t) { f(static_cast<T&&>(t)); };')
        w.add('template <class T> auto det(int, T&& t) -> decltype(f(static_cast<T&&>(t))) { return f(static_cast<T&&>(t)); }')
        w.add('template <class T> int det(long, T&&) { return -1; }')
    for _ in range(R.randint(7, 12)):
        a = args()
        x = R.random()
        if form in ('free', 'friend', 'adl') and arity == 1 and x < .4 and a[0] not in '{[':
            checks.append(f'pf("%d", {R.choice([f"via({a})", f"det(0, {a})", f"(int)Can<decltype(({a}))>", f"det(0, {a})"])});')
        elif x < .5 and form != 'ctor' and '{' not in a:
            checks.append(f'pf("%d %d", {call(a)}, (int)requires {{ {call(a)}; }});')
        elif x < .58:
            checks.append(f'auto l = [&]() {{ return {call(a)}; }}; pf("%d", l());')
        elif x < .66:
            checks.append(f'int r = vi > 2 ? {call(a)} : 0; pf("%d", r);')
        else:
            checks.append(f'pf("%d", {call(a)});')
    return Case(w.decls, checks)
