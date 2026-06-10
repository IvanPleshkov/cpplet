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

## Ternary operator with class-typed branches is not lowered

**Where:** IR lowering — `lower_var_decl`'s class-init path (and the
value/argument positions); surfaced via `std::minmax(a, b)`
(`b < a ? pair{b,a} : pair{a,b}`) and any `cond ? Class{…} : Class{…}`.

**Minimal repro:**
```cpp
struct P { int a, b; };
int main() { bool c = true; P p = c ? P{1,2} : P{3,4}; return p.a; }
// cpplet: cps-interp: statement kind not yet supported: Placeholder
```
`--dump-tree-ir` shows the `P p = <ternary>` initialiser lowered to a
run of `Placeholder "unsupported statement kind"` rather than a Ternary
— the class-init path doesn't route a ternary initialiser. A ternary of
`int` lowers fine; an `if/else` assigning a struct works; only the
ternary-with-class-typed-branches fails. `f(c ? P{5,6} : P{7,8})`
(argument position) fails the same way.

**Impact:** blocks `std::minmax(a,b)`, and is a very common shape in
both std (`cond ? T{…} : T{…}`) and user code. High value.

**Likely fix:** in `lower_var_decl` (and the class-rvalue path), when the
initialiser is a `TernaryExpr` whose arms are class prvalues, lower it
through the normal TernaryExpr path (which builds an `IrKind::Ternary`)
and construct the variable from the resulting class rvalue — plus
ensure the cps-interp `Ternary` evaluator handles struct-valued arms.
