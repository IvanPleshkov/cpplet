"""Reduction of a C++ program for tools/diff-fuzz.py.

The reducer knows brackets, statements and lists, not C++: it proposes a
smaller program, and the caller's `test(text)` says whether the program still
is valid and still shows the defect. The prelude (the printing helpers) stays
as it is; the #include lines are tried like statements.
"""
import re
import time

from engine import PRELUDE

TOKEN = re.compile(r'''[ \t]+|\n|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\d[\w.']*|\w+|::|->\*?|\.\.\.|<<=|>>=|<=>|&&|\|\||<<|[-+*/%&|^=!<>]=|\+\+|--|##|.''')
MAIN = ['int', 'main', '(', ')', '{']
OPEN, CLOSE = {'(': ')', '[': ']', '{': '}'}, {')', ']', '}'}
# The same helpers without a header: they mix what would be printed into the exit
# code. cpplet runs a small program three times as fast this way.
LEAN = (re.sub(r'std::putchar', 'pch', PRELUDE).replace('#include <cstdio>\n', 'unsigned phh = 7; void pch(int c) { phh = phh * 31 + (unsigned)c; }\n'),
        'int main() { main0(); return (int)(phh % 113) + 3; }\n')
HELPERS = [l for l in PRELUDE.split('\n') if l and not l.startswith('#')]
WORD = re.compile(r'\w')


def tokens(text):
    return [t for t in TOKEN.findall(text) if t.strip()]


def join(toks):
    """The tokens as text, one statement or declaration per line."""
    out, line, depth, paren = [], '', 0, 0
    prev = ''
    for i, t in enumerate(toks):
        nxt = toks[i + 1] if i + 1 < len(toks) else ''
        if t == '}' and depth:
            depth -= 1
        need = bool(line) and not no_space(prev, t)
        line += (' ' if need else '') + t
        if t in '([' and t:
            paren += 1
        elif t in ')]' and t:
            paren -= 1
        elif t == '{':
            depth += 1
        prev = t
        if depth == 0 and paren <= 0 and (t == ';' or t == '}' and nxt not in (';', ',', ')', '.', '(', '{', 'else', 'catch')):
            out.append(line)
            line = ''
    if line:
        out.append(line)
    return '\n'.join(out) + '\n'


def no_space(a, b):
    if WORD.match(a[-1]) and WORD.match(b[0]):
        return False
    if b in (';', ',', ')', ']', '...', '.', '->', '::') or a in ('(', '[', '!', '~', '.', '->', '::'):
        return a not in ('return', 'throw', ',') or b in (';', ',', ')')
    if b in ('(', '['):
        return bool(WORD.match(a[-1])) and a not in ('return', 'if', 'for', 'while', 'switch', 'requires', 'co_await') \
            or a in (')', ']', '>', '(')
    if b == '<' and WORD.match(a[-1]) or a == '<' or b == '>' and a not in ('>', '-', '='):
        return a != 'template' and b not in ('<', '::', '=')
    if b in ('&', '*', '&&') and (WORD.match(a[-1]) or a == '>'):
        return a not in ('return', ',')
    if b in ('++', '--') and WORD.match(a[-1]) or a in ('++', '--') and WORD.match(b[0]):
        return True
    return False


class Program:
    """The part of a program the reducer works on, and how to write it."""

    def __init__(self, text):
        self.includes, body = [], []
        helpers = set(HELPERS)
        self.helpers = False
        for l in text.split('\n'):
            if l.startswith('#include'):
                if 'cstdio' not in l:
                    self.includes.append(l.strip())
            elif l in helpers:
                self.helpers = True
            elif not l.startswith('//'):
                body.append(l)
        t = tokens('\n'.join(body))
        end = ['return', '42', ';', '}']
        k = next((i for i in range(len(t)) if t[i:i + 5] == MAIN), None)
        self.lean = k is not None and t[-4:] == end and 'return' not in t[k:-4]
        self.toks = t[:-4] + ['}'] if self.lean else t

    def text(self, toks=None, includes=None, lean=False):
        inc = self.includes if includes is None else includes
        toks = self.toks if toks is None else toks
        head = '\n'.join(inc) + ('\n' if inc else '')
        if lean:
            for i in range(len(toks)):
                if toks[i:i + 5] == MAIN:
                    return head + LEAN[0] + join(toks[:i] + ['void', 'main0'] + toks[i + 2:]) + LEAN[1]
        return head + PRELUDE + join(toks)


def match_brackets(t):
    """partner[i] of every bracket, {} when they do not match."""
    stack, partner = [], {}
    for i, x in enumerate(t):
        if x in OPEN:
            stack.append(i)
        elif x in CLOSE:
            if not stack or OPEN[t[stack[-1]]] != x:
                return {}
            partner[i] = stack[-1]
            partner[stack.pop()] = i
    return partner if not stack else {}


def statements(t, a, b, partner):
    """The statements and declarations in t[a:b], as (from, to)."""
    out, i, start = [], a, a
    while i < b:
        x = t[i]
        if x in OPEN:
            j = partner[i]
            i = j + 1
            if x == '{':
                n = t[i] if i < b else ''
                if n in (';',) or n in ('else', 'catch', ',', '.', '->', '(', ')', '[', '{', '?', ':') or \
                        (n == 'while' and t[start] == 'do') or (n and not WORD.match(n[0]) and n not in ('[', '~', '::', '*', '&', '}')):
                    continue
                out.append((start, i))
                start = i
            continue
        i += 1
        if x == ';':
            out.append((start, i))
            start = i
    if start < b:
        out.append((start, b))
    return out


def list_items(t, a, b, partner):
    """The elements of a comma list t[a:b], as (from, to); template arguments
    count as brackets when they look like ones."""
    out, i, start, angle = [], a, a, 0
    while i < b:
        x = t[i]
        if x in OPEN:
            i = partner[i] + 1
            continue
        if x == '<' and i > a and (WORD.match(t[i - 1][0]) or t[i - 1] == 'template'):
            angle += 1
        elif x == '>' and angle:
            angle -= 1
        elif x == ',' and not angle:
            out.append((start, i))
            start = i + 1
        i += 1
    out.append((start, b))
    return out


def close_angle(t, i, partner):
    """The '>' of the '<' at i, or None."""
    d = 0
    while i < len(t):
        x = t[i]
        if x in OPEN:
            if x == '{':
                return None
            i = partner[i] + 1
            continue
        if x in CLOSE or x == ';':
            return None
        if x == '<':
            d += 1
        elif x == '>':
            d -= 1
            if d == 0:
                return i
        i += 1
    return None


def cut(t, spans):
    out, last = [], 0
    for a, b in sorted(spans):
        if a < last:
            continue
        out += t[last:a]
        last = b
    return out + t[last:]


def by_value(t):
    """How many parameters are classes by value. When they are destroyed is the
    compiler's choice, so `const S& s` must not become `const S s`."""
    classes = {t[i + 1] for i, x in enumerate(t[:-1]) if x in ('struct', 'class', 'union')}
    n = 0
    for i, x in enumerate(t[:-2]):
        if x in classes and (t[i + 1] in (',', ')') or WORD.match(t[i + 1][0]) and t[i + 2] in (',', ')', '=')):
            j = i - (t[i - 1] == 'const')
            n += t[j - 1] == ',' or t[j - 1] == '(' and (t[j - 2] in (')', ']') or WORD.match(t[j - 2][0]) is not None and t[j - 2] not in ('sizeof', 'decltype', 'alignof'))
    return n


def incomplete(t):
    """What makes types incomplete: the classes that are named and nowhere
    defined, and how many arrays have no bound. A smaller program must not
    have more of them than the generated one, or it shows another fault."""
    named, defined, arrays = set(), set(), 0
    for i, x in enumerate(t[:-1]):
        if x in ('struct', 'class', 'union') and WORD.match(t[i + 1][0]) and t[i - 1:i] != ['enum']:
            j = i + 2
            key = t[i + 1]
            if t[j:j + 1] == ['<']:
                d = 0
                while j < len(t):
                    d += (t[j] == '<') - (t[j] == '>')
                    j += 1
                    if not d:
                        break
                key += ' '.join(t[i + 2:j])
            n = t[j] if j < len(t) else ''
            if n in ('{', ':', 'final'):
                defined.add(key)
            elif n not in (',', '>', '=', '...'):
                named.add(key)
        if x == '[' and t[i + 1] == ']' and i and (WORD.match(t[i - 1][0]) or t[i - 1] == '>') and t[i + 2:i + 3] != ['{'] and t[i + 2:i + 3] != ['=']:
            arrays += 1
    return named - defined, arrays


class Reducer:
    """`test(text, quick)`: does the program still show the defect? A quick
    answer may be wrong; a full one is asked after every pass, and the pass is
    done again with full answers only when it is no."""

    def __init__(self, text, test, seconds):
        self.p = Program(text)
        self.test = test
        self.end = time.monotonic() + seconds
        self.tries = 0
        self.seen = set()
        self.quick = True
        self.lean = self.p.lean
        self.incomplete, self.by_value = incomplete(self.p.toks), by_value(self.p.toks)

    def late(self):
        return time.monotonic() > self.end

    def ok(self, toks, includes=None):
        text = self.p.text(toks, includes, self.lean and self.quick)
        if text in self.seen or self.late():
            return False
        self.seen.add(text)
        names, arrays = incomplete(toks)
        if not names <= self.incomplete[0] or arrays > self.incomplete[1] or by_value(toks) > self.by_value:
            return False
        self.tries += 1
        if not self.test(text, self.quick):
            return False
        self.p.toks = toks
        if includes is not None:
            self.p.includes = includes
        return True

    def run(self):
        if not self.test(self.p.text(), False):
            return None     # the rewritten program does not show it: keep the original
        if self.lean and not self.test(self.p.text(lean=True), True):
            self.lean = False
        passes = [self.drop_includes, self.drop_statements, self.unwrap, self.drop_list_items, self.drop_parameters, self.simplify]
        for last in (False, True):
            while not self.late():
                before = self.p.toks, self.p.includes
                for f in passes:
                    self.checked(f)
                if (self.p.toks, self.p.includes) == before:
                    break
            before = self.p.toks
            if not last:
                self.checked(self.windows)      # most of the tries for few tokens: only once
            if self.p.toks == before or self.late():
                break
        self.checked(lambda: self.simplify(last=True))
        return self.p.text()

    def checked(self, f):
        good = self.p.toks, self.p.includes
        f()
        if (self.p.toks, self.p.includes) == good or self.test(self.p.text(), False):
            return
        self.p.toks, self.p.includes = good
        self.quick = False
        self.seen = set()
        f()
        self.quick = True

    # -- statements: delta debugging on every statement list, outermost first
    def drop_statements(self):
        depth_done = 0
        while not self.late():
            t = self.p.toks
            partner = match_brackets(t)
            if not partner and any(x in OPEN for x in t):
                return
            blocks = [(0, len(t))] + sorted((i + 1, j) for i, j in partner.items() if t[i] == '{' and j > i)
            if depth_done >= len(blocks):
                return
            a, b = blocks[depth_done]
            self.ddmin(a, b, statements)
            depth_done += 1

    def ddmin(self, a, b, split):
        """Removes elements of the list t[a:b] while the test holds."""
        size = None
        k = 0
        while not self.late():
            t = self.p.toks
            partner = match_brackets(t)
            items = [s for s in split(t, a, b, partner) if s[1] > s[0]]
            if not items:
                return
            if size is None:
                size = max(1, len(items))
            size = min(size, len(items))
            if k >= len(items):
                if size == 1:
                    return
                size = max(1, size // 2)
                k = 0
                continue
            chunk = items[k:k + size]
            lo, hi = chunk[0][0], chunk[-1][1]
            if split is list_items:         # one comma goes with it
                if hi < b:
                    hi += 1
                elif lo > a:
                    lo -= 1
            if self.ok(t[:lo] + t[hi:]):
                b -= hi - lo
            else:
                k += size

    def drop_includes(self):
        for i in list(self.p.includes):
            self.ok(self.p.toks, [x for x in self.p.includes if x != i])

    # -- `namespace n { X }`, `{ X }`, `if (c) { X }`, `try { X } catch …` -> X
    def unwrap(self):
        i = 0
        while i < len(self.p.toks) and not self.late():
            t = self.p.toks
            partner = match_brackets(t)
            if t[i] == '{' and partner:
                j = partner[i]
                inner = t[i + 1:j]
                s = i
                while s > 0 and t[s - 1] not in (';', '{', '}') and i - s < 40:
                    s -= 1
                e = j + 1
                while e < len(t) and t[e] in ('else', 'catch') and '{' in t[e:]:
                    k = t.index('{', e)
                    e = partner[k] + 1
                if t[s:s + 1] == ['namespace'] and i - s == 2:
                    name = t[s + 1]
                    rest = t[:s] + inner + t[e:]
                    flat = [x for k, x in enumerate(rest) if not (
                        x == name and rest[k + 1:k + 2] == ['::'] or x == '::' and k and rest[k - 1] == name)]
                    if self.ok(flat) or self.ok(rest):
                        continue
                if self.ok(t[:s] + inner + t[e:]):
                    continue
                if e != j + 1 and self.ok(t[:j + 1] + t[e:]):
                    continue
            i += 1

    # -- elements of ( ) { } < > lists
    def drop_list_items(self):
        i = 0
        while i < len(self.p.toks) and not self.late():
            t = self.p.toks
            partner = match_brackets(t)
            x = t[i]
            if x in OPEN and partner and partner[i] > i + 1:
                items = list_items(t, i + 1, partner[i], partner)
                if len(items) > 1 or x == '{':
                    self.ddmin(i + 1, partner[i], list_items)
            elif x == '<' and i and partner is not None:
                j = close_angle(t, i, partner)
                if j and j > i + 1:
                    self.ddmin(i + 1, j, list_items)
            i += 1

    # -- the k-th parameter of a function or template with the k-th argument everywhere
    def drop_parameters(self):
        for br in ('(', '<'):
            names = []
            t = self.p.toks
            for i in range(1, len(t)):
                if t[i] == br and WORD.match(t[i - 1][0]) and t[i - 1] not in names and t[i - 1] != 'pf':
                    names.append(t[i - 1])
            for n in names:
                k = 0
                while k < 4 and not self.late():
                    t = self.p.toks
                    partner = match_brackets(t)
                    spans, most = [], 0
                    for i in range(1, len(t)):
                        heads = []
                        if t[i] == br and t[i - 1] == n:
                            heads.append(i)
                        if br == '<' and t[i] == n and t[i - 1] in ('struct', 'class', 'concept', 'using') or \
                                br == '<' and t[i] == n and i + 1 < len(t) and t[i + 1] == '(':
                            s = i     # the template header before it
                            while s > 0 and t[s] not in (';', '}', '{') and t[s] != 'template':
                                s -= 1
                            if t[s] == 'template' and s + 1 < len(t):
                                heads.append(s + 1)
                        for h in heads:
                            j = partner.get(h) if br == '(' else close_angle(t, h, partner)
                            if not j:
                                continue
                            items = [s for s in list_items(t, h + 1, j, partner) if s[1] > s[0]]
                            most = max(most, len(items))
                            if k < len(items):
                                lo, hi = items[k]
                                if hi < j:
                                    hi += 1
                                elif lo > h + 1:
                                    lo -= 1
                                spans.append((lo, hi))
                    if k >= most or not spans:
                        break
                    if len(spans) < 2 or not self.ok(cut(t, spans)):
                        k += 1

    # -- one place after another: something shorter or plainer
    def simplify(self, last=False):
        i = 0
        while i < len(self.p.toks) and not self.late():
            for new in self.rewrites(self.p.toks, i, last):
                if self.ok(new):
                    break
            else:
                i += 1

    def rewrites(self, t, i, last):
        partner = match_brackets(t)
        x = t[i]
        if x == '(' and partner.get(i):
            j = partner[i]
            if j > i + 1:
                if i and WORD.match(t[i - 1][0]) and t[i - 1] not in ('return', 'if', 'while', 'for', 'pf'):
                    yield t[:i - 1] + t[i:]               # f(x) -> (x)
                yield t[:i] + t[i + 1:j] + t[j + 1:]      # (x) -> x
        if x == '{' and partner.get(i):
            j = partner[i]
            if j > i + 1:
                yield t[:i + 1] + t[j:]                   # { ... } -> {}
            yield t[:i] + [';'] + t[j + 1:]
        if x == ':' and i:
            j = i                                         # a base clause, a list of initializers
            while j < len(t) and t[j] not in ('{', ';', ')'):
                j = partner[j] + 1 if t[j] in OPEN and partner else j + 1
            yield t[:i] + t[j:]
            if j < len(t) and t[j] == '{' and partner.get(j) and j + 1 < len(t):
                yield t[:i] + t[partner[j] + 1:]
        if x == '=':
            j = i
            while j < len(t) and t[j] not in (';', ',', ')', '}'):
                j = partner[j] + 1 if t[j] in OPEN and partner else j + 1
            yield t[:i] + t[j:]
        if x == '?':
            d, j = 0, i
            while j < len(t) and t[j] not in (';', ')', '}'):
                if t[j] == '?':
                    d += 1
                if t[j] == ':':
                    d -= 1
                    if d == 0:
                        break
                j = partner[j] + 1 if t[j] in OPEN and partner else j + 1
            s = i
            while s and t[s - 1] not in (';', '(', ',', '{', '=', 'return') and t[s - 1] not in OPEN:
                s = partner[s - 1] if t[s - 1] in CLOSE and partner else s - 1
            e = j
            while e < len(t) and t[e] not in (';', ')', '}', ','):
                e = partner[e] + 1 if t[e] in OPEN and partner else e + 1
            yield t[:s] + t[i + 1:j] + t[e:]
            yield t[:s] + t[j + 1:e] + t[e:]
        if x in ('noexcept', 'requires', 'decltype', 'explicit', 'alignas') and i + 1 < len(t) and t[i + 1] == '(' and partner:
            yield t[:i] + t[partner[i + 1] + 1:]
        if x == 'template' and i + 1 < len(t) and t[i + 1] == '<':
            j = close_angle(t, i + 1, partner)
            if j:
                yield t[:i] + t[j + 1:]
        if x == '<' and i and WORD.match(t[i - 1][0]):
            j = close_angle(t, i, partner)
            if j:
                yield t[:i] + t[j + 1:]
        if x in ('+', '-', '*', '/', '%', '&&', '||', '==', '!=', '<', '>', '<=', '>=', '|', '&', '^', '<<') and i:
            s, e = i, i + 1                               # a op b -> a, b
            while s and t[s - 1] not in (';', ',', '=', 'return', '?', ':') and t[s - 1] not in OPEN:
                s = partner[s - 1] if t[s - 1] in CLOSE and partner else s - 1
            while e < len(t) and t[e] not in (';', ',', '?', ':') and t[e] not in CLOSE:
                e = partner[e] + 1 if t[e] in OPEN and partner else e + 1
            yield t[:i] + t[e:]
            yield t[:s] + t[i + 1:]
        if last and re.match(r'\d', x) and x not in ('0', '1', '42'):
            yield t[:i] + ['1'] + t[i + 1:]
        if x in ('long', 'char', 'double', 'short', 'float', 'unsigned', 'bool', 'auto') or last and x == 'class':
            yield t[:i] + (['int'] if x != 'class' else ['struct']) + t[i + 1:]
        if x == 'class':
            yield t[:i] + ['struct'] + t[i + 1:]

    # -- any short run of tokens
    def windows(self):
        for size in (5, 3, 2, 1):
            i = 0
            while i + size <= len(self.p.toks) and not self.late():
                t = self.p.toks
                w = t[i:i + size]
                if balanced(w) and w != ['return'] and self.ok(t[:i] + t[i + size:]):
                    continue
                i += 1


def balanced(w):
    d = 0
    for x in w:
        if x in OPEN:
            d += 1
        elif x in CLOSE:
            d -= 1
            if d < 0:
                return False
    return d == 0


def reduce_text(text, test, seconds):
    """(reduced text, number of programs tried, did it come to its end). The
    text itself when the reducer cannot even write it in its own form."""
    r = Reducer(text, test, seconds)
    out = r.run()
    return (out or text), r.tries, bool(out) and not r.late()


# -- signatures -------------------------------------------------------------

FEATURES = [
    ('initializer_list', r'\binitializer_list\b'), ('deleted', r'= ?delete\b'), ('defaulted', r'= ?default\b'),
    ('explicit', r'\bexplicit\b'), ('conversion operator', r'\boperator (?!new|delete|\(|co_await|"")[\w:]+[\w<>&* ]*\('),
    ('call operator', r'\boperator ?\(\)'), ('operator', r'\boperator ?[-+*/%<>=!&|^~\[]'),
    ('operator new', r'\boperator (new|delete)\b'),
    ('specialisation', r'\btemplate ?<> ?|\bstruct \w+<'), ('concept', r'\bconcept\b'), ('requires', r'\brequires\b'),
    ('decltype', r'\bdecltype\b'), ('noexcept', r'\bnoexcept\b'), ('friend', r'\bfriend\b'), ('virtual', r'\bvirtual\b'),
    ('base', r'\b(?:struct|class) \w+(?:<[^{};]*>)? ?: '), ('enum class', r'\benum class\b'), ('enum', r'\benum (?!class)'),
    ('union', r'\bunion\b'), ('alias', r'\busing \w+ ?='), ('alias template', r'\btemplate ?<[^{};]*> ?using\b'),
    ('namespace', r'\bnamespace\b'), ('pack', r'\.\.\.'), ('template', r'\btemplate ?<\w'), ('lambda', r'\][^;{}]*\{|\[[&=]'),
    ('init capture', r'\[[^\]]*\w ?='), ('mutable', r'\bmutable\b'), ('coroutine', r'\bco_(await|yield|return)\b'),
    ('throw', r'\bthrow\b'), ('constexpr', r'\bconstexpr\b|\bconsteval\b'), ('static', r'\bstatic\b'), ('new', r'\bnew\b(?! ?=)'),
    ('ternary', r'\?'), ('destructor', r'~\w+ ?\('), ('array', r'\w ?\[[^\]&=]*\]'), ('rvalue reference', r'&& ?\w* ?[,)]'),
    ('reference', r'\w ?& ?\w* ?[,);=]'), ('pointer', r'\w ?\* ?\w* ?[,);=]'), ('trait', r'\b__is_\w+|\bis_\w+'),
    ('sizeof', r'\bsizeof\b'), ('static_cast', r'\bstatic_cast\b'), ('structured binding', r'auto ?&* ?\['), ('nullptr', r'\bnullptr\b'),
    ('bit-field', r'\bint \w+ ?: ?\d'), ('cast', r'\((?:int|long|char|double|short|unsigned|bool)\) ?[\w(]'),
    ('designator', r'[{,] ?\. ?\w+ ?='), ('loop', r'\b(for|while)\b'), ('switch', r'\bswitch\b'), ('goto', r'\bgoto\b'),
    ('ellipsis', r'\( ?\.\.\. ?\)|, ?\.\.\. ?\)'),
]
FEATURES = [(n, re.compile(r)) for n, r in FEATURES]


def features(text):
    body = body_of(text)
    return [n for n, r in FEATURES if r.search(body)]


def body_of(text):
    helpers = set(HELPERS)
    return '\n'.join(l for l in text.split('\n') if l and l not in helpers and not l.startswith(('#', '//')))


def shape(text):
    """The program with its names, numbers and types made alike."""
    names, out = {}, []
    keep = {'int', 'const', 'struct', 'template', 'typename', 'return', 'namespace', 'operator', 'void', 'auto', 'main',
            'enum', 'class', 'using', 'requires', 'concept', 'delete', 'default', 'explicit', 'friend', 'virtual', 'static',
            'constexpr', 'noexcept', 'decltype', 'sizeof', 'new', 'throw', 'try', 'catch', 'if', 'else', 'for', 'while',
            'co_await', 'co_yield', 'co_return', 'initializer_list', 'std', 'nullptr', 'mutable', 'union', 'switch', 'case'}
    alike = {'long': 'int', 'char': 'int', 'short': 'int', 'unsigned': 'int', 'double': 'int', 'float': 'int', 'bool': 'int'}
    for t in tokens(body_of(text)):
        if t[0].isdigit():
            t = '1'
        elif t[0] in '"\'':
            t = '""'
        elif WORD.match(t[0]) and t not in keep:
            t = alike.get(t) or names.setdefault(t, f'n{len(names)}')
        out.append(t)
    return ' '.join(out)
