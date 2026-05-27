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
