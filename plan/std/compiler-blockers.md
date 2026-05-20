# Compiler blockers discovered while implementing `std/`

This file is the canonical list of tree-interp / resolver limitations that
the parallel std-implementation session has hit while trying to write
**standard-compliant** bodies in `std/*` headers. Each entry has a
**minimal repro** that fails on the pinned binary
([`.work-std/cpplet`](../../.work-std/)) plus a list of std surface it
blocks.

Per the collaboration rules, the std side does NOT route around these
with workarounds — they're left as `throw 0;` or correct-but-blocked
code until the upstream compiler session lifts the limitation.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-1](#cb-1--value-initialisation-of-a-primitive-via-a-using-alias) | ✅ ~~`T()` value-init for primitive through `using char_type = char;`~~ — landed | high |
| [CB-2](#cb-2--c-style-cast-around-a-member-call-on-a-class-template-instance) | `(int)obj.method()` cast around member call | medium |
| [CB-3](#cb-3--static-method-on-explicit-class-template-specialisation-via-include) | `S<T>::method()` when `S<T>` is an explicit spec reached through `#include` | high |
| [CB-4](#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) | `numeric_limits<T>::digits` from inside a template fn returns the primary's `0`, not the specialisation's value | high |
| [CB-5](#cb-5--sizeoft-for-a-template-parameter-inside-a-function-body-is-unresolved) | `sizeof(T)` inside a template fn body → "type unresolved" | high |
| [CB-6](#cb-6--t-1--1-loop-on-unsigned-template-parameter-hangs) | ✅ ~~`T(-1) >> 1` loop with unsigned template parameter hangs (sign-extension on the right shift?)~~ — landed | high |
| [CB-7](#cb-7--free-function-template-called-with-an-explicit-template-argument) | ✅ ~~`f<T>(args)` — explicit template arg in a function call — never dispatches~~ — landed | **critical** |
| [CB-8](#cb-8--forwarding-via-static_castt-loses-the-argument-value) | ✅ ~~`static_cast<T&&>(x)` in a forwarding template loses the actual value (returns 0)~~ — landed | **critical** |
| [CB-9](#cb-9--static_castt-on-an-lvalue-doesnt-pick-the-t-overload) | ✅ ~~`f(static_cast<X&&>(lvalue))` picks the `X&` overload instead of `X&&` — rvalue category not propagated to overload resolution~~ — landed | high |
| [CB-10](#cb-10--template-function-returning-t-doesnt-carry-xvalue-category-at-the-call-site) | ✅ ~~`f(my_move(x))` where `my_move` is a template returning `T&&` picks the `f(int&)` overload — concrete-return-type version picks `f(int&&)` correctly~~ — landed (`std::move` path; `std::forward` still gated on alias-template-in-param-type) | **critical** |
| [CB-11](#cb-11--trait-wrapped-rvalue-ref-return-doesnt-prefer-t-over-const-t-overload) | `f(my_move(x))` returning `remove_reference_t<T>&&` picks `const int&` over `int&&` when both overloads exist — pure `T&&` return type works | high |

## CB-1 — Value-initialisation of a primitive via a `using` alias

**Status: ✅ landed.** [`src/ir/lower.cpp`](../../src/ir/lower.cpp)
`lower_call_expr`'s NameRef-callee branch used to return "call target
unresolved" once the standard function-target / indirect-call /
class-construct fallbacks all missed. The `BuiltinType()` value-init
handler downstream (already a separate branch for the direct form
`int()`) was never reached because the NameRef path returned the
placeholder first.

Fix adds a fallback inside the NameRef-callee branch's `!target` arm:
when `lower_type(callee)` resolves to a builtin scalar (Int / Float /
Bool) — which it does via the existing `using` / `typedef` alias chase
— route through the same value-init (0 / 0.0 / false) and one-arg
functional-cast logic the direct BuiltinType branch uses. Local
`using`, namespace-scope `using` / `typedef`, and qualified-name
aliases are covered uniformly by `lower_type`'s built-in alias peel.

Pinned by
[`tests/unit/tree_interp/alias_value_init.in`](../../tests/unit/tree_interp/alias_value_init.in).

**Repro (now passes):**

```cpp
int main() {
    using char_type = char;
    char_type c = char_type();        // returns '\0'
    return c == 0 ? 0 : 1;
}
```

CB-1 unblocked `lower_call_expr` for alias-routed builtin value-init,
but `string_view`'s ctor still fails downstream on a different gap
(`subscript: base has no type` inside `operator[]`'s `data_[pos]` —
member-access type-resolution inside a class template body). Tracked
separately. The `char_traits` family of std tests still gates on
[CB-3](#cb-3) — direct user-side `std::char_traits<char>::*` access
via `#include`.

## CB-2 — C-style cast around a member call on a class-template instance

```cpp
template<class C>
class BSV {
public:
    constexpr BSV() noexcept : data_(nullptr), size_(0) {}
    constexpr int size() const noexcept { return size_; }
private:
    const C* data_;
    int size_;
};
int main() {
    BSV<char> sv;
    return (int)sv.size();    // → "member-call on non-class type"
}
```

Tree-interp output:

```
cpplet: tree-interp: placeholder hit: member-call on non-class type (at 13:12)
```

`return sv.size();` works. `int n = sv.size(); return n;` works. Only
`(cast)obj.method()` (and the equivalent `(cast)expr.member()` patterns)
break.

**Blocks:** idiomatic test shapes that exit with a derived count
(`return (int)v.size();`, `return (int)sv.length();`, …). Tests can
route through a local variable, but the underlying lookup gap is worth
tracking — it'll resurface in `static_cast<int>(...)` and function-arg
cast positions.

## CB-3 — Static method on explicit class-template specialisation via `#include`

```cpp
#include <string>
int main() {
    return std::char_traits<char>::length("ab");   // expected 2
}
```

Tree-interp output:

```
cpplet: tree-interp: placeholder hit: call target unresolved (at 103:24)
```

The same shape works when the entire program is in a single TU
(`namespace n { template<class T> struct CT; template<> struct CT<char> {
static int len(const char*); }; } n::CT<char>::len("hi")`). The failure
reproduces only once `char_traits<char>` is reached through
`#include <string>`. The reported location (`std/string` line ~103) is
inside the `length` body — likely the call into it fails first, the body
itself would then hit CB-1.

**Blocks:**

- Direct `std::char_traits<...>::*` user-side tests.
- Any std member function whose body chains through `Traits::*`.

## CB-4 — `numeric_limits<T>::digits` through a template parameter returns the primary template value

```cpp
#include <limits>
template<class T>
int width() {
    return std::numeric_limits<T>::digits;
}
int main() {
    // numeric_limits<unsigned>::digits is 32 per <limits>, but the
    // call below returns 0 — the primary template's default.
    return width<unsigned>();
}
```

Direct access (`return std::numeric_limits<unsigned>::digits;`) returns
32. The failure surfaces only when the access is template-dependent.

**Blocks:** Every `<bit>` function (`countl_zero`, `bit_width`,
`bit_ceil`, …) — the standard body needs the bit-width of `T` and the
spec consistently uses `numeric_limits<T>::digits` to obtain it.

## CB-5 — `sizeof(T)` for a template parameter inside a function body is unresolved

```cpp
template<class T>
constexpr int compute(T) noexcept {
    constexpr int width = sizeof(T) * 8;
    return width;
}
int main() {
    unsigned v = 0;
    return compute(v);
}
```

Tree-interp output:

```
cpplet: tree-interp: placeholder hit: sizeof: type unresolved (at 3:27)
```

Combined with [CB-4](#cb-4), this leaves **no way** to express the
bit-width of `T` inside a template function — neither
`numeric_limits<T>::digits` nor `sizeof(T) * CHAR_BIT` is usable. All of
`<bit>` is blocked on this pair.

## CB-6 — `T(-1) >> 1` loop on unsigned template parameter hangs

**Status: ✅ landed.** Root cause was the tree-interp's `BitShr`
handler in
[`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
every integer Value's payload is `std::int64_t`, and `li >> ri` over
that compiles to a host arithmetic right shift. `unsigned int(-1)`
stored as `-1` then arithmetic-shifted produces `-1` forever, hanging
any `while (mask) mask >>= 1` bit-width loop on an unsigned `T`.

Fix reads the LHS operand's type. When it's an unsigned Int, the
handler now (a) masks the int64 payload into the type's declared bit-
width (so `unsigned int -1` becomes `0xFFFFFFFF` instead of
`0xFFFFFFFFFFFFFFFF`), (b) runs a logical `uint64` shift, (c) re-masks
the result so storage stays inside the type. Signed types keep the
host int64 arithmetic-shift behaviour (the language leaves it
implementation-defined; cpplet picks arithmetic to match GCC / clang).

Pinned by
[`tests/unit/tree_interp/unsigned_right_shift.in`](../../tests/unit/tree_interp/unsigned_right_shift.in).

**Repro (now passes, returns 32 for `unsigned int`, 64 for
`unsigned long long`):**

```cpp
template<class T>
constexpr int compute_width(T x) noexcept {
    T mask = T(-1);
    int n = 0;
    while (mask) { ++n; mask = mask >> 1; }
    return n;
}
int main() {
    unsigned int v = 0;
    return compute_width(v);   // returns 32
}
```

The "compute bit width by shifting `-1`" idiom is now usable as a
fallback for `<bit>` functions when [CB-4](#cb-4) / [CB-5](#cb-5) keep
the `numeric_limits` / `sizeof(T)` paths blocked. **Caveat:** the
repro requires the template's param to be named (`T x`, not `T)`) —
unnamed-parameter function templates currently don't deduce; that's a
separate parser / picker gap.

## CB-7 — Free function template called with an explicit template argument

**Status: ✅ landed.** Three converging fixes in
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp):

1. `callee_path` previously bailed on `TemplateId(QualifiedName, ArgList)`
   callees — it only knew how to walk `TemplateId(NameRef, ArgList)`.
   Extended to also accept `QualifiedName` heads and emit each
   component as a path entry so `resolve_callee`'s `lookup` descends
   namespaces before searching for the function template by its bare
   name.

2. `conversion_rank`'s `TemplateId`-vs-`TemplateId` comparison branch
   used to return `kRankCvAdjust` unconditionally — exact-spelling and
   cv-different matches both bucketed to the same rank. Now compares
   the OUTER (pre-strip) cv-qualification of both sides: equal const-
   ness returns `kRankExact`, otherwise `kRankCvAdjust`. Without this,
   `n::at<0>(p)` against the (`pair&`, `const pair&`) overload pair
   tied at the rank tier and the picker bailed on partial-ordering
   ambiguity.

3. `rank_template_candidate`'s explicit-template-arg pre-seed now
   rejects candidates whose param-kind doesn't match the arg-kind
   (`f<0>` against `template<class T>` — IntegerLit-into-TypeParam) by
   returning `kRankIncompat` up front. Without this, every by-type
   `get<T, U, V>` overload stayed viable for `get<0>(p)` and tied
   with the by-index ones at the best rank.

**Unblocked tests:** `tests/std/utility/get_by_index_basic.in`,
`get_by_index_const.in`, `get_by_type_basic.in`, `get_by_type_const.in`
(four tests previously gated by a `.skip` marker). Pinned by
[`tests/unit/tree_interp/explicit_template_args_callee.in`](../../tests/unit/tree_interp/explicit_template_args_callee.in).

**Repro (now passes):**

```cpp
namespace n {
template<class T> constexpr T identity(T x) noexcept { return x; }
}
int main() {
    int x = 7;
    return n::identity<int>(x);   // returns 7
}
```

**Still gated on rvalue-forwarding / CB-8:**
`tests/std/utility/get_by_index_rvalue.in` still requires
`static_cast<T&&>` perfect-forwarding to work end-to-end.

This single blocker prevents writing tests for **most** std features.
Highest-impact item on the list.

## CB-8 — Forwarding via `static_cast<T&&>(x)` loses the argument value

**Status: ✅ landed.** Root cause was the lowering of `T(args)` in
expression position. Two convergent fixes:

1. [`src/ir/lower.cpp`](../../src/ir/lower.cpp): `lower_call_expr`'s
   class-construct branch (`T{args}` / `T(args)` callee names a class
   type) always routed through `lower_class_construct` (aggregate-
   init), which stuffs each lowered arg directly into the
   corresponding field slot. With forwarding args of type
   `Reference(int)` (the `static_cast<int&&>(t)` result is an
   `AddrOf(VarRef t)` carrying a Reference type) the int field ended
   up with a `Value*` payload — `p.first` read back as 0.
   The branch now probes for a viable user-declared ctor via
   `pick_constructor(cls, arg_types)`. When found AND the ctor's
   `ast_back` is a `CtorDef` (not a `= default` / `CtorDecl`), it
   emits a `Construct` carrying `class_ref`, the picked ctor as
   `callee`, and a fresh temp `var_ref`. The implicit / defaulted
   ctor case (e.g. `allocator<T>()`) falls through to aggregate-init
   to avoid a "no body" trap.

2. [`src/backends/tree_interp/tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp):
   `IrKind::Construct` evaluator now branches on `callee != nullptr`.
   The new ctor-init path default-inits the temp slot, builds a
   `this`-pointer Value from `&slot`, evaluates each child as a Value
   and calls the ctor, then yields the (now-initialised) slot value.
   Aggregate-init keeps the existing field-zip behaviour.

The arg-passing into a non-Reference ctor param also gets a one-step
Reference-peel: a `Reference`-typed `AddrOf(lvalue)` arg unwraps to
the inner lvalue before `to_rvalue` so the by-value ctor param sees
an int, not a `Value*` payload.

**Unblocked:** `tests/std/utility/get_by_index_basic.in`,
`get_by_index_const.in`, `get_by_type_basic.in`,
`get_by_type_const.in` continue to pass (CB-7 + CB-8 jointly).
`get_by_index_rvalue.in` still gated on CB-9 (rvalue category on
`static_cast<X&&>(lvalue)` not propagated through overload picker).
Pinned by
[`tests/unit/tree_interp/forwarding_ctor_construct.in`](../../tests/unit/tree_interp/forwarding_ctor_construct.in).

## CB-9 — `static_cast<T&&>` on an lvalue doesn't pick the `T&&` overload

**Status: ✅ landed.** Root cause:
[`src/semantics/deduce.cpp`](../../src/semantics/deduce.cpp) `infer_type`
had no `NamedCast` / `CastExpr` case, so `static_cast<S&&>(s)` returned
a null inferred type. The per-arg ranker (`rank_args_vec` for concrete
candidates, `rank_template_candidate` for templates) then skipped the
position entirely — both overloads tied at rank 0 and the picker
resolved by source order, silently picking `f(S&)` for the xvalue.

Fix adds a `NamedCast` / `CastExpr` case that returns a deep-copy of
the cast's target type, peeling one outer `ReferenceType` wrapper so
the expression's TYPE is `S` rather than `S&&`. The peel matters:
- `is_lvalue_arg(NamedCast)` already returns false (xvalue / prvalue),
  which `conversion_rank`'s ref-binding branch uses to charge
  `kSubRefBindInvalid` on a non-const lvalue-ref param.
- Without the peel, the arg type stays `ReferenceType(S, &&)` and
  `deduce_pattern` rejects it against any non-ref param pattern
  (`get(pair<T1,T2>&)`'s peeled-pointee `pair<T1,T2>` vs the still-
  wrapped ref arg type) — all template candidates incompat,
  picker bails on "no candidate".

After the fix, `rank_template_candidate` for the four by-index
`std::get<I, T1, T2>(...)` overloads ranks 100 / 10 / 0 / 10 (lref /
const lref / rref / const rref) — the rref overload wins cleanly.

**Unblocked:** `tests/std/utility/get_by_index_rvalue.in`. Pinned by
[`tests/unit/tree_interp/static_cast_rvalue_overload.in`](../../tests/unit/tree_interp/static_cast_rvalue_overload.in).

**Repro (now passes):**

```cpp
struct S { int x; };
int f(S&)        { return 1; }
int f(S&&)       { return 3; }
int main() {
    S s{42};
    return f(static_cast<S&&>(s));   // returns 3
}
```

## CB-10 — Template function returning `T&&` doesn't carry xvalue category at the call site

**Status: ✅ landed (partial).** The first symptom (`f(as_rv_t<int>(x))`
picking the lvalue overload) was already fixed by [CB-9](#cb-9)'s
`NamedCast` case in `infer_type` — the cast inside the template body
propagates through the call's inferred type cleanly.

The deeper `std::move` shape required an additional fix:
[`src/semantics/overload.cpp`](../../src/semantics/overload.cpp)
`conversion_rank` now handles alias-template TemplateIds. When either
side is a `TemplateId(NameRef, args)` whose head NameRef is a
`UsingAliasDecl` with a bound `template_decl_node`, substitute the
alias body with the TemplateId's args bound to the alias's params and
recurse. When the recursion still can't fully resolve — cpplet's
instantiator doesn't eagerly materialise classes referenced ONLY
through alias bodies (e.g. `remove_reference<int&>` isn't reached from
the source if all uses are through `remove_reference_t<int&>`) — the
peel falls back to `kRankConversion` rather than `kRankIncompat`. The
candidate stays viable and the ref-binding penalty above
(`kSubRefBindInvalid` for an lvref param binding to a non-lvalue arg)
drives the selection.

After the fix, `f(std::move(x))` correctly picks `f(int&&)` because
`is_lvalue_arg(CallExpr)` returns false → the std::move call is a
non-lvalue → only the rvalue-ref overload has zero ref-binding
penalty.

Pinned by
[`tests/unit/tree_interp/template_rref_return_overload.in`](../../tests/unit/tree_interp/template_rref_return_overload.in).

**Still gated:** `std::forward<T>(x)` inside another function template
— the param-type `remove_reference_t<T>&` makes `deduce_pattern`
compare a TemplateId pattern against the arg's concrete type before
the alias body can be substituted. Symptom: "call target unresolved"
inside the forwarding template body. Tracked as a separate item that
the forwarding-side `deduce_pattern` needs to learn the same alias-
template peel.

```cpp
// Non-template variant — picks the rvalue overload correctly:
int&& as_rv(int& t) noexcept { return static_cast<int&&>(t); }

// Template variant — picks the lvalue overload (wrong):
template<class T> T&& as_rv_t(T& t) noexcept { return static_cast<T&&>(t); }

int f(int&)  { return 1; }
int f(int&&) { return 3; }

int main() {
    int x = 7;
    // f(as_rv(x))         → 3 (rvalue overload) ✅
    // f(as_rv_t<int>(x))  → 1 (lvalue overload) ❌
    return f(as_rv_t<int>(x));
}
```

When the return type is a concrete `int&&`, the call expression IS an
xvalue at the use site and the picker routes to `f(int&&)`. When the
return type is `T&&` for a template parameter `T` (even with `T` fully
fixed by an explicit template argument), the call is treated as an
lvalue and the picker routes to `f(int&)`.

This is the actual blocker behind `std::move(x)` / `std::forward<T>(x)`
not driving rvalue-overload selection. Both functions reduce to a
single `static_cast<...&&>(t)` — CB-9 confirms the cast itself is fine
— but the function call wrapping them loses the xvalue category.

Empirical: `std::move(42)` mis-routes to `f(int&)` even though the
argument is already an rvalue, confirming the loss happens at the
return of `std::move` rather than at any earlier step.

A second symptom appears when `std::forward<T>(x)` is called from
inside another function template — the call fails to dispatch entirely
("call target unresolved"). Likely the same xvalue-category lookup
gap, here surfacing as no viable overload rather than wrong overload
because both `forward` overloads' parameter type
`remove_reference_t<T>&` / `remove_reference_t<T>&&` rely on the
overload picker correctly modelling the post-call category.

**Blocks (critical):**

- `std::move(x)` → every move-vs-copy overload pick
- `std::forward<T>(x)` → every perfect-forwarding decision
- `std::get<I>(pair&&)` chains — the `T&&` return propagates to
  whatever consumes the call result
- Any custom `move`-equivalent / xvalue-producing template helper
  (the most common pattern in modern C++ libraries).

## CB-11 — Trait-wrapped rvalue-ref return doesn't prefer `T&&` over `const T&` overload

```cpp
#include <type_traits>
template<class T>
std::remove_reference_t<T>&& my_move(T&& t) noexcept {
    return static_cast<std::remove_reference_t<T>&&>(t);
}

int f(const int&) { return 2; }
int f(int&&)      { return 3; }

int main() {
    int x = 0;
    return f(my_move(x));   // expected 3 (xvalue → int&&), gets 2 (const int&)
}
```

`my_move(x)` returns `remove_reference_t<int&>&&` = `int&&`. The call
result should be an xvalue and the picker should prefer `f(int&&)` over
`f(const int&)` per overload-resolution rules.

Empirical:

- Two overloads only (`f(int&)` + `f(int&&)`) → picker correctly
  selects `f(int&&)` after CB-10. ✅
- Three overloads (`f(int&)` + `f(const int&)` + `f(int&&)`) → picker
  selects `f(int&)` for `my_move(x)`. ❌
- Two overloads (`f(const int&)` + `f(int&&)`) → picker selects
  `f(const int&)` for `my_move(x)`. ❌
- **The plain `T&&` return type variant** (no trait wrap) works:
  `template<class T> T&& mv_pure(T& t)` + same call site → picks
  `f(int&&)` correctly. ✅

So the broken edge is specifically: trait-wrapped (`remove_reference_t<T>&&`
or `typename remove_reference<T>::type&&`) return type + multiple
overloads including a `const T&` competitor.

`std::move` uses exactly this trait-wrapped form per the standard, so
the bug surfaces every time `std::move(x)` is passed to a function with
both `const T&` and `T&&` overloads — which is **the** common
modern-C++ shape (containers, optional, expected, every move-aware
sink).

A second symptom: `std::forward<T>(x)` inside another template body
still fails with "call target unresolved" (different error mode than
CB-11 wrong-overload, may be the same root cause manifesting earlier
in the dispatch).

**Blocks:**

- `std::move(x)` to any move-and-copy-overloaded sink (e.g.
  `vector::push_back(const T&)` vs `vector::push_back(T&&)`).
- `std::forward<T>(x)` inside user-template bodies.
- Any container's emplace path that resolves through `std::move`.

---

## Severity grouping

**Critical (blocks majority of std):**
- CB-7 ✅ landed
- CB-8 ✅ landed
- CB-10 ✅ landed
- CB-11 — trait-wrapped `T&&` return mis-resolves against `const T&` overload → `std::move` / `std::forward` to typical move-or-copy sinks still broken

**High (blocks specific large surfaces):**
- CB-1 ✅ landed
- CB-3 — static-method on specialisation via `#include` → direct user-side `Traits::*` access
- CB-4 + CB-5 + CB-6 — bit-width of `T` inside template → all of `<bit>`
- CB-9 ✅ landed

**Medium (idiomatic test-side, workaround via local var possible):**
- CB-2 — C-style cast around member call

## Per-header impact (cross-reference)

| Header | Blocked by |
|--------|-----------|
| `<string_view>` | CB-1 (Traits::length body), CB-3 (direct Traits use) — see [string_view.md](string_view.md) |
| `<bit>` | CB-4 + CB-5 + CB-6 (cannot express bit width of T) — see [bit.md](bit.md) |
| `<utility>` | CB-7 ✅, CB-8 ✅, CB-9 ✅; CB-10 still blocks `std::move` / `std::forward` based dispatch tests — see [utility.md](utility.md) |
| `<memory>` (smart pointers) | CB-7 ✅; CB-10 blocks emplace / forward chains |
| `<vector>::emplace_back` / `<vector>::push_back(T&&)` | CB-10 (move-overload pick after `std::move`) |
| `<tuple>`, `<variant>`, `<array>` | CB-7 ✅ (`get<I>`) |

After CB-10, the remaining work is CB-1 (unlocks `<string_view>`),
CB-4/5/6 (unlocks `<bit>`), CB-3 (direct `char_traits` testing), CB-2
(idiomatic cast-around-member-call test shapes).
