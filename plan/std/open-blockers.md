## Open compiler blockers (CB-141+)

Active tracker for tree-interp / resolver limitations the std-
implementation session is currently working around. Companion
files:
- [`compiler-blockers.md`](compiler-blockers.md) — archived
  CB-1..CB-111 log.
- [`open-blockers-cb112-cb140.md`](open-blockers-cb112-cb140.md) —
  archived CB-112..CB-140 log (all closed / resolved).

**Per project rules:** the std side does NOT route around these
with non-conformant hacks. Bodies stay `throw 0;` or correct-but-
blocked until the compiler session lifts the limitation. Repros
below all fail against the pinned
[`.work-std/cpplet`](../../.work-std/).

New IDs start at **CB-141**.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-141](#cb-141--variadic-template-recursion-doesnt-pick-when-first-arg-is-non-fundamental) | Variadic template recursion: when overloading `f(T1 first, ...)` + `template<T, Rest...> f(T1 first, T t, Rest... rest)`, the picker prefers the 0-arg overload even with extra args when `T1` is non-fundamental (`const char*`, `string_view`). Works fine when `T1 == int`. Forces fixed-arity overload set in `<format>` | medium |
| [CB-142](#cb-142--variadic-template-fn-calling-function-typed-param-via-args-doesnt-lower) | `template<class... Args> R f(R(*g)(Args...), Args... args) { return g(args...); }` — calling a function-pointer-typed parameter through `g(args...)` inside a variadic template body reports "call target unresolved". Same shape with virtual member fn `__call(args...)`. Blocks `std::function` / `std::move_only_function` operator() and any other type-erased variadic callable | high |
| [CB-143](#cb-143--partial-ordering-of-overlapping-template-ctors-picks-more-general-overload) | Class with overlapping template ctors `(It, size_type)` and `(It, End)` — picker chooses the more-general `(It, End)` form when called with `(ptr, size_t)`, instead of the more-specialized `(It, size_type)`. Result: `End-It` pointer-subtraction triggered with `End=size_t`. Blocks `std::span(It, size_type)` ctor. Requires-clause `requires(!is_integral_v<End>)` ignored | medium |
| [CB-144](#cb-144--free-fn-template-cant-deduce-class-template-pack-tupletypes) | Free function template `f(tuple<Types...>&)` — call target unresolved when invoked with `tuple<int, double, char>`. Variadic class template pack `Types...` doesn't deduce in the free-fn template arg list. Works with explicit `<A, B, C>` non-pack params. Blocks free-fn `get<I>(tuple<Types...>&)`, comparison ops on tuples, `apply`, `make_from_tuple` | high |
| [CB-145](#cb-145--no-stable-per-template-instantiation-tag) | Per-T type identity needs a unique address that compares equal across calls for the same T. `static char x; return &x;` inside a fn template returns *different* addresses on each call. `static char tag_holder<T>::marker;` (out-of-class definition) trips "qualified-name expression: unsupported decl kind". Function-pointer `&tag<T>::run` returns the same address for *different* T (all instantiations folded). Blocks type-checked `any_cast<T>(any&)`, type-erased dispatch without RTTI | medium |
| [CB-146](#cb-146--instantiating-hashbasic_string-trips-string-op-body) | Defining a non-stub `hash<basic_string<...>>::operator()(const string& s)` (body iterates `s.size()` / `s[i]`) trips the picker into `basic_string::operator=(const CharT*)` body at line 369 with `FieldAccess parent is not a struct value`. The hash body itself doesn't touch op=. Same body works fine for `hash<string_view>`. Stays `throw 0` for all `basic_string` specializations | medium |
| [CB-147](#cb-147--mixed-mul-div-add-sub-precedence-evaluates-incorrectly) | `x*2 + x/4 - x/10 + 5` evaluates to `((x*2)+(x/4)) - ((x/10)+5)` instead of left-to-right `(((x*2)+(x/4))-(x/10))+5`. Result with x=100: 210 instead of 220. Affects any inline expression that mixes `*`/`/` with trailing `+`/`-`. Workaround: parenthesize every term explicitly | medium |
| ~~[CB-148]~~ | ~~Virtual `const` method override not dispatched.~~ **Resolved 2026-05-27** in binary refresh — both pure-virtual and non-pure const overrides now dispatch correctly through `Base*`. Tested with templated `Impl<T>` subclass too. | — |
| [CB-149](#cb-149--templated-new-or-placement-new-of-templated-type-from-template-body-fails) | `new T(args...)`, `new SomeTemplate<T>(args...)` (with deduced T), and `::new (buf) SomeTemplate<T>(args...)` inside a templated function/ctor body trip "unsupported statement kind" or "call target unresolved". Same expressions with concrete T work. Blocks SBO-based `std::any` (need `::new (storage) __any_impl<T>(v)` inside templated `any(T v)` ctor), heap-based `std::function` Impl wrapper, `make_shared<T>(args...)` in some shapes | high |
| [CB-150](#cb-150--__is_convertible_to-doesnt-handle-arithmetic-conversions) | The `__is_convertible_to(From, To)` intrinsic returns `false` for built-in arithmetic conversions (`int→double`, `double→int`, etc.). Standard requires `is_convertible_v<int, double> == true`. Blocks any concept / SFINAE check that relies on numeric convertibility | medium |
| [CB-151](#cb-151--recursive-partial-spec-on-array-rank-isnt-selected) | `extent<T, N>` has primary `0` plus partial specs `extent<T[I], 0>=I` and `extent<T[I], N>=extent<T, N-1>`. The recursive case isn't picked: `extent_v<int[5][3], 1>` returns `0` instead of `3`. Single-dim works (`extent_v<int[5]> == 5`). Affects `rank`, `extent` for multi-dim arrays | low |
| [CB-152](#cb-152--decltypecall-expr-in-template-body-doesnt-lower) | `decltype(declval<F>()(declval<Args>()...))` inside a template-class body trips "call target unresolved". Blocks `invoke_result_t<F, Args...>` (the canonical implementation), and any trait that needs the call-expr type via SFINAE | high |
| [CB-153](#cb-153--empty-pack-fold-expression-doesnt-lower) | `(B::value && ...)` and `(B::value \|\| ...)` over an empty pack — even though `&&` / `\|\|` / `,` are the three operators that *do* support empty unary folds (yielding identity `true` / `false` / `void()`) — trip "unsupported expression kind". Workaround: explicit `template<>` specialization for the empty case. Affects `conjunction<>` / `disjunction<>` body | low |
| [CB-154](#cb-154--unary--in-template-arg-fold-doesnt-lower) | `bool_constant<!bool(B::value)>` as base — the `!` operator on a template-dependent boolean in a template-arg constant-fold trips "qualified-name unresolved". Workaround: use `B::value ? false : true`. Affects `negation`, any trait composing negation of another | low |
| [CB-155](#cb-155--per-t-constant-in-template-ctor-bakes-to-first-instantiation) | Inside a `template<class T> any(T v)` ctor, expressions like `sizeof(T)` / `sizeof(v)` / `size_v<T>` get cached to the *first* instantiation's T. Result: `any b(42); any c(3.14); c.type_size()` returns `4` (size of int from `b`'s instantiation), not `8`. Free fn templates with `sizeof(T)` work correctly. Blocks any per-T discriminator stored from a template ctor — defeats the "sizeof-as-discriminator" workaround for CB-145 in `std::any` | high |
| [CB-156](#cb-156--member-template-not-found-when-called-from-free-fn-template) | `template<class T> T any_cast(any& a) { return *(a.__cast_ptr<T>()); }` — the call `a.__cast_ptr<T>()` from inside a free fn template trips "method not found" even though `__cast_ptr` is a member template on `any`. Calling the same member template directly from non-template code works. Blocks the canonical `std::any_cast<T>(any&)` / `std::variant`-style free-fn templates that delegate to member templates | high |

---

## CB-141 — Variadic template recursion doesn't pick when first arg is non-fundamental

**Severity: MEDIUM.** Variadic-recursive function templates dispatch
correctly when the first non-pack parameter is a fundamental type
(e.g. `int`), but the picker prefers the 0-arg / no-pack overload
when the first parameter is `const char*`, `string_view`, or similar
non-fundamental type — even when extra args are supplied.

```cpp
template<class T, class... Rest>
int fmt(const char* f, T t, Rest... rest) {
    if constexpr (sizeof...(Rest) > 0) return 1 + fmt(f, rest...);
    else return 1;
}
inline int fmt(const char* f) { return 100; }
int main() {
    return fmt("ab", 10, 20, 30);   // ❌ returns 100, picker chose 0-arg
}
```

```cpp
// Works (returns 3) — same shape but `int` first arg:
template<class T, class... Rest>
int frec(int seed, T t, Rest... rest) { ... }
inline int frec(int seed) { return 100; }
int main() { return frec(0, 10, 20, 30); }   // ✅ returns 3
```

### Std-side surface

- **`std::format(fmt, args...)`** — `fmt` is `const char*`; variadic
  recursive impl can't be used. Workaround: hand-unrolled
  fixed-arity overloads (currently 0..8 args).
- Any other variadic API with a string-like first param would hit
  the same.

### Workaround

Fixed-arity overload set covering the expected arg-count range.

---

## CB-142 — Variadic template fn calling function-typed param via `args...` doesn't lower

**Severity: HIGH.** Inside a variadic template function body,
calling a function-pointer-typed parameter (or virtual member fn)
with `g(args...)` reports "call target unresolved". Same shape with
single non-variadic template arg works.

```cpp
template<class... Args>
int call_via_ptr(int (*f)(int), Args... args) {
    return f(args...);    // ❌ "call target unresolved"
}
int dbl(int x) { return x * 2; }
int main() {
    return call_via_ptr(dbl, 21);
}
```

```cpp
// Same issue with virtual through pointer:
template<class R, class... Args> struct VBase {
    virtual R call(Args... args) = 0;
};
// ... b->call(args...) — fails when Args is variadic.
```

### Std-side surface

- **`std::function::operator()(Args... args)`** — would dispatch to
  a virtual `__base::__call(args...)` on the type-erased impl.
  Blocked, stays `throw 0`.
- **`std::move_only_function`** — same shape, same blocker.
- Any type-erased variadic callable wrapper.

### Workaround

None standard-conformant. Distributions / fixed-arity wrappers can
work around for known arities, but `std::function<R(Args...)>`'s
spec requires the variadic shape.

---

## CB-143 — Partial ordering of overlapping template ctors picks more-general overload

**Severity: MEDIUM.** When a class has two overloaded member-template
ctors `(It, size_type)` and `(It, End)`, calling the ctor with
`(ptr, size_t-value)` picks the more-general `(It, End)` form rather
than the more-specialized `(It, size_type)`. The (It, End) body then
attempts `End - It` pointer subtraction with `End=size_t` and trips
"invalid pointer subtraction". Adding `requires(!is_integral_v<End>)`
to overload B is ignored — picker still selects it.

```cpp
template<class T, size_t Extent = size_t(-1)>
struct holder {
    T* data_;
    size_t size_;
    template<class It> holder(It first, size_t count)
        : data_(first), size_(count) {}                  // overload A
    template<class It, class End> holder(It first, End last)
        : data_(first), size_(last - first) {}           // overload B
};
int main() {
    int arr[5] = {1,2,3,4,5};
    holder<int> h(arr, size_t(5));   // ❌ picks B → "invalid pointer subtraction"
}
```

Standard partial ordering: A is more specialized than B (every
deducible (It, size_t) matches B but not every (It, End) matches A).
A should win.

### Std-side surface

- **`std::span(It first, size_type count)`** — the (It, count) ctor
  is the canonical way to build a span from `(ptr, n)`. Blocked.
- Any other class with parallel (It, count) / (It, end) ctor pairs.

### Workaround

None standard-conformant. Removing the (It, End) overload would
break `span(begin, end)` usage. Renaming would break the standard
API.

---

## CB-144 — Free fn template can't deduce class-template pack `tuple<Types...>`

**Severity: HIGH.** A free function template that takes a class-
template instance with a parameter pack (`f(tuple<Types...>&)`) fails
to dispatch when called with a concrete instantiation. The picker
reports "call target unresolved". Works with non-pack parameters
(`f(triple<A,B,C>&)`).

```cpp
template<class... Types> struct tuple { ... };
template<class... Types>
auto& get_head(tuple<Types...>& t) { return t.head; }
int main() {
    tuple<int, double, char> t;
    get_head(t);   // ❌ "call target unresolved"
}
```

```cpp
// Works (non-pack):
template<class A, class B, class C> struct triple { A a; };
template<class A, class B, class C>
A& get_a(triple<A, B, C>& t) { return t.a; }
int main() { triple<int,double,char> t; get_a(t); }   // ✅
```

### Std-side surface

- **`std::get<I>(tuple<Types...>&)`** — primary access for tuples.
- **`std::tuple_cat`**, **`apply`**, **`make_from_tuple`** — all need
  to deduce `Types...` from `tuple<Types...>`.
- **`operator==`, `operator<=>`** on tuples.
- Any free function that pattern-matches a variadic class template.

### Workaround

None standard-conformant. Forcing the user to spell template args
breaks the standard API. Static dispatch via class-template helpers
(`getter<I>::at(t)`) also blocked — same pattern fails.

---

## CB-145 — No stable per-template-instantiation tag

**Severity: MEDIUM.** Type-erased containers (`std::any`,
`std::function`, etc.) need a per-T unique identifier so dispatch
can check the runtime type without RTTI. None of the standard idioms
produce a stable address in cpplet:

```cpp
// Approach A: static local in fn template. Different address per call.
template<class T> const void* tag() {
    static char x = 0; return &x;
}
tag<int>() != tag<int>();   // ❌ ti != ti2

// Approach B: static member fn-ptr identity. Same address for all T.
template<class T> struct h { static void run() {} };
&h<int>::run == &h<double>::run;  // ❌ folded to same fn

// Approach C: out-of-class static var def. Doesn't parse in lvalue.
template<class T> struct h { static char marker; };
template<class T> char h<T>::marker = 0;
char* p = &h<int>::marker;   // ❌ "qualified-name expression: unsupported decl kind"

// Approach D: take address of fn template. Doesn't parse.
template<class T> void tag_fn() {}
auto p = &tag_fn<int>;        // ❌ "unsupported template-id expr"
```

### Std-side surface

- **`std::any` + `any_cast<T>(any&)`** — `any_cast` must throw
  `bad_any_cast` on type mismatch. Without a per-T tag, can only
  return-unchecked, which silently corrupts on mismatch — worse than
  `throw 0` (no false positives). Kept as `throw 0`.
- **`std::function`** — type-erased payload + dispatch needs per-T
  tag (compounded by CB-142 for variadic call).
- **`std::shared_ptr<void>`** with type-checked recovery (custom
  deleter chained through type info).
- Any type-erased dispatch where the user might extract the value
  with a typed accessor.

### Workaround

Implementations can store the value, but type-checked `any_cast`
stays blocked. `std::any` retains the engaged-flag stub for
`has_value()` / `reset()` / `swap()`.

---

## CB-146 — Instantiating `hash<basic_string<...>>` trips string op= body

**Severity: MEDIUM.** Defining a non-stub specialization of
`hash<basic_string<...>>` whose body iterates the string contents
(reading `s.size()` and `s[i]`) trips the picker into a *different*
member function — `basic_string::operator=(const CharT*)` at line
369 (`_data[i] = s[i]`) — with "FieldAccess parent is not a struct
value". The hash body never touches assignment; the picker eagerly
navigates the class.

```cpp
template<> struct hash<string> {
    size_t operator()(const string& s) const noexcept {
        size_t h = 14695981039346656037ull;
        for (size_t i = 0; i < s.size(); ++i) {
            h ^= static_cast<size_t>(static_cast<unsigned char>(s[i]));
            h *= 1099511628211ull;
        }
        return h;
    }
};
```

Same body for `hash<string_view>` works fine — only `basic_string`
trips it. The picker may be misresolving `s[i]` to `op=` instead of
`op[]`, or eagerly instantiating `op=` while scanning the class.

### Std-side surface

- **`std::hash<std::string>`** and the four other `basic_string`
  specializations (`u8`, `u16`, `u32`, `w`) — all stay `throw 0`.
  This blocks `unordered_map<string, V>` / `unordered_set<string>`
  in practice.

### Workaround

None standard-conformant. Kept stubbed.

---

## CB-147 — Mixed `*` `/` `+` `-` precedence evaluates incorrectly

**Severity: MEDIUM.** An expression that mixes multiplicative
(`*`, `/`) and additive (`+`, `-`) operators with three or more
terms evaluates with non-standard associativity:

```cpp
int x = 100;
int r = x * 2 + x / 4 - x / 10 + 5;
// expected: ((((x*2) + (x/4)) - (x/10)) + 5) = 220
// cpplet:    ((x*2) + (x/4)) - ((x/10) + 5)  = 210
```

The trailing `+ 5` is grouped into the right operand of the
preceding `-`. Standard C++ requires strict left-to-right
associativity for both binary `+` and binary `-`. The bug surfaces
whenever a `-` is followed later in the same expression by a `+`.

Shorter (no division) and shorter-division forms evaluate
correctly:

```cpp
int a = 10 + 20 - 5 + 3;        // ✅ 28
int b = x / 10 - x / 25 + 5;    // ✅ 11
int c = x * 2 + x / 4 - x / 10 + 5;  // ❌ 210
```

### Std-side surface

- **Howard Hinnant's days-from-civil** (`year_month_day → sys_days`)
  needs `era * 146097 + (int)doe - 719468` and similar inline
  arithmetic. Affected. Workaround: parenthesize every term
  individually.
- Any algorithm-heavy body with mixed-op arithmetic.

### Workaround

Parenthesize every term: `(x*2) + (x/4) - (x/10) + 5` evaluates
correctly. Worth doing inline rather than waiting for the compiler
fix — the user-visible failure mode is silent wrong answers, not
crashes.

---

## CB-148 — Virtual `const` method override not dispatched ✅ RESOLVED 2026-05-27

**Status: RESOLVED** in 13:42 binary refresh. Both pure-virtual and
non-pure const overrides now dispatch correctly through `Base*`,
including with templated `Impl<T>` subclass. Original repro now
returns 2 (derived) instead of 1 (base). The `std::function` /
`std::any` stubs that listed this as a dependency remain blocked
on the orthogonal templated-`new`/placement-`new` lifetime issue
(see notes below).

**Original (pre-fix) repro:** Marking both the base and override as `const`
causes virtual dispatch to fall through to the base body. Removing
`const` from both makes dispatch work normally.

```cpp
struct Base { virtual int f() const { return 1; } virtual ~Base() {} };
struct A : Base { int f() const override { return 2; } };
int main() {
    A a;
    Base* p = &a;
    return p->f();   // ❌ returns 1 (Base) instead of 2 (A)
}
```

```cpp
// Works (returns 2):
struct Base { virtual int f() { return 1; } virtual ~Base() {} };
struct A : Base { int f() override { return 2; } };
int main() { A a; Base* p = &a; return p->f(); }   // ✅ returns 2
```

### Std-side surface

- **`std::function::operator()(Args...) const`** — type-erased call
  dispatcher is `const`. Even sidestepping CB-142 (variadic args),
  the const-override-not-dispatched bug would silently call the
  abstract base, producing wrong results.
- **`std::any::type() const noexcept`** — would need to return
  per-T `type_info`; same dispatch shape.
- **`shared_ptr` deleter wrapping** — the deleter is invoked via
  const wrapper. Currently uses non-virtual path so unaffected.
- Any user-defined polymorphic helper with const dispatch.

### Workaround

Drop `const` from the dispatch member. This is a documented
departure from spec but lets the wrapper actually work. For
`std::function` we'd lose `const` on `operator()`, which is
non-conformant — kept stubbed for now.

---

## CB-149 — Templated `new` or placement-`new` of templated type from template body fails

**Severity: HIGH.** Three related shapes all fail with "unsupported
statement kind" or "call target unresolved" when invoked inside a
template body where the type is template-parameter-dependent:

```cpp
// 1) Plain `new T(args)`:
template<class T> T* alloc(T v) { return new T(v); }     // ❌

// 2) `new SomeTemplate<T>(args)` with deduced T:
template<class T> Box<T>* make_box(T v) { return new Box<T>(v); }   // ❌

// 3) Placement-new with deduced T:
template<class T> void put(char* buf, T v) {
    ::new (buf) Impl<T>(v);                              // ❌
}
```

All three forms work when `T` is a concrete type (not template
param). All three are needed for the canonical type-erasure
implementations of `std::any` / `std::function` / `std::move_only_function`.

### Std-side surface

- **`std::any(T value)`** — heap impl `new __any_impl<T>(v)` blocked;
  SBO impl `::new (buf) __any_impl<T>(v)` also blocked.
- **`std::function(F f)`** — same; even after CB-148 fixed virtual-
  const dispatch, the type-erased Impl can't be constructed.
- **`std::move_only_function`**, **`std::shared_ptr<T>(new T(args))`**
  in some template contexts.

### Workaround

For `make_shared` we can use a non-templated `__sp_block<T>` ctor
that takes the value by reference and copies. For `std::any` / 
`std::function` there's no standard-conformant workaround — they
inherently require templated ctors that build per-type wrappers.

Lifetime/storage already works for **concrete** types and for
plain placement-new outside template bodies:

```cpp
char buf[64];
::new (buf) Impl<int>(42);                  // ✅ works
template<class T> struct H { char b[32]; H(T v) { ::new (b) T(v); } };  // ✅ T-aware ctor (the T itself, not Impl<T>)
H<int> h(42);                                // ✅ works
```

The bug is specifically about constructing a *derived/templated*
type whose template arg is a function-template parameter.

---

## CB-150 — `__is_convertible_to` doesn't handle arithmetic conversions

**Severity: MEDIUM.** The compiler intrinsic `__is_convertible_to(From, To)`
returns `false` for standard built-in arithmetic conversions:

```cpp
static_assert(std::is_convertible_v<int, int>);     // ✅ true
static_assert(std::is_convertible_v<int, double>);  // ❌ false (should be true)
static_assert(std::is_convertible_v<double, int>);  // ❌ false (should be true)
static_assert(std::is_convertible_v<B*, A*>);       // ✅ true (derived→base ptr)
```

### Std-side surface

- **`std::is_convertible_v`** for arithmetic pairs — used heavily in
  concept definitions, ranges algorithms, and SFINAE chains.
- **`std::convertible_to`** concept in `<concepts>` — same intrinsic.
- Allocator / iterator concept checks.

### Workaround

None standard-conformant — std-side can't override the intrinsic.

---

## CB-151 — Recursive partial spec on array rank isn't selected

**Severity: LOW.** Multi-dimensional `extent<T, N>` and `rank` rely on
partial-spec recursion: `extent<T[I], N> : extent<T, N-1>`. The picker
doesn't recurse:

```cpp
static_assert(std::extent_v<int[5]> == 5);          // ✅ works
static_assert(std::extent_v<int[5][3], 0> == 5);    // ✅ works
static_assert(std::extent_v<int[5][3], 1> == 3);    // ❌ returns 0
static_assert(std::rank_v<int[5][3]> == 2);         // ❌ returns 1
```

### Std-side surface

- **`std::extent`**, **`std::rank`** for multi-dim arrays.
- Probably none of the std uses multi-dim arrays meaningfully so
  practical impact is low.

### Workaround

None standard-conformant. Could specialize for fixed depths (2/3/4)
but it's not worth the boilerplate.

---

## CB-152 — `decltype(call-expr)` in template body doesn't lower

**Severity: HIGH.** Computing the result type of a function call via
`decltype` from inside a template body trips "call target unresolved":

```cpp
template<class Fn, class... Args>
struct invoke_result {
    using type = decltype(declval<Fn>()(declval<Args>()...));  // ❌
};
```

The same expression at concrete-T scope works.

### Std-side surface

- **`std::invoke_result_t<F, Args...>`** — currently empty body; the
  canonical impl above doesn't compile.
- **`std::is_invocable`** via SFINAE — also blocked (same `decltype`
  on a call expression).
- **`std::common_type<T, U>`** — uses `decltype(true ? declval... : declval...)`
  which falls into the same family. Worked around with explicit
  arithmetic-promotion specializations (see CB-150 surface).
- Any trait that infers a result type from a callable.

### Workaround

For `invoke_result`, none standard-conformant — the answer literally
*is* the call-expr decltype. For `common_type`, use explicit arithmetic
specializations.

---

## CB-153 — Empty-pack fold expression doesn't lower

**Severity: LOW.** Per [expr.prim.fold]/3, only `&&` (identity `true`),
`||` (identity `false`), and `,` (identity `void()`) may fold over
an empty pack. cpplet rejects all of them:

```cpp
template<class... B> struct conjunction : bool_constant<(B::value && ...)> {};
// ❌ "unsupported expression kind" when instantiated with conjunction<>
```

### Std-side surface

- **`std::conjunction<>`**, **`std::disjunction<>`** — empty-arity
  identity values.

### Workaround

Explicit `template<>` specialization for the empty case:

```cpp
template<class... B> struct conjunction : bool_constant<(... && B::value)> {};
template<> struct conjunction<> : true_type {};  // identity for &&
```

---

## CB-154 — Unary `!` in template-arg fold doesn't lower

**Severity: LOW.** Using the `!` operator on a template-dependent
boolean in a template-argument constant-fold trips "qualified-name
unresolved":

```cpp
template<class B> struct negation : bool_constant<!bool(B::value)> {};
// ❌ "qualified-name: unresolved"
```

The `bool(...)` cast and `B::value` access both work in isolation;
combining with prefix-`!` breaks the fold.

### Std-side surface

- **`std::negation`** — the canonical body above.
- Any trait that negates another trait's value at template-arg time.

### Workaround

Use ternary: `bool_constant<B::value ? false : true>` folds cleanly
and produces the same result.

---

## CB-155 — Per-T constant in template ctor bakes to first instantiation

**Severity: HIGH.** Inside a template member ctor, expressions whose
value depends on the template parameter T are cached at the FIRST
instantiation. Subsequent instantiations reuse the cached value:

```cpp
class any {
    std::size_t type_size_;
public:
    template<class T>
    any(T v) : type_size_(sizeof(T)) {}
    std::size_t size() const { return type_size_; }
};

int main() {
    any b(42);        // type_size_ = sizeof(int) = 4 ✓
    any c(3.14);      // type_size_ = 4 (!), should be sizeof(double) = 8
    return (int)c.size();
}
```

Same expression in a *free* function template (`size_of(v) → sizeof(T)`)
works correctly. The bug is specific to template member ctors. Tested
with: `sizeof(T)`, `sizeof(v)`, variable template `size_v<T>` — all
exhibit the same caching.

### Std-side surface

- **`std::any`** type discriminator — even the imperfect "sizeof as
  discriminator" workaround for CB-145 is blocked here.
- **`std::variant`** discriminant index storage in template ctors.
- Any type-erased container that needs to record per-T metadata
  from a template member ctor.
- **`std::tuple`** element-type sizes stored in template ctors.

### Workaround

None standard-conformant. Could store the discriminator via a
non-template helper called from the ctor, but the helper itself
faces the same issue when it returns `sizeof(T)`. The value (not
the discriminator) DOES vary per-instantiation correctly — only
scalar bookkeeping derived from T is cached.

---

## CB-156 — Member template not found when called from free fn template

**Severity: HIGH.** A free function template that calls a member
template on its parameter trips "method not found":

```cpp
class any {
public:
    template<class T> T* cast_ptr() { return reinterpret_cast<T*>(...); }
};

template<class T>
T any_cast(any& a) {
    return *(a.cast_ptr<T>());   // ❌ "method not found"
}
```

The same member template called directly from non-template code (e.g.
`b.cast_ptr<int>()`) works fine.

### Std-side surface

- **`std::any_cast<T>(any&)`** — the canonical free-fn shape that
  delegates to a member template. Blocked.
- **`std::get<T>(variant&)`** — same shape.
- Any non-member visitor / accessor that goes through a member
  template.

### Workaround

Provide the accessor as a member function only:

```cpp
any b(42);
int x = b.cast<int>();   // ✅ member-template call works
```

Non-conformant — std users expect `any_cast<T>(b)` to work. For
cpplet V1 we can ship `b.cast<T>()` as a documented departure, or
keep `any_cast` as `throw 0` until CB-156 lifts.
