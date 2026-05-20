# `<utility>`

**Status:** 🚧 partial — several previously-stub bodies have been
filled with standard-compliant code that cannot be exercised yet due
to compiler limitations. See
[compiler-blockers.md](compiler-blockers.md) for the unified blocker
list.

## Done (correct, blocked from runtime testing)

The following stubs were replaced with standard-compliant bodies, but
each runtime test trips a compiler blocker so they sit unverified:

- `get<I>(const pair<T1, T2>&&)` — const-rvalue overload, `if constexpr (I == 0)` branch
- `get<T>(pair<U, V>&)` — by-type with `static_assert(is_same_v<T,U> != is_same_v<T,V>)`
- `get<T>(const pair<U, V>&)` — same shape, const
- `get<T>(pair<U, V>&&)` — rvalue variant
- `get<T>(const pair<U, V>&&)` — const-rvalue variant

All five depend on calling sites of the form `std::get<X>(p)`. That
syntax — free function template with explicit template argument —
trips [CB-7](compiler-blockers.md#cb-7--free-function-template-called-with-an-explicit-template-argument).
The bodies will start working once CB-7 is fixed; no std-side change
needed.

## Still stub

| Function | Blocker |
|----------|---------|
| `forward_like<bool C, T, U>(U&&)` | [CB-7](compiler-blockers.md#cb-7--free-function-template-called-with-an-explicit-template-argument) for any meaningful call site; body also requires several reference / cv manipulations |
| `in_range<R, T>(T t)` | [CB-4](compiler-blockers.md#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) — body needs `numeric_limits<R>::min()` / `::max()` which doesn't resolve through template parameter |
| pair `operator<=>` | Tree-interp's `<=>` operator is not lowered on built-in types: `int a, b; a <=> b;` itself errors with "binary-op operator not yet lowered" |

## Observations from this session

- `std::make_pair(a, b)` — uses perfect forwarding under the hood;
  returns a `pair` whose `first` is `0` instead of the passed-in
  value. Isolated to
  [CB-8](compiler-blockers.md#cb-8--forwarding-via-static_castt-loses-the-argument-value).
  Direct construction `std::pair<int, double>(7, 2.5)` works
  correctly.
- CTAD `std::pair{7, 99}` triggers
  [CB-7](compiler-blockers.md#cb-7--free-function-template-called-with-an-explicit-template-argument)-flavour
  resolution failure (deduction-guide call doesn't dispatch).

## Plan once unblocked

1. **CB-7** lifts → write `tests/std/utility/` covering:
   - `get<I>(pair)` index forms across all four value-category overloads
   - `get<T>(pair)` by-type forms across all four value-category overloads
   - `static_assert` failure modes (ambiguous T type)
   - `make_pair` with mixed reference / cv types (depends on CB-8)
2. **`<=>` lowering in tree-interp** lifts → implement
   `pair operator<=>` per [pairs.spec]/12 (returns
   `common_comparison_category_t<...>`), add tests for ordering across
   first / second tiebreak.
3. **CB-4** lifts → implement `in_range<R, T>(t)` per cppreference
   (signed/unsigned dance with `cmp_*`).
4. `forward_like` — implement after CB-7 / CB-8 are clear; the body
   per [P2445](https://wg21.link/P2445) is mechanical once forwarding
   semantics work.
