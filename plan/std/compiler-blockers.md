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
| [CB-1](#cb-1--value-initialisation-of-a-primitive-via-a-using-alias) | `T()` value-init for primitive through `using char_type = char;` | high |
| [CB-2](#cb-2--c-style-cast-around-a-member-call-on-a-class-template-instance) | `(int)obj.method()` cast around member call | medium |
| [CB-3](#cb-3--static-method-on-explicit-class-template-specialisation-via-include) | `S<T>::method()` when `S<T>` is an explicit spec reached through `#include` | high |
| [CB-4](#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) | `numeric_limits<T>::digits` from inside a template fn returns the primary's `0`, not the specialisation's value | high |
| [CB-5](#cb-5--sizeoft-for-a-template-parameter-inside-a-function-body-is-unresolved) | `sizeof(T)` inside a template fn body → "type unresolved" | high |
| [CB-6](#cb-6--t-1--1-loop-on-unsigned-template-parameter-hangs) | `T(-1) >> 1` loop with unsigned template parameter hangs (sign-extension on the right shift?) | high |
| [CB-7](#cb-7--free-function-template-called-with-an-explicit-template-argument) | ✅ ~~`f<T>(args)` — explicit template arg in a function call — never dispatches~~ — landed | **critical** |
| [CB-8](#cb-8--forwarding-via-static_castt-loses-the-argument-value) | ✅ ~~`static_cast<T&&>(x)` in a forwarding template loses the actual value (returns 0)~~ — landed | **critical** |
| [CB-9](#cb-9--static_castt-on-an-lvalue-doesnt-pick-the-t-overload) | ✅ ~~`f(static_cast<X&&>(lvalue))` picks the `X&` overload instead of `X&&` — rvalue category not propagated to overload resolution~~ — landed | high |

## CB-1 — Value-initialisation of a primitive via a `using` alias

```cpp
int main() {
    using char_type = char;
    char_type c = char_type();        // expected '\0'
    return c == 0 ? 0 : 1;
}
```

Tree-interp output:

```
cpplet: tree-interp: placeholder hit: call target unresolved (at 3:19)
```

`char_type()` is **value-initialisation** of a built-in (yielding `'\0'`).
The interpreter parses it as a function call and fails to resolve the
callee. Direct `'\0'` works; only the alias-routed form breaks.

**Blocks (std surface):**

- `char_traits<CharT>::length` standard body uses
  `while (!eq(s[n], char_type())) ++n;` per
  [cppreference](https://en.cppreference.com/w/cpp/string/char_traits/length).
- `basic_string_view(const CharT* s)` — delegates to `Traits::length`.
- Many `vector::resize()`, `array::fill(T())`, default-fill paths.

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

```cpp
template<class T>
constexpr int compute_width(T) noexcept {
    T mask = T(-1);
    int n = 0;
    while (mask) { ++n; mask = mask >> 1; }   // never terminates
    return n;
}
int main() {
    unsigned int v = 0;
    return compute_width(v);
}
```

The interpreter never exits. Plausible cause: `T(-1)` materialises as a
signed value internally (or the right-shift takes the signed
arithmetic-shift path), so `mask` stays `-1` after each iteration.

**Blocks:** the "compute bit width by shifting `-1`" fallback that would
otherwise replace CB-4 / CB-5 for `<bit>`.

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

---

## Severity grouping

**Critical (blocks majority of std):**
- CB-7 — explicit template args on free function templates
- CB-8 — perfect-forwarding via `static_cast<T&&>`

**High (blocks specific large surfaces):**
- CB-1 — `T()` value-init for primitives → all `length`-style char_traits, default-fill containers
- CB-3 — static-method on specialisation via `#include` → direct user-side `Traits::*` access
- CB-4 + CB-5 + CB-6 — bit-width of `T` inside template → all of `<bit>`
- CB-9 — `static_cast<T&&>(lvalue)` overload picking → every `std::move`-driven dispatch

**Medium (idiomatic test-side, workaround via local var possible):**
- CB-2 — C-style cast around member call

## Per-header impact (cross-reference)

| Header | Blocked by |
|--------|-----------|
| `<string_view>` | CB-1 (Traits::length body), CB-3 (direct Traits use) — see [string_view.md](string_view.md) |
| `<bit>` | CB-4 + CB-5 + CB-6 (cannot express bit width of T) — see [bit.md](bit.md) |
| `<utility>` | CB-7 ✅ landed (4 of 5 `get<I>`/`get<T>` tests now pass), CB-9 (rvalue overloads), CB-8 (`make_pair` value loss) — see [utility.md](utility.md) |
| `<memory>` (smart pointers) | CB-7 (`make_unique<T>`, `make_shared<T>`), CB-8 (emplace, in_place) |
| `<vector>::emplace_back` / `<vector>::push_back(T&&)` | CB-8 |
| `<tuple>`, `<variant>`, `<array>` | CB-7 (`get<I>`) |

Resolving **CB-7 + CB-8** alone would unblock the largest fraction of
the std surface. After those, CB-1 unlocks `<string_view>`. CB-4/5/6
together unlock `<bit>`. CB-3 unlocks direct `char_traits` testing.
