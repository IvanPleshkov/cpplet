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
