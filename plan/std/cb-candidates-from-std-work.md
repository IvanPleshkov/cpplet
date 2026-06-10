# CB candidates surfaced by std-conformance work

Compiler blockers found while improving `std/` conformance, to be
migrated into `plan/std/open-blockers.md` with real CB IDs (kept here
to avoid editing that file in parallel with the CB-215 session).

---

## Comparison operators with a `type_identity_t<T>` parameter aren't dispatched

**Where:** observed via `std/string_view` `operator==` / `operator<=>`.

**Symptom:** a user-defined comparison operator whose SECOND parameter
is `type_identity_t<T>` (the standard's non-deduced-context formulation
for heterogeneous comparison, [string.view.comparison] /
[over.match.oper]) cannot be dispatched. With it, even the same-type
call hits a Placeholder:

```cpp
#include <compare>
#include <type_traits>
struct W { int v; };
constexpr std::strong_ordering operator<=>(W a, std::type_identity_t<W> b) { return a.v <=> b.v; }
int main() { W a{1}, b{2}; return (a <=> b) < 0 ? 0 : 1; }
// cpplet: cps-interp: FieldAccess parent is not a struct value   (templated form: "expression kind not yet supported: Placeholder")
```

Same for `operator==`. As a result the conformant
`operator==(basic_string_view, type_identity_t<basic_string_view>)` /
`operator<=>(…, type_identity_t<…>)` break the same-type forms
(`sv == sv`, `sv <=> sv` → Placeholder) while only the mixed form
(`sv == "literal"`) would resolve — so the overload set is unusable.

**Consequence / std status:** `std/string_view`'s comparison operators
keep BOTH parameters deduced (the pre-existing form) so `sv == sv` /
`sv <=> sv` work. The conformant heterogeneous comparisons
(`sv == "literal"`, `sv <=> std::string`, reversed orders) do NOT
resolve. Per project rule this is a compiler blocker — NOT worked
around in std with bespoke `const CharT*` overloads. Note in the header
points here.

**Likely root:** overload resolution / the spaceship-lowering path
doesn't treat a `type_identity_t<T>` (i.e. `typename
type_identity<T>::type`) parameter as a non-deduced context that still
participates as a normal value parameter at call time — the operand's
`FieldAccess`/struct dispatch is lost. `type_identity_t` DOES work as a
non-deduced context for ordinary function templates
(`eq<long>(5, 5)` deduces from arg 1 and converts arg 2), so the gap is
specific to the operator (`<=>` / `==`) dispatch path.

---

## Ternary operator with class-typed branches — RESOLVED (parser fix)

`cond ? Class{…} : Class{…}` (e.g. `std::minmax(a, b)`'s
`b < a ? pair{b,a} : pair{a,b}`) failed. The root was NOT IR lowering as
first suspected — it was the parser: `brace-construct-expr` excluded `:`
as an expression-introducer (because it also starts enum-bases / labels
/ access-specifiers), so the ternary ELSE branch `Class{…}` after `:`
never folded — the type became a bare `NameRef` and `{…}` stranded as a
`Block`. Fixed in
[`src/parser/rules/brace_construct_expr.cpp`](../../src/parser/rules/brace_construct_expr.cpp)
by accepting `:` when a matching `?` sits to the left at this level
(ternary context). Regression test
`tests/unit/tree_interp/ternary_class_branches.in`; `std::minmax(a,b)`
now works.

---

## Recursive NTTP-arithmetic instantiation — PARTLY RESOLVED + 2 parser blockers

**Value recursion: RESOLVED.** `X<I-1>` recursing to a base spec (the
audit-#9 shape) no longer collapses. A dependent arithmetic NTTP arg is
now folded post-substitution: in
[`substitute.cpp`](../../src/semantics/substitute.cpp) (so
`scan_for_requests` materialises `X<3>`, `X<2>`, …) and in
[`canonical_name.cpp`](../../src/semantics/canonical_name.cpp)'s
`spell_impl` (so the keys are distinct, not `<expr>`). `Sum<I-1>::v`,
`Pow2<N-1>::v`, etc. work; instances `X<3>/X<2>/X<1>/X<0>` are created.
Test: `tests/unit/tree_interp/recursive_nttp_arithmetic.in`.

**Still blocking `std::tuple` — two PARSER disambiguation bugs with an
arithmetic template-id argument** (the audit's template-id-vs-comparison
cluster):

1. **`a OP X<I-1>::m` mis-parses `<` as less-than.** A binary operator
   before the template name lets `a + X` fold first (`+` binds tighter
   than `<`), so `X` is consumed and `<I-1>` becomes a comparison:
   ```cpp
   template<int I> struct Sum { static constexpr int v = I + Sum<I-1>::v; };  // mis-parses
   template<int I> struct Sum { static constexpr int v = Sum<I-1>::v + I; };  // OK (leading)
   template<int I> struct Sum { static constexpr int v = I + Sum<(I-1)>::v; };// OK (parens)
   ```
   `--dump-instantiations` shows the body as `(I + Sum<…>) < (I-1) > ::v`.
   The `>` is immediately followed by `::` — an unambiguous template-id
   signal binary-op could use to defer.

2. **`X<I-1>::f()` strands the `::` (static member-function call on a
   DEPENDENT arithmetic template-id).** `X<I-1>::f()` parses as
   `TemplateId(X<I-1>) :: CallExpr(f, …)` with a stray `::` — the
   func-call `f()` folds before qualified-name combines `X<I-1>::f`, so
   the callee resolves to the PRIMARY's `f` (dependent → Placeholder),
   not the instance's. `X<2>::f()` with a CONCRETE arg parses fine; only
   the dependent `X<I-1>` form fails. This is exactly what
   `std::tuple`'s `get<I>` body (`getter<I-1, T...>::get(t.tail)`) needs
   — its instances now materialise correctly (the value fix above), but
   the recursive static-member CALL never dispatches.

Both are in the parser's `binary-op` / `template-id-typed` /
`qualified-name` / `func-call` ordering. `std::tuple` stays blocked
until they're fixed.
