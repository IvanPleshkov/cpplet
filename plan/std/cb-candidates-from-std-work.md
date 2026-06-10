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

## Recursive NTTP-arithmetic + template-id disambiguation — RESOLVED

The whole `X<I-1>`-recurses-to-`X<0>` machinery (compile-time sums,
`std::tuple`'s `get<I>`, `integer_sequence` helpers) now works. Three
layers were fixed:

**Instantiation (value recursion).** A dependent arithmetic NTTP arg is
folded post-substitution in
[`substitute.cpp`](../../src/semantics/substitute.cpp) (so
`scan_for_requests` materialises `X<3>`, `X<2>`, …) and in
[`canonical_name.cpp`](../../src/semantics/canonical_name.cpp)'s
`spell_impl` (distinct keys, not `<expr>`). Test:
`tests/unit/tree_interp/recursive_nttp_arithmetic.in`.

**Parser (template-id with an arithmetic arg folds LATE).** Fixed in
`binary-op`, `func-call`, `qualified-name`:
- `a OP X<I-1>::m` no longer mis-reads `<` as less-than (binary-op defers
  on the `>::` template-id signal, and on a folded head directly before
  `::`).
- `X<I-1>::f(args)` no longer strands the `::` (func-call defers after
  `::`; qualified-name folds an already-formed `head :: CallExpr(f,args)`
  into `CallExpr(QualifiedName(head,f),args)` as an order-independent
  backstop).
Test: `tests/unit/tree_interp/template_id_arith_arg_disambig.in`.

**Net:** a minimal hand-rolled variadic tuple with a recursive
`get<I>` (`tuple_get<I-1, T...>::get(t.tail)`) compiles and runs
correctly. `std::tuple` is therefore now IMPLEMENTABLE compiler-side —
the remaining work is a std-side task: `std/tuple` is still fully
`throw 0;`-stubbed and needs a real implementation written (recursive
storage + `get` / `tuple_size` / `tuple_element` / ctors / `make_tuple`
/ `tie`). No compiler blocker remains for it.

---

## std::tuple — core implemented; remaining pieces blocked by variadic gaps

`std::tuple` now has a working core (recursive storage + struct-method
`get<I>`): construction, `get<I>` read/write/const, structured bindings,
`make_tuple`, copy. One compiler fix landed on the way — `const T&...`
parameter-pack deduction/expansion (see commit). The remaining members
stay `throw 0;` (each noted in the header), blocked by distinct variadic
gaps — minimal repros:

1. **`const T&...`-free reference element storage / recursive member-init
   ctor** — blocks `tie`, `forward_as_tuple`. `stg<H,T...>(H h, T... t) :
   head(h), tail(t...)` substitutes correctly (`tail(t_0)`) but
   Placeholders in member-init LOWERING; and `H head_{}` can't hold a
   reference.
2. **`get<I>(t)` with a DEPENDENT index** — blocks `operator==` / `<=>`,
   `apply`. `template<unsigned I> int pick(const tuple<int,int,int>& t){
   return std::get<I>(t); }` → Placeholder; only a literal `I` resolves.
3. **Recursive `is_same` NTTP through a ternary branch** — blocks
   `get<T>`. `static constexpr size_t value = is_same_v<U,H> ? I :
   next<I+1>::value;` → Placeholder (single-level works; the recursive
   ternary branch doesn't instantiate).
4. **Dependent-typedef pack expansion** — blocks the textbook
   `make_tuple` (used a by-value workaround). `tuple<typename
   decay<A>::type...>` / any `Trait<A>::type...` → Placeholder.
5. **Fold expressions `(... op pack)`** — `((s += xs), ...)` → Placeholder
   (even by-value). Needed broadly across std.
6. **`tuple_element<I, tuple<...>>::type` / `tuple_size<tuple<...>>::value`
   reads** — Placeholder (pre-existing; structured bindings work without
   them via cpplet's built-in path). `tuple_size` of `array` works
   (concrete N) but of `tuple` (`sizeof...`) does not.
