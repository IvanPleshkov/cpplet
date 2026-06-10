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

## Recursive NTTP-arithmetic instantiation collapses (blocks std::tuple)

**Where:** canonical-name spelling / instantiation — audit #9,
`src/semantics/canonical_name.cpp:323` (`spell_impl` has no BinaryOp /
UnaryOp case, so a dependent arithmetic NTTP arg spells as the literal
text `<expr>` and all recursive instances collapse to one key).

**Minimal repro:**
```cpp
template<int I> struct Sum { static constexpr int v = I + Sum<I-1>::v; };
template<> struct Sum<0> { static constexpr int v = 0; };
int main() { return Sum<4>::v == 10 ? 0 : 1; }
// cpplet: cps-interp: expression kind not yet supported: Placeholder
```
A SINGLE-level arithmetic NTTP works (`template<int N> struct Wrap {
static constexpr int v = Box<N+1>::val; };` → `Wrap<4>::v == 5` passes);
only the RECURSIVE form (`Sum<I-1>` chaining down to a base spec) fails —
each level's `I-1` is a dependent expression that the canonicaliser
spells as `<expr>` rather than folding `4-1 → 3` after substitution, so
`Sum<3>` / `Sum<2>` / … alias to one instance.

**Impact (std):** `std::tuple` is fully `throw 0;`-stubbed and CANNOT be
implemented conformantly until this lifts — `get<I>(tuple)` and the
recursive tuple storage/index machinery rely on exactly this
`X<I-1>`-recurses-to-`X<0>` shape. Also blocks
`std::integer_sequence`-style helpers and any
hand-rolled recursive-index template. Confirmed the variadic pieces
themselves work (recursive variadic struct members, pack expansion in
mem-init lists, pack-into-base ctor all pass) — the ONLY missing piece
is recursive NTTP arithmetic.

**Likely fix:** in `canonical_name.cpp`'s `spell_impl`, after
substitution, fold a `BinaryOp` / `UnaryOp` whose operands are
`IntegerLit`s to the resulting literal before spelling (so `Sum<4-1>`
canonicalises as `Sum<3>`). High value — unblocks std::tuple.
