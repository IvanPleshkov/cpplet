"""Family `expr`: integer conversions, bit-fields, order of evaluation where it
is fixed, casts next to parentheses, `<` that compares or opens a list.

An arithmetic check computes its value twice: as a constant expression, which a
compiler refuses when it is undefined, and at run time."""
from engine import Case

VARS = ['a', 'b', 'c', 'u', 'v', 'l', 'q', 'w', 's', 't', 'h', 'k', 'm', 'x', 'd', 'e', 'f']
CTX = ('int a = {0}, b = {1}, c = 2; unsigned u = {2}, v = 4000000000u; long l = {3}; long long q = -3; unsigned long long w = 5; short s = -7; unsigned short t = 65535; signed char h = -128; unsigned char k = 200; char m = 65; bool x = true; '
       'double d = 2.5; E e = eb; F f = F::fb;')
PRE = ['enum E { ea = -1, eb = 3 }; enum class F : unsigned char { fa = 1, fb = 250 }; using I = int; using UL = unsigned long; typedef short Sh;',
       'constexpr int id(int) { return 1; } constexpr int id(unsigned) { return 2; } constexpr int id(long) { return 3; } constexpr int id(unsigned long) { return 4; } constexpr int id(long long) { return 5; } constexpr int id(unsigned long long) { return 6; } constexpr int id(bool) { return 7; } '
       'constexpr int id(char) { return 8; } constexpr int id(signed char) { return 9; } constexpr int id(unsigned char) { return 10; } constexpr int id(short) { return 11; } constexpr int id(unsigned short) { return 12; } constexpr int id(double) { return 13; } constexpr int id(float) { return 14; }',
       'void out(double x) { if (x < 1e15 && x > -1e15) pf("%d ", (long long)(x * 4)); else pf("big "); } template <class T> void out(T x) { pf("%d ", x); } void out(E x) { pf("E%d ", (int)x); } void out(F x) { pf("F%d ", (int)x); } void out(char x) { pf("%d ", (int)x); }',
       'template <class T> constexpr int vt = 6; template <class T> constexpr T ft(T t) { return t; } template <class T> struct St { T t; static constexpr int v = 3; static constexpr int fn(int k) { return k + 1; } }; template <int N> constexpr int nt(int k) { return N + k; } template <bool B> constexpr int bt(int k) { return B + k; }',
       'namespace n { template <class T> constexpr int a = 4; template <class T> constexpr int b(T t) { return t; } constexpr int c = 2; int d = 7; }']
CASTS = ['int', 'unsigned', 'long', 'long long', 'unsigned long long', 'short', 'unsigned short', 'char', 'signed char', 'unsigned char', 'bool', 'double', 'E', 'F', 'I', 'Sh', 'UL']


def arith(R, d):
    """Arithmetic over all the integer types."""
    if d <= 0:
        return R.choice(VARS[:14] * 2 + VARS + ['1', '0', '3u', '-1', '7L', '2ull', '0x7fffffff', '0x80000000', "'a'", 'true', '1.5', '(int)f', 'ea', '10', '0xffu', '1ll'])
    a, b = arith(R, d - 1 - R.randrange(2)), arith(R, d - 1 - R.randrange(2))
    o = R.randrange(16)
    if o < 5:
        return f'({a} {R.choice(["+", "-", "*", "/", "%", "&", "|", "^"])} {b})'
    if o < 7:
        return f'({a} {R.choice(["<", ">", "<=", ">=", "==", "!=", "&&", "||"])} {b})'
    if o == 7:
        return f'({a} {R.choice(["<<", ">>"])} {R.choice(["1", "3", "7u", "c", "(b & 7)"])})'
    if o == 8:
        return f'({a} ? {b} : {arith(R, d - 1)})'
    if o < 11:
        t = R.choice(CASTS)
        return R.choice([f'({t}){a}', f'({t})({a})', f'static_cast<{t}>({a})', f'{t}({a})' if ' ' not in t else f'({t})({a})'])
    if o == 11:
        return R.choice(['-', '~', '!', '+']) + f'({a})'
    if o == 12:
        return f'id({a})'
    if o == 13:
        return f'(int)sizeof({a})'
    if o == 14:
        return f'({a}, {b})'
    return f'ft<{R.choice(["int", "long", "unsigned", "short", "char"])}>({a})'


def value(R):
    return CTX.format(R.randint(-20, 100), R.randint(1, 9), R.randint(0, 50), R.randint(-9, 9))


def pure(R):
    e = arith(R, R.choice([2, 2, 3, 3, 4]))
    c = value(R)
    return f'{{ constexpr {c.replace("; ", "; constexpr ").rstrip()} constexpr auto r = {e}; out(r); pf("%d ", id(+r)); }} {{ {c} auto r = {e}; out(r); }}'.replace('constexpr }', '}')


def assigned(R):
    """Compound assignment and ++ on every type, bit-fields too."""
    c = value(R)
    if R.random() < .5:
        t = R.choice(['int', 'unsigned', 'long long', 'short', 'unsigned char', 'signed char', 'bool', 'E', 'unsigned long long'])
        w = R.randint(1, 8 if 'char' in t else 9)
        t2, w2 = R.choice(['int', 'unsigned', 'long long', 'unsigned short']), R.randint(1, 12)
        fields = f'struct B {{ {t} p : {1 if t == "bool" else w}; {t2} r : {w2}; {R.choice(["", "int : 0; ", "unsigned : 3; "])}int z : 5{R.choice(["", " = 3"])}; }}'
        steps = ' '.join(R.choice([f'o.r = {arith(R, 1)};', f'o.z = {arith(R, 1)};', 'o.r += 5;', '++o.r;', 'o.z--;', f'o.r {R.choice(["|", "&", "^", "-", "*"])}= {arith(R, 0)};', 'o.p = o.r;' if t != 'E' else 'o.p = ea;', 'out(o.r = 77);', 'out(o.z++);',
                                    'B o2 = o; out(o2.z);', 'out(o.r + o.z);', 'out(id(o.r));', 'out(o.r < 1u);', 'out(-o.r);', f'out(o.z {R.choice(["<", ">", "=="])} u);']) for _ in range(5))
        return f'{c} {fields}; B o{{}}; {steps} out(o.p); out(o.r); out(o.z); out((int)sizeof(B));'
    v = R.choice(['a', 'u', 'l', 'q', 'w', 's', 't', 'h', 'k', 'm', 'd'])
    ops = ['+=', '-=', '*=', '&=', '|=', '^=', '<<=', '>>=', '/=', '%=', '='] if v != 'd' else ['+=', '-=', '*=', '/=', '=']
    small = lambda o: R.choice(['1', '2', '3']) if o[0] in '<>/%' else arith(R, 1)
    steps = ' '.join(R.choice([f'{v} {(o := R.choice(ops))} {small(o)};', f'out({v} {R.choice(ops[:6])} {arith(R, 0)});', f'out(++{v});', f'out({v}--);', f'({v} += 2) -= 1;', f'out(({v}++, {v} + 1));']) for _ in range(4))
    return f'{c} {steps} out({v});'


def atom(R):
    return R.choice(['a', 'b', 'c', 'd', '1', '2', '5', '(c)', 's.a', 's.b', 'q->a', 'q->b', 's.size()', 'q->size()', 'arr[1]', 'arr[c]', '(I)(arr)[2]', '(L)(arr)[1]', '(inc)(arr)[1]', '(idf)(b)', '*pp', '(I)a', '(I)(b)', 'vt<I>', 'vt<char>', 'St<I>::v',
                     'St<I>::fn(a)', 'ft<I>(b)', 'ft<L>(c)', 'nt<2>(a)', 'nt<(1 < 2)>(b)', 'bt<(3 > 2)>(a)', 'n::a<I>', 'n::b<I>(a)', 'n::c', 'n::d', 's.g<I>(b)', 'q->g<char>(1)', 's.arr[0]', 'I(b)', 'I{3}', '-a', '!b', '~c', '(a, b)', '(int)sizeof(a)',
                     '(int)sizeof(I*)', '*(I(*))pp', '(*(I(*)[2])arr)[1]', 'ga', '(b)', '(a)', 'St<St<I>>::v', '[&] { return a; }()', '(s.*pm)', '(q->*pm)', '(*pf)(a)', 'pf(b)', 'arr[a < b]', '*&a', '(int)(a)', '(char)b', 'p[1]', '+(a)', '(I)-a', '(I)+b', '(I)*pp', '(I)~a'])


def ambiguous(R, d):
    if d <= 0:
        return atom(R)
    o = R.choice(['<', '<', '<', '>', '>', '>', '&&', '||', '*', '*', '&', '+', '-', '<=', '>=', '==', '!=', '(', '?', '|', '^', '>>', '<<'])
    l, r = ambiguous(R, d - 1 - R.randrange(2)), ambiguous(R, d - 1 - R.randrange(2))
    if o == '(':
        return f'({l})'
    if o == '?':
        return f'({l} ? {r} : {ambiguous(R, d - 2)})'
    if o in ('>>', '<<'):
        return f'(({l}) & 63) {o} (({r}) & 3)'
    return f'({l} {o} {r})' if R.random() < .15 else f'{l} {o} {r}'


def syntax(R):
    """Expressions over names that are variables here and templates there."""
    e = lambda: ambiguous(R, 2)
    s = R.choice([f'pf("%d ", (int)({e()}));', f'pf("%d ", two({e()}, {e()}));', f'{{ int r[] = {{{e()}, {e()}}}; pf("%d %d ", (int)sizeof(r), r[0]); }}', f'if ({e()}) pf("t "); else pf("f ");', f'{{ int z = {e()}; pf("%d ", z); }}',
                  f'{{ int z({e()}); pf("%d ", z); }}', f'{{ int z{{int({e()})}}; pf("%d ", z); }}', f'for (int i = 0; i < 2 && ({e()}); ++i) pf("%d ", i);', f'pf("%d ", [&] {{ return {e()}; }}() ? 1 : 0);', f'{{ auto z = two({e()}, arr[1]) * two(1, {e()}); pf("%d ", z); }}',
                  f'arr[({e()}) & 3] = 9; pf("%d ", arr[({e()}) & 3]);', f'switch ({e()}) {{ case 0: pf("0 "); break; case 1: pf("1 "); break; default: pf("d "); }}'])
    pre = 'M s; const M* q = &s; int d = 3; int arr[4] = {4, 3, 2, 1}; int* p = arr; int* pp = arr; int (*pf_)(int) = idf; int M::*pm = &M::b;'
    s = s.replace('(*pf)(', '(*pf_)(').replace(' pf(b)', ' pf_(b)').replace('(pf(b)', '(pf_(b)')
    x = R.randrange(4)
    if x == 0:
        return f'int a = 1, b = 5, c = 2; {pre} {s}'
    if x == 1:
        return f'auto run = []<class T>(T a) {{ int b = 5, c = 2; {pre} {s} }}; run(1);'
    if x == 2:
        return f'struct Z {{ int c = 2, a = 9; void run(int b) const {{ {pre} {s} }} }}; Z().run(3);'
    return f'int c = 2; auto run = [&](auto a, int b) {{ {pre} {s} }}; run(4, 1);'


def order(R):
    """What C++17 orders: `=` right to left, <<, [], ->*, calls after their
    callee, lists, && || ?: and the comma."""
    k = [0]

    def t():
        k[0] += 1
        return f't({k[0]})'
    pick = [lambda: f'arr[{t()}] = {t()};', lambda: f'arr[{t()} & 3] += {t()};', lambda: f'o << {t()} << {t()} << {t()};', lambda: f'(o << {t()}).put({t()});', lambda: f'pf("%d ", at({t()})[{t()}]);', lambda: f'int z[] = {{{t()}, {t()}, {t()}}}; pf("%d ", z[1]);',
            lambda: f'pf("%d ", ({t()}, {t()}));', lambda: f'pf("%d ", (int)({t()} > 1 && {t()} > 9));', lambda: f'pf("%d ", (int)({t()} > 9 || {t()} > 1));', lambda: f'pf("%d ", {t()} > 1 ? {t()} : {t()});', lambda: f'pick({t()})({t()});', lambda: f'P2 z{{{t()}, {t()}}}; pf("%d ", z.a - z.b);',
            lambda: f'int z = {t()}, y = z + {t()}; pf("%d ", y);', lambda: f'at({t()})[{t()} & 3] = {t()};', lambda: f'o.put({t()}).put({t()});', lambda: f'arr[{t()} & 3] = arr[{t()} & 3] = {t()};', lambda: f'(at({t()}) + 1)[0] = {t()};', lambda: f'pf("%d ", *(at({t()}) + 1));',
            lambda: f'for (int i = {t()}; i < {t()}; i += {t()}) pf("i ");', lambda: f'P2 y[2] = {{{{{t()}, {t()}}}, {{{t()}}}}}; pf("%d ", y[1].b);']
    return ('for (int& e : arr) e = 0; '         # a check must not depend on the ones before it
            + ' '.join('{ ' + R.choice(pick)() + ' }' for _ in range(R.randint(2, 4))) + ' pf("%d %d", arr[1], arr[3]);')


def generate(R):
    decls = list(PRE)
    kind = R.choice(['pure', 'pure', 'syntax', 'syntax', 'order', 'mixed'])
    if kind in ('syntax', 'mixed'):
        decls += ['using L = long; int ga = 8; int* inc(int* p) { return p + 1; } int idf(int k) { return k; } int two(int x, int y) { return x * 7 + y; }',
                  'struct M { int a = 2, b = 7; template <class T> int g(T t) const { return t + a; } int size() const { return 4; } int arr[2] = {5, 6}; };']
    if kind == 'order':
        decls += ['int arr[32]; int t(int k) { pf("t%d ", k); return k; } int* at(int k) { pf("@%d ", k); return arr; } struct O { O& operator<<(int k) { pf("<%d ", k); return *this; } O& put(int k) { pf("p%d ", k); return *this; } } o; struct P2 { int a; int b = t(7); }; '
                  'void ca(int k) { pf("a%d ", k); } void cb(int k) { pf("b%d ", k); } auto pick(int k) { pf("k%d ", k); return k > 1 ? ca : cb; }']
    f = {'pure': [pure, assigned], 'syntax': [syntax], 'order': [order], 'mixed': [pure, assigned, syntax]}[kind]
    return Case(decls, [R.choice(f)(R) for _ in range(R.randint(9, 13))])
