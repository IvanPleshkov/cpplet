"""Family `special`: partial and explicit specialisations, member aliases,
arguments that are computed, partial ordering, packs."""
from engine import Case

PRE = ['template <class A, class B> constexpr bool Same = false;', 'template <class A> constexpr bool Same<A, A> = true;',
       'struct C { using type = int; static constexpr int v = 3; int a = 1; }; struct D : C { using type = char; static constexpr int v = 4; };',
       'enum class P { a, b }; enum Q { qa = 2, qb };', 'template <class T> struct Id { using type = T; static constexpr int v = sizeof(T); };',
       'template <class T> using Al = T; template <class T> using Id_t = typename Id<T>::type; template <class T, class...> using Fst = T;',
       'template <bool B, class T, class F> struct If { using type = T; }; template <class T, class F> struct If<false, T, F> { using type = F; };',
       'template <class T> struct Rp { using type = T; }; template <class T> struct Rp<T*> { using type = T; }; template <class T> struct Rc { using type = T; }; template <class T> struct Rc<const T> { using type = T; };',
       'template <class T> constexpr int sz() { return sizeof(T); } constexpr int cf(int a) { return a * 2 + 1; } template <class T> constexpr int vt = sizeof(T) + 1; template <class T> constexpr int vt<T*> = 77;',
       'template <class T> struct Bx { T t; }; template <class T, class U = T> struct Pr { }; template <int N> struct In { static constexpr int v = N; }; template <class... T> struct Tu { static constexpr int n = sizeof...(T); };',
       'template <class T> T&& dv() noexcept; template <class T> concept Ptr = requires(T t) { *t; }; template <class T> concept Sm = sizeof(T) <= 4;']


def ty(R, d=2, small=False):
    """A type without template parameters."""
    x = R.random()
    if d <= 0 or x < .45:
        return R.choice(['int', 'int', 'char', 'long long', 'bool', 'double', 'C', 'D', 'void', 'P', 'unsigned', 'short'])
    a = lambda: ty(R, d - 1)
    y = R.randrange(17)
    t = a()
    if y < 3:
        return f'{t}*' if '(' not in t and '&' not in t and '[' not in t else t
    if y == 3:
        return f'{t}&' if '&' not in t and t != 'void' and '(' not in t and '[' not in t else t
    if y == 4:
        return f'const {t}' if '*' not in t and '&' not in t and '(' not in t else t
    if y == 5:
        return f'Bx<{t}>'
    if y == 6:
        return f'Pr<{t}, {a()}>'
    if y == 7:
        return f'{t}[{R.choice([2, 3])}]' if t != 'void' and '&' not in t and '(' not in t and '[' not in t else t
    if y == 8:
        return f'{t}({R.choice(["", "int", "int, char", "C&", "Bx<int>"])})' if '[' not in t and '(' not in t else t
    if y == 9:
        return f'In<{num(R, d - 1)}>'
    if y == 10:
        return f'Tu<{", ".join(a() for _ in range(R.randint(0, 3)))}>'
    if y == 11:
        return f'typename Id<{t}>::type' if '(' not in t else t
    if y == 12:
        return f'Al<{t}>'
    if y == 13:
        return f'typename If<({R.choice(["sizeof(int) == 4", "1 < 2", "Same<int, char>", "C::v > 5"])}), {t}, {a()}>::type'
    if y == 14:
        return f'typename Rp<{t}>::type'
    if y == 15:
        return R.choice(['C::type', 'D::type', 'decltype(C::v)', 'decltype(C().a)', 'decltype(dv<C&>().a)', 'decltype((dv<C&>().a))', 'decltype(dv<D>())', 'decltype(1 + 1L)', 'Id_t<C>'])
    return f'{t} C::*' if t != 'void' and '&' not in t and '(' not in t and '[' not in t else t


def num(R, d=1):
    return R.choice(['0', '1', '2', '3', '4', 'cf(1)', 'cf(0)', 'sz<int>()', 'sz<char>()', 'vt<int>', 'vt<int*>', 'C::v', 'D::v', 'Id<int>::v', 'Id<char>::v', '(int)P::b', 'qa', '(1 < 2)', 'sizeof(int)',
                     '1 + 2', 'In<3>::v', 'In<cf(1)>::v', 'Tu<int, char>::n', '(4 > 3 ? 2 : 1)', "'a' - 96", 'Same<int, int>', '-1 + 2', 'noexcept(1)', 'int(sizeof(C) == 4)', 'cf(C::v) - 6', '7 % 4'])


PATTERNS = [('T', 'T*'), ('T', 'T&'), ('T', 'T&&'), ('T', 'const T'), ('T', 'const T*'), ('T', 'const T&'), ('T', 'T**'), ('T', 'T[2]'), ('T, int N', 'T[N]'), ('T', 'T[]'), ('T', 'Bx<T>'), ('T', 'Bx<T*>'),
            ('T', 'Bx<Bx<T>>'), ('T', 'const Bx<T>'), ('T, class U', 'Pr<T, U>'), ('T', 'Pr<T, T>'), ('T', 'Pr<T, int>'), ('T', 'Pr<T*, T>'), ('R, class... A', 'R(A...)'), ('R', 'R()'), ('R, class A', 'R(A)'),
            ('R, class... A', 'R(*)(A...)'), ('... A', 'Tu<A...>'), ('T, class... A', 'Tu<T, A...>'), ('T, class U', 'Tu<T, U>'), ('T', 'T C::*'), ('T, class K', 'T K::*'), ('T', 'volatile T'), ('T', 'Bx<const T>'), ('T, int N', 'Bx<T[N]>')]


def generate(R):
    decls = list(PRE)
    checks = []
    uses = []
    for k in range(R.randint(2, 4)):
        n = f'S{k}'
        kind = R.choice(['type', 'type', 'type', 'default', 'default', 'number', 'number', 'member', 'function', 'template', 'variable'])
        body = lambda i: R.choice([f'static constexpr int v = {i}; using t = int;', f'static constexpr int v = {i}; using t = char;', f'enum {{ v = {i} }}; using t = {n};', f'static constexpr int v = {i}; template <class X> using t = X*;',
                                   f'static constexpr int v = {i}; using t = decltype({i}); static int f() {{ return v + 1; }}', f'static const int v = {i}; struct t {{ int q = v; }};'])
        if kind == 'type':
            decls.append(f'template <class T> struct {n} {{ {body(1)} }};')
            for i, (tp, pat) in enumerate(R.sample(PATTERNS, R.randint(1, 4))):
                req = R.choice(['', '', '', '', ' requires (sizeof(T) > 1)', ' requires Sm<T>', ' requires Ptr<T>']) if tp == 'T' else ''
                decls.append(f'template <class{" " if not tp.startswith("...") else ""}{tp}>{req} struct {n}<{pat}> {{ {body(i + 2)} }};')
            for i in range(R.choice([0, 1, 2])):
                decls.append(f'template <> struct {n}<{ty(R)}> {{ {body(10 + i)} }};')
            args = lambda: ty(R, 3)
        elif kind == 'default':
            dflt = R.choice(['T', 'T*', 'typename Id<T>::type', 'typename Rp<T>::type', 'Id_t<T>', 'decltype(dv<T>())', 'decltype(*dv<T&>())', 'typename If<Ptr<T>, int, long long>::type', 'typename If<(sizeof(T) > 4), T, char>::type',
                             'Bx<T>', 'Fst<const T, int>', 'decltype(sz<T>())', 'In<sizeof(T)>', 'In<vt<T>>', 'In<sz<T>()>', 'In<cf(sizeof(T))>', 'In<(sizeof(T) > 4)>', 'In<Ptr<T> ? 3 : 4>', 'typename Rc<const T>::type', 'Tu<T, T>',
                             'T&', 'void', 'decltype(sizeof(T))', 'Pr<T>', 'typename Bx<typename Id<T>::type>', 'typename Id<Bx<T>>::type', 'int[sizeof(T)]', 'T(T)'])
            decls.append(f'template <class T, class U = {dflt}> struct {n} {{ {body(1)} }};')
            for i, p in enumerate(R.sample(['<class T> $<T*>', '<class T> $<T, T>', '<class T, class U> $<T*, U>', '<class T> $<T, int>', '<class T, class U> $<T, Bx<U>>', '<class T, int N> $<T, In<N>>', '<class T> $<T&>', '<class T> $<Bx<T>>',
                                            '<class T> $<T, void>', '<class T> $<T*, T>', '<> $<int>', '<> $<C, C>', '<class T> $<T*, T*>', '<class U> $<int, U>', '<class T> $<T, In<4>>'], R.randint(1, 3))):
                a, b = p.split(' $')
                decls.append(f'template {a} struct {n}{b} {{ {body(i + 2)} }};')
            args = lambda: ty(R, 2) + (f', {R.choice(["int", "char", "void", "C", "In<4>", "In<1>", "int*", "Bx<int>", "long long", ty(R, 1)])}' if R.random() < .45 else '')
        elif kind == 'number':
            nt = R.choice(['int', 'int', 'int', 'bool', 'long long', 'auto', 'unsigned', 'char', 'P'])
            two = R.random() < .4
            decls.append(f'template <{nt} N{", class T" if two else ""}> struct {n} {{ {body(1)} }};')
            wrap = lambda e: f'P({e})' if nt == 'P' else e
            for i in range(R.randint(1, 3)):
                decls.append(f'template <{"class T" if two else ""}> struct {n}<{wrap(num(R))}{", " + R.choice(["T", "T*", "Bx<T>"]) if two else ""}> {{ {body(i + 2)} }};')
            if two:
                decls.append(f'template <{nt} N> struct {n}<N, {R.choice(["int", "In<N>", "In<2>", "char"])}> {{ {body(8)} }};')
            args = lambda: wrap(num(R)) + (', ' + R.choice(['int', 'int*', 'Bx<int>', 'In<2>', 'char', 'In<3>', ty(R, 1)]) if two else '')
        elif kind == 'member':
            decls.append(f'template <class O> struct O{k} {{ template <class T, class U = O> struct S {{ {body(1).replace(n, "S")} }}; template <class T> struct S<T*> {{ {body(2).replace(n, "S")} }}; '
                         f'template <class T> struct S<T, {R.choice(["int", "T", "O*", "Bx<O>"])}> {{ {body(3).replace(n, "S")} }}; template <class T> using A = S<T, {R.choice(["O", "int", "T"])}>; '
                         f'template <class T> static int f(T) {{ return S<T>::v; }} using X = typename Id<O>::type; static constexpr int w = {R.choice(["sizeof(O)", "A<O>::v", "S<O*>::v", "S<X>::v"])}; }};')
            o = lambda: f'O{k}<{R.choice(["int", "char", "C", "int*", "Bx<int>"])}>'
            for _ in range(3):
                q = o()
                checks.append(R.choice([f'pf("%d ", (int){q}::template S<{ty(R, 1)}>::v);', f'pf("%d ", (int){q}::S<{ty(R, 1)}, {ty(R, 1)}>::v);', f'pf("%d ", (int){q}::A<{ty(R, 1)}>::v);', f'pf("%d ", {q}::w);',
                                        f'pf("%d ", {q}::f({R.choice(["1", "2.5", "&vt<int>", "C()", "nullptr"])}));', f'pf("%d ", (int)Same<{q}::X, {ty(R, 1)}>);']))
            continue
        elif kind == 'function':
            fam = R.sample(['T', 'T*', 'const T*', 'T&', 'const T&', 'T&&', 'Bx<T>', 'const Bx<T>&', 'Bx<T*>', 'T (&)[2]', 'const T (&)[2]', 'Pr<T, T>', 'T(*)(T)', 'T C::*', 'Bx<Bx<T>>', 'Tu<T>', 'const Pr<T, int>&'], R.randint(2, 4))
            for i, p in enumerate(fam):
                decls.append(f'template <class T> {R.choice(["", "", "requires (sizeof(T) > 1) ", "requires Sm<T> "])}constexpr int fn{k}({p}) {{ return {i + 1}; }}')
            if R.random() < .4:
                decls.append(f'template <> constexpr int fn{k}({R.choice(["int", "const int&", "int*", "C", "const C&", "int&&"])}) {{ return 20; }}')
            if R.random() < .5:
                decls.append(f'template <class T, class U> constexpr int fn{k}({R.choice(["Pr<T, U>", "const Pr<T, U>&", "T(*)(U)", "T U::*", "Tu<T, U>"])}) {{ return 21; }}')
            if R.random() < .3:
                decls.append(f'template <class... T> constexpr int fn{k}({R.choice(["T...", "Tu<T...>", "const T&..."])}) {{ return 22; }}')
            decls.append(f'inline int i{k} = 1; inline const int ci{k} = 1; inline int ar{k}[2]; inline const int car{k}[2] = {{1, 2}}; inline Bx<int> b{k}; inline const Bx<int> cb{k}{{}}; inline Bx<int*> bp{k}; inline int hh{k}(int) {{ return 1; }}')
            for _ in range(8):
                a = R.choice([f'i{k}', f'ci{k}', f'ar{k}', f'car{k}', f'b{k}', f'cb{k}', f'bp{k}', f'&i{k}', f'&ci{k}', '1', 'C()', 'Bx<Bx<int>>()', 'Pr<int, int>()', 'Pr<int, char>()', f'hh{k}', f'&hh{k}', '&C::a', 'Tu<int>()', 'Tu<int, int>()',
                              'Tu<>()', 'nullptr', '"a"', f'static_cast<int&&>(i{k})', 'Bx<int>()'])
                checks.append(f'pf("%d ", fn{k}{R.choice(["", "", "", "<int>"])}({a}));')
            continue
        elif kind == 'template':
            decls.append(f'template <template <class> class X, class T> struct {n} {{ using type = X<T>; {body(1)} }}; template <class T> struct {n}<Bx, T> {{ using type = T; {body(2)} }}; template <template <class> class X> struct {n}<X, int> {{ using type = int; {body(3)} }};')
            decls.append(f'template <class T> struct {n}w {{ static constexpr int v = 1; }}; template <template <class> class X, class T> struct {n}w<X<T>> {{ static constexpr int v = 2; }}; template <template <class...> class X, class... T> struct {n}w<X<T...>> {{ static constexpr int v = 3 + sizeof...(T); }};')
            for _ in range(5):
                checks.append(R.choice([f'pf("%d ", (int){n}<{R.choice(["Bx", "Id", "Rp"])}, {ty(R, 1)}>::v);', f'pf("%d ", (int){n}w<{ty(R, 2)}>::v);', f'pf("%d ", (int)Same<{n}<{R.choice(["Bx", "Id"])}, {ty(R, 1)}>::type, {ty(R, 1)}>);']))
            continue
        else:
            decls.append(f'template <class T{R.choice(["", ", class U = T"])}> constexpr int w{k} = 1;')
            two = 'class U' in decls[-1]
            for i, (tp, pat) in enumerate(R.sample([p for p in PATTERNS if '...' not in p[0]], R.randint(1, 3))):
                decls.append(f'template <class {tp}> constexpr int w{k}<{pat}> = {i + 2};')
            decls.append(f'template <> constexpr int w{k}<{ty(R)}> = 30;')
            for _ in range(5):
                checks.append(f'pf("%d ", w{k}<{ty(R, 2)}{", " + ty(R, 1) if two and R.random() < .5 else ""}>);')
            continue
        uses.append(n)
        for _ in range(R.randint(5, 8)):
            a = args()
            checks.append(R.choice([f'pf("%d ", (int){n}<{a}>::v);', f'pf("%d ", (int){n}<{a}>::v);', f'pf("%d ", (int)Same<{n}<{a}>, {n}<{args()}>>);', f'{n}<{a}> x; pf("%d ", (int)x.v);',
                                    f'pf("%d ", [](auto x) {{ return (int)decltype(x)::type::v; }}(Id<{n}<{a}>>()));', f'pf("%d ", (int)Id<{n}<{a}>>::type::v);', f'pf("%d ", (int)Same<typename {n}<{a}>::t, {R.choice(["int", "char", n + "<" + a + ">"])}>);']))
        if R.random() < .4:
            decls.append(f'template <class T> struct Dep{k} : {n}<{"T" if kind != "number" else "(sizeof(T) > 1)" + (", T" if two else "")}> {{ using B = {n}<{"T" if kind != "number" else "(sizeof(T) > 1)" + (", T" if two else "")}>; static constexpr int z = B::v * 2; int g() const {{ return this->v + z; }} }};')
            checks += [f'pf("%d ", Dep{k}<{ty(R, 1)}>().g());' for _ in range(3)]
    return Case(decls, checks)
