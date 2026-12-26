"""Family `concept`: requires-expressions, SFINAE, argument-dependent lookup,
friends, noexcept and the construction traits."""
from engine import Case
from vocab import World, template_param

DV = ['template <class T> T&& dv() noexcept;', 'template <class T> T&& dv() noexcept;',
      'template <class T> struct ar { using type = T&&; }; template <class T> typename ar<T>::type dv() noexcept;',
      'template <class T> struct ar { using type = T&&; }; template <class T> using ar_t = typename ar<T>::type; template <class T> ar_t<T> dv() noexcept;',
      'template <class T> auto dv() noexcept -> T&&;', 'template <class T, class U = T&&> U dv() noexcept;']
SAME = 'template <class A, class B> constexpr bool Same = false; template <class A> constexpr bool Same<A, A> = true; template <class A, class B> concept Is = Same<A, B>; template <class...> using Vt = void;'


def detectors(R, expr, two):
    """Ways to ask whether `expr` (over $a, $b) is valid for T (and U)."""
    U = 'U' if two else 'T'
    tp = 'class T, class U' if two else 'class T'
    ta = 'T, U' if two else 'T'
    q = R.choice(['&', '&', '', 'const &', '&&'])

    def dv(t):
        if q == 'const &':
            return f'dv<const {t}&>()'
        return f'dv<{t}{q}>()'
    par = {'&': '{0}& a, {1}& b', '': '{0} a, {1} b', 'const &': 'const {0}& a, const {1}& b', '&&': '{0}&& a, {1}&& b'}[q].format('T', U)
    named = expr.replace('$a', 'a').replace('$b', 'b')
    called = expr.replace('$a', dv('T')).replace('$b', dv(U))
    e = lambda: R.choice([named, called])
    n = R.choice(['H', 'H', 'H', 'D'])
    k = R.randrange(12)
    if k < 3:
        return f'template <{tp}> concept H = requires({par}) {{ {e()}; }};'
    if k == 3:
        return f'template <{tp}> concept H = requires {{ {called}; }};'
    if k == 4:
        return f'template <{tp}> concept H = requires({par}) {{ {{ {e()} }}; {called}; }};'
    if k == 5:
        return f'template <{tp}> concept H = requires({par}) {{ {{ {e()} }} noexcept; }};'
    if k == 6:
        return f'template <{tp}> concept H = requires({par}) {{ {{ {e()} }} -> Is<{R.choice(["int", "void", "int&", "long"])}>; }};'
    if k == 7:
        return (f'template <{tp}> constexpr auto t0(int) -> decltype({R.choice(["(void)", ""])}{called}, true) {{ return true; }} '
                f'template <{tp}> constexpr bool t0(...) {{ return false; }} template <{tp}> constexpr bool H = t0<{ta}>(0);')
    if k == 8:
        return (f'template <class V, {tp}> struct D0 {{ static constexpr bool v = false; }}; '
                f'template <{tp}> struct D0<Vt<decltype({called})>, {ta}> {{ static constexpr bool v = true; }}; '
                f'template <{tp}> constexpr bool H = D0<void, {ta}>::v;')
    if k == 9:
        return (f'template <{tp}> constexpr bool H = false; template <{tp}> requires requires({par}) {{ {e()}; }} '
                f'constexpr bool H<{ta}> = noexcept({called});')
    if k == 10:
        return (f'template <{tp}> concept H0 = requires({par}) {{ {e()}; }}; template <{tp}> concept H = '
                + R.choice([f'!H0<{ta}>', f'H0<{ta}> && sizeof(T) > 1', f'H0<{ta}> || __is_class(T)', f'requires {{ requires H0<{ta}>; }}']) + ';')
    return (f'template <{tp}> requires requires({par}) {{ {e()}; }} constexpr int p0(int) {{ return 1; }} '
            f'template <{tp}> constexpr int p0(long) {{ return 0; }} template <{tp}> constexpr bool H = p0<{ta}>(0) == 1;')


def adl(R):
    """Functions of one name in several namespaces, friends, deleted
    templates beside the concept."""
    name = R.choice(['sw', 'go', 'swap', 'begin'])
    arity = R.choice([1, 2, 2, 2])
    decls = [SAME]
    types, conv = [], []
    inner = []
    par = lambda n: R.choice([f'{n}&', f'{n}&', f'const {n}&', f'const {n}&', n, f'{n}&&'])

    def params(n, m=None):
        p = par(n)
        return p if arity == 1 else f'{p}, {p if R.random() < .75 else par(m or n)}'
    ret = lambda: R.choice(['void', 'void', 'int'])
    tail = lambda: R.choice([' {}', ' {}', ' {}', ' noexcept {}', ' = delete;'])
    fn = lambda t, p, req='', fr='': f'{t}{fr}{(r := ret())} {name}({p}){req}{tail() if r == "void" else R.choice([" { return 1; }", " noexcept { return 1; }", " = delete;"])}'
    names = []
    for k in range(R.randint(2, 5)):
        n = 'PQRSV'[k]
        m = []
        x = R.random()
        base = ''
        if names and R.random() < .4:
            base = f' : {R.choice(names)}'
        if x < .3:
            m.append(fn('', params(n), fr='friend '))
        elif x < .38:
            m.append(fn('template <class U> ', 'U&' + (f', {n}&' if arity == 2 else ''), fr='friend '))
        if R.random() < .25 and names:
            m.append(f'operator {R.choice(names + ["int"])}() const {{ return {{}}; }}')
        if R.random() < .2:
            m.append(f'{R.choice(["", "", "explicit "])}{n}({R.choice(names + ["int"])}) {{}} {n}() {{}}')
        inner.append(f'struct {n}{base} {{ {" ".join(m)} }};')
        names.append(n)
        if x > .55:
            inner.append(fn('', params(n, R.choice(names))))
    if R.random() < .7:
        fr = fn('', params('Bx'), fr='friend ') if R.random() < .4 else ''
        inner.append(f'template <class T> struct Bx {{ {fr} T t; }};')
        types += ['y::Bx<int>', 'y::Bx<char*>', f'y::Bx<y::{R.choice(names)}>', 'y::Bx<Dx>']
        for _ in range(R.randint(0, 2)):
            t2 = R.choice(['T', 'T', 'U', 'T*', 'int'])
            p = par('Bx<T>')
            if arity == 2:
                p += ', ' + (p if t2 == 'T' else p.replace('Bx<T>', f'Bx<{t2}>'))
            inner.append(fn('template <class T, class U> ' if t2 == 'U' and arity == 2 else 'template <class T> ', p,
                            R.choice(['', '', '', ' requires (sizeof(T) == 4)'])))
    if R.random() < .25:
        inner.append(R.choice([f'template <class... T> struct Tu {{}}; template <class... T> void {name}(Tu<T...>&{", Tu<T...>&" if arity == 2 else ""}) {{}}',
                               f'template <int N> struct Tu {{}}; template <int N> void {name}(Tu<N>&{", Tu<N>&" if arity == 2 else ""}) {{}}',
                               f'template <class T> struct Tu; template <class R, class... A> struct Tu<R(A...)> {{}}; template <class R, class... A> void {name}(Tu<R(A...)>&{", Tu<R(A...)>&" if arity == 2 else ""}) {{}}']))
        types += ['y::Tu<int, char>', 'y::Tu<>', 'y::Tu<3>', 'y::Tu<int(char)>']
    if R.random() < .25:
        inner.append(fn('template <class T> ', params('T')))
    split = R.random() < .3
    decls += [f'namespace y {{ {l} }}' for l in inner] if not split else [f'namespace y {{ namespace z {{ {l} }} using namespace z; }}' for l in inner]
    out = R.choice(names)
    decls.append(f'struct Dx : y::{out} {{}}; struct Dy : y::{R.choice(names)} {{ {fn("", params("Dy"), fr="friend ") if R.random() < .4 else ""} }};')
    if R.random() < .3:
        decls.append(fn('', params(f'y::{out}')))
    if R.random() < .2:
        decls.append(fn('', params('Dx')))
    types += [f'y::{n}' for n in names] + ['Dx', 'Dy', 'int', 'int*', f'y::{out}*', 'int[2]', f'y::{out}[2]', 'long']
    # beside the concept
    pills = []
    for _ in range(R.choice([0, 1, 1, 2])):
        z = R.random()
        if z < .12:
            pills.append(f'void {name}() = delete;')
        elif z < .22:
            pills.append(f'void {name}(...) = delete;')
        else:
            q = R.choice(['{}&', '{}&', 'const {}&', '{}&&', '{}', '{} (&)[2]'])
            two = arity == 2 and R.random() < .4
            p = q.format('T') if arity == 1 else q.format('T') + ', ' + q.format('U' if two else 'T')
            pills.append(f'template <class T{", class U" if two else ""}> {R.choice(["", "", "", "requires (sizeof(T) > 1) "])}void {name}({p}){R.choice([" = delete;", " = delete;", " {}"])}')
    two = arity == 2 and R.random() < .3
    a = '$a' if arity == 1 else R.choice(['$a, $b', '$a, $b', '$a, $b', '$a, $a'])
    decls.append(f'namespace x {{ {R.choice(DV)} }}')
    decls += [f'namespace x {{ {p} }}' for p in pills]
    decls.append(f'namespace x {{ {detectors(R, f"{name}({a})", two)} }}')
    cv = lambda t: R.choice([t, t, t, t, t, f'const {t}', f'{t}&', f'const {t}&'])
    checks = []
    if two:
        checks = [f'pf("%d", (int)x::H<{cv(R.choice(types))}, {cv(R.choice(types))}>);' for _ in range(12)]
    else:
        checks = [f'pf("%d", (int)x::H<{cv(t)}>);' for t in R.sample(types, min(12, len(types)))]
    return Case(decls, checks)


# g++ 13 and clang++ 18 count a deleted special member as a trivial one, [class.prop]/1-2 does
# not: a class with one is not asked about, `kept` is false.
KEPT = ('template <class T, bool B = true> constexpr bool kept = __is_constructible(T, T&&) && __is_constructible(T, const T&) && __is_assignable(T&, T&&) '
        '&& __is_assignable(T&, const T&) && (!B || __is_constructible(T));')
TRIVIAL = '(kept<$> && __is_trivial($))'
COPYABLE = '(kept<$, false> && __is_trivially_copyable($))'
TRAITS1 = ['__is_nothrow_constructible($)', '__is_nothrow_constructible($)', '__is_constructible($)', '__is_nothrow_constructible($[2])',
           '__is_constructible($, $&)', '__is_constructible($, const $&)', '__is_constructible($, $&&)', '__is_nothrow_constructible($, $&&)',
           '__is_nothrow_constructible($, const $&)', '__is_assignable($&, $&&)', '__is_assignable($&, const $&)', '__is_nothrow_assignable($&, $&&)',
           '__is_nothrow_assignable($&, const $&)', '__is_constructible($, int)', '__is_nothrow_constructible($, int)', COPYABLE,
           '__is_trivially_constructible($)', '__is_trivially_constructible($, const $&)', '__is_aggregate($)', '__is_empty($)', '__is_polymorphic($)',
           '__is_standard_layout($)', TRIVIAL, '__is_abstract($)', '__has_virtual_destructor($)', 'noexcept($())', 'noexcept($())', 'noexcept($$BR)',
           'requires { $(); }', 'requires { $$BR; }', 'requires { $(1); }', 'requires { ${1}; }', 'requires { ${1, 2}; }', 'requires($ a) { a = a; }',
           'requires { new $; }', 'requires { new $[2]; }', 'noexcept(new (pw) $)', 'noexcept($(dv<$&>()))', 'noexcept($(dv<$>()))', 'noexcept(dv<$&>() = dv<$>())',
           'noexcept(dv<$&>().~$())', 'requires($& a) { $(a); }', 'requires($& a) { $(static_cast<$&&>(a)); }']
STDTRAITS = ['is_default_constructible_v<$>', 'is_nothrow_default_constructible_v<$>', 'is_copy_constructible_v<$>', 'is_nothrow_copy_constructible_v<$>',
             'is_move_constructible_v<$>', 'is_nothrow_move_constructible_v<$>', 'is_copy_assignable_v<$>', 'is_move_assignable_v<$>', 'is_nothrow_move_assignable_v<$>',
             'is_destructible_v<$>', 'is_nothrow_destructible_v<$>', 'is_trivially_destructible_v<$>', 'is_convertible_v<$, int>', 'is_convertible_v<int, $>',
             'is_nothrow_convertible_v<int, $>', 'is_constructible_v<$, int, int>', 'is_default_constructible_v<$[2]>', 'is_swappable_v<$>', 'is_nothrow_swappable_v<$>',
             '(kept<$, false> && std::is_trivially_copyable_v<$>)', 'is_nothrow_constructible_v<$, int>', 'is_trivially_default_constructible_v<$>']


def traits(R):
    """Classes with random members, initializers, bases and special members,
    and what the traits and noexcept say of them."""
    inc = R.random() < .35
    from vocab import GLOBALS
    decls = [GLOBALS, KEPT, 'template <class T> T&& dv() noexcept; int ft() { return 1; } int fn() noexcept { return 2; } constexpr int fc() { return 3; }',
             'struct Th { Th() {} Th(int) {} int k; };', 'struct No { No() noexcept {} No(int) noexcept {} int k; };', 'struct Dt { ~Dt() noexcept(false) {} int k; };',
             'struct Vi { virtual ~Vi() {} int k = 1; };', 'struct Dd { Dd(int = 3) {} int k; };', 'struct Dn { Dn(int = 3) noexcept {} int k; };', 'struct Df { Df() = delete; int k; };',
             'struct Ds { ~Ds() = delete; int k; };', 'struct Mo { Mo() = default; Mo(Mo&&) = default; };', 'struct Cc { Cc() = default; Cc(const Cc&) {} };',
             'struct Ct { operator int() const { return 1; } };', 'struct Cn { operator int() const noexcept { return 1; } };', 'struct Ex { Ex() = default; explicit Ex(int) {} int k = 1; };',
             'struct Op { int g() const { return 1; } int operator+(int) const { return 1; } int operator[](int) const noexcept { return 1; } int operator()() const { return 2; } int m = 1; };',
             'enum En { e0 };', 'template <class T> struct Bx { T t; };', 'template <class T> struct Bi { T t = T(); };',
             'template <class T> struct Bd { Bd() = default; T t; };', 'template <class T> struct Bn { Bn() noexcept(noexcept(T())) {} T t; };',
             'template <class T> struct Bv { Bv() noexcept(__is_nothrow_constructible(T)) = default; T t; };', 'template <class T> struct Be : T { using T::T; };']
    base = ['Th', 'No', 'Dt', 'Vi', 'Dd', 'Dn', 'Df', 'Ds', 'Mo', 'Cc', 'Ct', 'Ex']
    names = list(base) + [f'{b}<{R.choice(["int", "Th", "No", "Dd", "Ct", "Mo"])}>' for b in ('Bx', 'Bi', 'Bd', 'Bn', 'Bv', 'Be')]
    own = []
    val = lambda: R.choice(['3', 'ft()', 'fn()', 'fc()', 'vi', 'vi + 1', 'cx + 1', 'Ct()', 'Cn()', 'Op().g()', 'Op() + 1', 'Op()[1]', 'Op()()', 'Op().m', 'e0', '2.5', 'vi ? ft() : 0',
                            'noexcept(ft())', '(int)sizeof(int)', '(ft(), 1)', '[] { return 1; }()', 'int(Ct())', 'Op{}.m', '*pi', "'a'", 'vi = 4', 'cxf(2)', '-Ct()', 'Ct() + 1', 'Bx<int>{3}.t',
                            'f0(1)', 'p0(1)', 'static_cast<int>(2.5)', '!ft()', '*new int(3)'])
    for k in range(R.randint(2, 4)):
        n = f'D{k}'
        bs = [b for b in R.sample(names, 2) if R.random() < .3]
        head = ' : ' + ', '.join(R.choice(['', '', 'virtual ']) + b for b in bs) if bs else ''
        c = R.choice(['', '', '', f'{n}() = default;', f'{n}() = default;', f'constexpr {n}() = default;', f'{n}() noexcept = default;', f'{n}() {{}}', f'{n}() noexcept {{}}',
                      f'{n}(int) {{}}', f'explicit {n}() = default;', f'{n}() = default; {n}(const {n}&) = default;', f'{n}() noexcept(sizeof(int) == 4);',
                      f'{n}() noexcept(noexcept({R.choice(names)}())) {{}}', f'{n}() = default; {n}(const {n}&) = delete;', f'{n}() = default; {n}({n}&&) noexcept(false) {{}}'])
        m = []
        for j in range(R.choice([0, 1, 1, 2, 3])):
            f = f'm{j}'
            t = R.choice(names)
            m.append(R.choice([f'int {f};', f'int {f} = {val()};', f'int {f} = {val()};', f'int {f} = {val()};', f'int {f}{{{val()}}};', f'int {f}{{}};', f'long {f} = {val()};', f'bool {f} = {val()};',
                               f'{t} {f};', f'{t} {f};', f'{t} {f}{{}};', f'{t} {f} = {t}();', f'{t} {f} = {{}};', f'{t} {f}[2];', f'Th {f} = {val()};', f'No {f}{{{val()}}};', f'No {f} = No();',
                               f'int {f} : 5 = {val()};', f'int {f}[2] = {{{val()}, 2}};', f'const int {f} = {val()};', f'int& {f} = vi;', f'const int& {f} = vi;', f'const int {f};',
                               f'struct {{ int q = {val()}; }} {f};', f'struct {{ int {f}q = {val()}; }};', f'union {{ int {f}a = {val()}; long {f}b; }};', f'struct In{j} {{ {t} q; }} {f};',
                               f'static inline int {f} = {val()};', f'mutable int {f} = {val()};', f'int* {f} = nullptr;', f'int* {f} = &vi;', f'int* {f} = new int(3);', f'const char* {f} = "x";',
                               f'Bx<int> {f} = {{{val()}}};', f'Bx<int> {f}{{{val()}}};', f'{t} {f} = {{{val()}}};', f'int (*{f})(int) = f0;', f'using U{j} = {t}; U{j} {f};', f'En {f} = e0;', f'int {f}(int);']))
        x = R.random()
        if x < .06:
            m.append(f'~{n}() noexcept(false) {{}}')
        elif x < .1:
            m.append(f'virtual ~{n}() = default;')
        elif x < .13:
            m.append(f'virtual void vv() = 0;')
        elif x < .2:
            m.append(f'{n}& operator=(const {n}&) {R.choice(["= default;", "= delete;", "noexcept { return *this; }", "{ return *this; }"])}')
        acc = R.choice(['', '', '', '', '', 'private: ', 'protected: ']) if c else ''
        tmpl = R.random() < .15
        decls.append(f'{"template <class T> " if tmpl else ""}struct {n}{head} {{ {acc}{c} {"public: " if acc else ""}{" ".join(m)} }};'.replace('  ', ' '))
        own.append(f'{n}<int>' if tmpl else n)
        names.append(own[-1])
        if R.random() < .35:
            names.append(f'{R.choice(["Bx", "Bi", "Bd", "Bn", "Bv"])}<{own[-1]}>')
            own.append(names[-1])
    checks = []
    for t in own:
        for _ in range(5):
            k = R.choice(STDTRAITS if inc and R.random() < .5 else TRAITS1)
            e = ('std::' if k.startswith('is_') else '') + k.replace('$$BR', '${}').replace('$', t)
            checks.append(R.choice([f'pf("%d", (int)({e}));', f'constexpr bool q = {e}; pf("%d", (int)q);']))
        if R.random() < .5:
            k = R.choice(TRAITS1).replace('$$BR', '${}')
            decls.append(f'template <class T> constexpr bool tv{len(decls)} = {k.replace("$", "T")};')
            checks += [f'pf("%d", (int)tv{len(decls) - 1}<{u}>);' for u in R.sample(own + names, 2)]
    return Case(decls, checks, ['new'] + (['type_traits', 'utility'] if inc else []))


EXPRS = ['$a + $b', '$a == $b', '$a < $b', '$a = $b', '*$a', '&$a', '$a[0]', '$a[$b]', '$a()', '$a($b)', '$a.a', '$a.f()', '$a->a', '++$a', '$a++', '--$a', '!$a', '-$a', '~$a',
         '$a += $b', '$a << 1', '$a && $b', 'static_cast<$U>($a)', '($U)$a', '$U($a)', '$U{$a}', '$T{}', '$T()', '$T($b)', 'new $T', 'new $T($b)', 'delete $a', 'throw $a',
         '$a ? 1 : 2', '$b ? $a : $a', 'true ? $a : $b', '$a, $b', '$a - $b', '$a * 2', '$a % 2', 'sizeof($T)', 'sizeof($a)', '$a.~$T()', 'reinterpret_cast<long long&>($a)', 'const_cast<$T&>($a)',
         'fo($a)', 'fo($a, $b)', 'fv($a)', 'typename $T::type', 'typename $T::type; typename $U::type', '$T::v', '$T::type::v', 'typename W0<$T>', 'typename W0<$T>::type', 'W0<$T>()', 'W0<$T>::v',
         '$a->f()', '$a.*$b', '[](auto x) { return x; }($a)', '*$a = $b', '*$a++', '$a[0] = $b', 'fo(*$a)', 'fo(&$a)', 'static_cast<$T&&>($a)', 'noexcept($a)', '(void)$a', '$a |= $b', 'int($a)', 'fo($T())',
         '$a.operator int()', '+$a', '$a <=> $b', '$a != $b', '$a > 0', '$a == nullptr', '$a == 0', '$a = {}', '$a = nullptr', '$a = 0', 'for_($a)']


def expressions(R):
    """Requirements over any expression, for all sorts of types."""
    w = World(R).populate(1, 4, templates=.5)
    w.add(SAME)
    w.add(f'{R.choice(DV)}')
    w.add('template <class T> struct Wz { using type = T; static constexpr int v = 2; };'.replace('Wz', 'W9'))
    if 'W0' not in w.templates:
        w.add('template <class T> struct W0 { using type = T; static constexpr int v = 2; T t; };')
    w.add('struct M0 { int a = 1; using type = int; static constexpr int v = 2; int f() const { return 3; } int operator()(int) { return 1; } int& operator*() { return a; } M0* operator->() { return this; } bool operator==(const M0&) const = default; };')
    w.add('struct M1 : M0 { using type = M0; private: int pr; void f(); };')
    for _ in range(R.randint(1, 3)):
        if R.random() < .3:
            w.add(f'template <class T> {R.choice(["int", "void", "T"])} fo({template_param(R, w)});')
        else:
            w.add(f'{R.choice(["int", "void", "int&", "long"])} fo({w.decorate(w.type())});')
    w.add(f'void fo({w.decorate(w.type())}, {w.decorate(w.type())});')
    w.add('template <class T> auto fv(T t) -> decltype(t + 1);')
    decls = w.decls
    types = [t for t in w.classes + ['M0', 'M1'] + w.enums] * 2 + ['int', 'int*', 'const int*', 'double', 'bool', 'char', 'void', 'void*', 'int&', 'const int', 'int&&', 'int[2]', 'int(int)', 'int(*)(int)',
                                                                 'M0*', 'const char*', 'long', 'unsigned', 'const M0', 'M0&', 'decltype(nullptr)', 'int M0::*']
    checks = []
    for k in range(R.randint(2, 4)):
        two = R.random() < .4
        e = R.choice(EXPRS)
        two = two or '$b' in e or '$U' in e
        other = 'U' if two else 'T'
        if e.startswith('typename'):
            d = f'template <class T{", class U" if two else ""}> concept H = requires {{ {e.replace("$T", "T").replace("$U", other)}; }};'
        else:
            d = detectors(R, e.replace('$T', 'T').replace('$U', other), two)
        ns = f'n{k}'
        decls.append(f'namespace {ns} {{ {d} }}')
        for _ in range(6):
            a = R.choice(types) + (f', {R.choice(types)}' if two else '')
            checks.append(f'pf("%d", (int){ns}::H<{a}>);')
    return Case(decls, checks)


def generate(R):
    return R.choice([adl, adl, traits, traits, expressions])(R)
