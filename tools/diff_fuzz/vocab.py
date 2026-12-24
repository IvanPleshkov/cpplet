"""Types, values and classes the generators of tools/diff-fuzz.py share.

A generator may write what a compiler refuses: the engine drops such a line.
So a `World` only has to be right often, not always."""

GLOBALS = ('int vi = 3; const int ci = 4; unsigned vu = 5; long vl = 6; long long vq = 7; short vs = 8; char vc = \'c\'; '
           'bool vb = true; float vf = 1.5f; double vd = 2.5; int* pi = &vi; const int* pc = &vi; void* pw = &vi; '
           'const char* ps = "ps"; int ar[3] = {1, 2, 3}; const int ca[2] = {4, 5}; int f0(int a) { return a + 1; } '
           'int (*p0)(int) = f0; int** pp = &pi; int thr() { return 5; } int nth() noexcept { return 6; } '
           'constexpr int cx = 2; constexpr int cxf(int a) { return a + 1; }')

# spelling: (lvalues, const lvalues, prvalues)
BUILTIN = {
    'int': ('vi ar[1] *pi'.split(), 'ci *pc ca[0] cx'.split(), ['1', '0', '(0)', 'vi + 1', '300', '-1', 'int(2)', 'f0(1)', 'cxf(3)']),
    'long': (['vl'], [], ['2L', '0L', 'vl + 1']),
    'long long': (['vq'], [], ['3LL', 'vq - 1']),
    'unsigned': (['vu'], [], ['1u', '0u', '4000000000u']),
    'short': (['vs'], [], ['short(3)']),
    'char': (['vc'], [], ["'a'", "'\\0'", 'char(65)']),
    'bool': (['vb'], [], ['true', 'false', '!vi', 'vi > 2']),
    'float': (['vf'], [], ['1.5f', 'vf * 2']),
    'double': (['vd'], [], ['2.5', '1.0', 'vd + 1', 'vi / 2.0']),
    'int*': (['pi'], [], ['&vi', 'ar', '&ar[1]', 'pi + 1', 'nullptr']),
    'const int*': (['pc'], [], ['&ci', 'ca', '&ca[1]', '&cx']),
    'void*': (['pw'], [], ['(void*)pi']),
    'const void*': ([], [], ['(const void*)pi']),
    'const char*': (['ps'], [], ['"a"', '"ab"', 'ps + 1']),
    'int**': (['pp'], [], ['&pi']),
    'int(*)(int)': (['p0'], [], ['f0', '&f0', '[](int a) { return a; }', '+[](int a) { return a * 2; }']),
    'decltype(nullptr)': ([], [], ['nullptr']),
}
NUMBERS = ['int', 'int', 'int', 'long', 'long long', 'unsigned', 'short', 'char', 'bool', 'float', 'double']
POINTERS = ['int*', 'const int*', 'void*', 'const void*', 'const char*', 'int**', 'int(*)(int)', 'decltype(nullptr)']


class World:
    def __init__(self, R):
        self.R = R
        self.decls = [GLOBALS]
        self.vals = {k: tuple(list(x) for x in v) for k, v in BUILTIN.items()}
        self.classes = []                   # spellings of class types, instances of templates too
        self.enums = []
        self.templates = []                 # names of class templates with one type parameter
        self.bases = {}

    def add(self, line):
        self.decls.append(line)

    # -- types
    def scalar(self):
        R = self.R
        x = R.random()
        if self.enums and x < .15:
            return R.choice(self.enums)
        if x < .72:
            return R.choice(NUMBERS)
        return R.choice(POINTERS)

    def cls(self):
        return self.R.choice(self.classes) if self.classes else 'int'

    def type(self, p_class=.55):
        return self.cls() if self.R.random() < p_class else self.scalar()

    def ptr_to_class(self):
        return self.R.choice(['', '', 'const ']) + self.cls() + '*'

    def decorate(self, t, refs=True):
        """A parameter type made from t."""
        R = self.R
        if '(*)' in t:
            return t
        c = 'const ' if not t.endswith('*') else ''
        post = ' const' if t.endswith('*') else ''
        return R.choice([t, t, t, f'{c}{t}{post}&', f'{c}{t}{post}&', f'{c}{t}{post}&', f'{t}&', f'{t}&', f'{t}&&', f'{t}&&',
                         f'{c}{t}{post}&&', f'{c}{t}{post}'] if refs else [t, t, f'{c}{t}{post}'])

    # -- values
    def value(self, t):
        """An expression of the type t, of a random value category."""
        R = self.R
        if t.endswith('*') and t.replace('const ', '')[:-1] in self.vals and t not in self.vals:
            lv, clv, _ = self.vals[t.replace('const ', '')[:-1]]
            pool = ['&' + x for x in lv + clv if WORDY(x)]
            return R.choice(pool) if pool else 'nullptr'
        lv, clv, pr = self.vals.get(t, ([], [], []))
        x = R.random()
        if x < .32 and lv:
            return R.choice(lv)
        if x < .47 and clv:
            return R.choice(clv)
        if x < .60 and lv:
            return f'static_cast<{t}&&>({R.choice(lv)})'
        if x < .64 and lv:
            return f'static_cast<const {t}&&>({R.choice(lv)})'
        if pr:
            return R.choice(pr)
        return R.choice(lv + clv) if lv or clv else '0'

    def any_value(self, p_class=.55):
        R = self.R
        if R.random() < .06:
            return R.choice(['{}', '{1}', '{1, 2}', '{vi}', '{2.5}', '{nullptr}'])
        if self.classes and R.random() < .1:
            return self.value(self.cls() + '*')
        return self.value(self.type(p_class))

    # -- classes
    def enum(self):
        n = f'E{len(self.enums)}'
        self.add(self.R.choice([f'enum {n} {{ {n.lower()}a, {n.lower()}b = 5 }};', f'enum class {n} {{ {n.lower()}a, {n.lower()}b }};',
                                f'enum {n} : unsigned char {{ {n.lower()}a = 1, {n.lower()}b }};',
                                f'enum class {n} : short {{ {n.lower()}a, {n.lower()}b }};']))
        q = f'{n}::{n.lower()}'
        self.vals[n] = ([f'g{n}'], [], [q + 'a', q + 'b', f'{n}(1)'])
        self.enums.append(n)
        self.add(f'{n} g{n} = {q}b;')

    def klass(self, conversions=True, extra=''):
        """A class with random constructors, conversions and bases."""
        R = self.R
        n = f'C{len(self.classes)}'
        m, how = [], []                      # members; ways to write a value
        bases = [b for b in self.classes if '<' not in b]
        head = ''
        if bases and R.random() < .35:
            b = R.choice(bases)
            head = ' : ' + R.choice(['', '', '', 'public ', 'virtual ']) + b
            self.bases[n] = b
        x = R.random()
        if x < .28:
            how.append(n + '{}')
        elif x < .42 and not head:
            m.append('int a; int b;')
            how += [n + '{1, 2}', n + '{}']
        else:
            m.append('int a = 1;')
            if R.random() < .75:
                m.append(R.choice([f'{n}() {{}}', f'{n}() = default;', f'{n}() noexcept {{}}']))
                how += [n + '()', n + '{}']
            for _ in range(R.choice([0, 1, 1, 2, 2, 3]) if conversions else 1):
                t = self.type(.35) if R.random() < .8 else self.ptr_to_class()
                e = R.choice(['', '', '', '', 'explicit '])
                y = R.random()
                if y < .12:
                    m.append(f'{e}{n}({self.decorate(t)}) = delete;')
                elif y < .24:
                    q = R.choice(['T', 'T&&', 'const T&', 'T*', 'T&'])
                    m.append(f'template <class T> {e}{n}({q}) : a(3) {{}}')
                    how.append(f'{n}({self.value(self.scalar())})')
                elif y < .32:
                    m.append(f'{e}{n}({self.decorate(t)}, {self.scalar()}) : a(4) {{}}')
                else:
                    m.append(f'{e}{n}({self.decorate(t)}) : a({len(m)}) {{}}')
                    how.append(f'{n}({self.value(t)})')
        if conversions:
            for _ in range(R.choice([0, 0, 0, 1, 1, 2])):
                t = self.type(.4) if R.random() < .85 else self.ptr_to_class()
                y = R.random()
                e = R.choice(['', '', '', '', '', 'explicit '])
                c = R.choice([' const', ' const', ' const', '', ' &', ' &&', ' const noexcept'])
                if t in self.classes:
                    v = self.value(t)
                    body = f'return {v};'
                    if y < .25:
                        body, t = f'return o{t};', t + '&'
                    elif y < .4:
                        body, t = f'return o{t};', 'const ' + t + '&'
                elif t in self.vals and '(*)' not in t:
                    body = f'return {self.value(t)};'
                else:
                    continue
                if y > .93:
                    m.append(f'template <class T> {e}operator T(){c} {{ return T(); }}')
                else:
                    m.append(f'{e}operator {t}(){c} {{ {body} }}' if y < .9 else f'{e}operator {t}(){c} = delete;')
        y = R.random()
        if y < .06:
            m.append(f'{n}(const {n}&) = delete;')
        elif y < .12:
            m.append(f'{n}(const {n}&) = default; {n}({n}&&) = delete;')
        elif y < .18:
            m.append(f'{n}({n}&&) = default;')
        elif y < .24:
            m.append(f'{n}(const {n}&) = default;')
        elif y < .28:
            m.append(f'{n}({n}&) {{}}')
        if R.random() < .08:
            m.append(f'~{n}() {{}}')
        R.shuffle(m)
        self.add(f'struct {n}{head} {{ {extra}{" ".join(m)} }};')
        how = how or [n + '{}']
        self.vals[n] = ([f'o{n}'], [f'c{n}'], how)
        self.classes.append(n)
        self.add(f'{n} o{n}{R.choice([" = " + how[0], "{" + how[-1] + "}"])};')
        self.add(f'const {n} c{n} = {how[0]};')
        return n

    def class_template(self):
        R = self.R
        n = f'W{len(self.templates)}'
        body = R.choice([
            'T t = T();', 'T t = T();', '', f'T t = T(); {n}() {{}} {n}(T x) : t(x) {{}}', f'T t = T(); {n}() {{}} template <class U> {n}(const {n}<U>&) {{}}',
            f'{n}() {{}} template <class U> {n}(U&&) {{}}', f'T t = T(); operator T() const {{ return t; }}', 'using type = T; static constexpr int v = 3;',
            f'T t = T(); operator int() const {{ return 1; }}', f'{n}() {{}} explicit {n}(T) {{}}'])
        self.add(f'template <class T> struct {n} {{ {body} }};')
        self.templates.append(n)
        for t in R.sample(['int', 'char', 'long', 'int*'] + self.classes, R.choice([1, 2, 2])):
            s = f'{n}<{t}>'
            i = f'{n}{len(self.classes)}'
            self.vals[s] = ([f'o{i}'], [f'c{i}'], [s + '()', s + '{}'])
            self.classes.append(s)
            self.add(f'{s} o{i}{{}};')
            self.add(f'const {s} c{i}{{}};')
        return n

    def populate(self, lo=2, hi=5, conversions=True, templates=.5, enums=.4):
        R = self.R
        if R.random() < enums:
            self.enum()
        for _ in range(R.randint(lo, hi)):
            self.klass(conversions)
        if R.random() < templates:
            self.class_template()
        return self


def WORDY(x):
    return x.replace('_', 'a').isalnum()


def template_param(R, w, name='T'):
    """A parameter type of a function template: deduced from T."""
    pool = [name, name, name, f'{name}&', f'{name}&', f'const {name}&', f'const {name}&', f'{name}&&', f'{name}&&', f'const {name}&&',
            f'{name}*', f'const {name}*', f'{name}* const&', f'{name} (&)[3]', f'const {name}']
    for t in w.templates:
        pool += [f'{t}<{name}>', f'{t}<{name}>&', f'const {t}<{name}>&', f'const {t}<{name}>&', f'{t}<{name}>&&']
    return R.choice(pool)
