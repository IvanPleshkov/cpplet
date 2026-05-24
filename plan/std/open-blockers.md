# Open compiler blockers

Active tracker for tree-interp / resolver limitations that the std-
implementation session is currently working around. Companion file:
[`compiler-blockers.md`](compiler-blockers.md) — archived log of
CB-1..CB-111 (open subset migrated here verbatim; resolved entries
stay only in the archive).

**Per project rules:** the std side does NOT route around these with
non-conformant hacks. Bodies stay `throw 0;` or correct-but-blocked
until the compiler session lifts the limitation. Repros below all
fail against the pinned [`.work-std/cpplet`](../../.work-std/).

CB IDs from the archive are preserved (CB-29, CB-56, etc.). New IDs
opened in this file should pick up where the archive left off
(CB-112+).

## Index

| ID | One-line | Severity |
|----|----------|----------|
| [CB-29](#cb-29--alias-template-id-as-functional-cast-rx) | Partial. Simple alias-template-id functional cast `ct_t<int,int>(m)` lowers now (lower_call/lower_type fix). Full `std::common_type_t<M,N>(m)` chain through `decltype` still fails | medium |
| [CB-56](#cb-56--stdsize--stdempty-raw-array-overload-not-preferred) | Fixed. `conversion_rank` learns Array-vs-Array cv-element adjust; partial-ordering treats `Array(const T, N)` as cv-qualified array per [basic.type.qualifier]/2 so `const C&` absorbs `const T(&)[N]`. `std::size(int[5])` picks raw-array overload | high |
| [CB-60](#cb-60--stdto_underlying-static_cast__underlying_typet-template-body) | `std::to_underlying(e)` body uses `static_cast<__underlying_type(T)>` inside a function template — "call target unresolved" | low |
| [CB-67](#cb-67--reverse_iteratoriter-ctor-doesnt-bind-current) | Partial. `auto rb = a.rbegin(); *rb` works on simple shapes; CB-109's `!=` issue blocks the canonical loop form | medium |
| [CB-72](#cb-72--reference_wrapper-templated-forwarding-ref-ctor-yields-null) | Partial. `std::reference_wrapper<int>(x)` works; `reference_wrapper<const int>` and cref-of-cref recursion still fail | medium |
| [CB-74](#cb-74--prioritystdless-default-via-typename-cvalue_type-doesnt-parse) | `std::priority_queue<T>` instantiation. Two-default template-arg parse lands; `typename Container::value_type` inside `less<>` still chicken-and-egg | medium |
| [CB-93](#cb-93--static_castsize_type-1-via-decltypealias-chain-doesnt-wrap) | Partial. Direct `static_cast<unsigned long>(-1)` works; the chain through `size_type = std::size_t = decltype(sizeof(0))` inside a template body doesn't fold to all-ones | medium |
| [CB-97](#cb-97--using-talias-from-iterator_traitsitvalue_type-doesnt-fold) | `using T = typename iterator_traits<It>::value_type; T()` reports "call target unresolved" | medium |
| [CB-103](#cb-103--tag-literal-with-extra-args-to-ctor) | Partial. `f(std::in_place)` works (free-fn arg). The ctor form `optional<int>(in_place, 42)` still fails | high |
| [CB-105](#cb-105--requires-clause-disambiguation-fails-for-3-arg-member-overload) | Fixed for self-contained class templates. `resolve_member_call` now looks up the receiver's canonical class-template instance via the registry and uses ITS class scope for member-overload lookup, so the picker sees the substituted member-template params directly. Plain non-template-class `using It = T*;` cases also covered via a final NameRef-alias-peel branch in `deduce_pattern`. Std vector body trips a downstream "unsupported pointer binary op" (separate issue) | high |
| [CB-106](#cb-106--variadic-template-member-with-pointer-first-arg-not-found) | Fixed. Same instance-scope-lookup fix as CB-105: `v.emplace(&x, 99)` now finds `template<class... Args> emplace(T* pos, Args&&...)` because the V<int> instance's emplace param type is `int*` (already substituted), so deduction matches arg `&x` directly | high |
| [CB-109](#cb-109--reverse_iterator-namespace-scope-operator-shadows-adl) | Free `template<I1, I2> bool operator!=(const reverse_iterator<I1>&, const reverse_iterator<I2>&)` at `std` scope breaks `array != array` / `vector != vector` etc. — picker matches it for unrelated TemplateId args | high |
| [CB-110](#cb-110--auto-deduction-from-static-method-via-using-alias-loses-class-type) | Partial. Simple forward-decl + body default-arg case fixed by template-redecl coalescing; the full chrono `auto z = chrono::seconds::min(); z.count()` chain still loses class type | high |
| [CB-111](#cb-111--brace-init-second-arg-in-multi-arg-member-call) | `v.insert(pos, {1, 2, 3})` reports "multi-element brace-init not yet supported." CB-47 fixed single-arg shape; multi-arg member-call still gated | medium |
| [CB-112](#cb-112--nested-proxy-class-operator-assigned-through-subscript-call) | `v[i] = x` where `operator[]` returns a nested `reference` proxy by value reports "non-reference call used as lvalue." Standalone (non-nested) proxy works. Blocks the canonical `vector<bool>` / `bitset` write idiom | high |
| [CB-124](#cb-124--tx--unqualified-call-combinations-in-template-body) | Partial. `static_cast<T>(std::sqrt(...))` works; `(T)x` and `static_cast<T>(sqrt(...))` (unqualified) still fail. Pointer-diff `(size_t)(end - begin)` also trips — needs `ptrdiff_t d = end - begin; static_cast<size_t>(d)`. Workarounds documented; complex<T> + stoi family use them | medium |

---

## CB-29 — Alias-template-id as functional cast `R(x)`

**Partial.** The simple alias-template-id functional cast now
lowers correctly — `lower_call_expr` accepts a TemplateId callee
for builtin-scalar alias chases (CB-29 fix), and `lower_type`'s
chain walk returns the resolved primitive when the chain ends
at a non-class leaf (CB-97 fix). For an alias whose body shape
is `using ct_t<T,U> = typename ct<T,U>::type;` and `ct<T,U>::type`
substitutes to a primitive, `ct_t<int,int>(m)` now runs the
functional cast.

The remaining case is the full `std::common_type_t<M, N>` chain
— common_type's body uses
`decltype(true ? declval<T>() : declval<U>())`, and the decltype
result-type computation isn't routed through the alias-template
expansion. So `<numeric>::gcd` / `lcm` (which need explicit
narrowing to `common_type_t<M, N>(m)`) still fail.

```cpp
#include <type_traits>
template<class M, class N>
constexpr std::common_type_t<M, N> mk(M m, N n) {
    using R = std::common_type_t<M, N>;
    R a = R(m);                     // ❌ still — decltype path
    return a;
}
int main() { return mk(12, 18); }
```

**Std-side surface:** `<numeric>::gcd` / `<numeric>::lcm`.

**Test:** `tests/std/numeric/gcd_lcm.skip`.

---

## CB-56 — `std::size` / `std::empty` raw-array overload not preferred

**Fixed.** Two pieces landed:

1. `conversion_rank` learns the ArrayType-vs-ArrayType branch: same-
   extent comparison recurses into the element types so an `int[5]`
   arg can cv-adjust into a `const int[5]` reference param (per
   [conv.qual]/3, modelling the cv on the array as cv on the element).
   Without it, `Array(int, 5)` vs `Array(QualifiedConst(int), 5)`
   fell off the end of `conversion_rank` and ranked incompat.

2. `deduce_pattern` (strict-partial-spec mode) treats
   `Array(QualifiedConst(T), N)` as interchangeable with
   `QualifiedConst(Array(T, N))` per [basic.type.qualifier]/2. This
   lets `const C&` absorb `const T(&)[N]` during partial ordering, so
   the raw-array overload dominates the generic-container template
   and the picker selects it for `std::size(int[5])`.

**Test:** `tests/std/iterator/std_size_empty.in` (activated).

---

## CB-60 — `std::to_underlying` (`static_cast<__underlying_type(T)>` template body)

```cpp
#include <utility>
enum class E : int { A = 1 };
int main() { return std::to_underlying(E::A); }
// ❌ "call target unresolved" inside to_underlying body
```

`std::to_underlying` body is

```cpp
template<class T> constexpr auto to_underlying(T e) {
    return static_cast<__underlying_type(T)>(e);
}
```

The `__underlying_type(T)` intrinsic inside a template function body
isn't recognised. Concrete `__underlying_type(E)` works in non-
template context.

**Std-side surface:** `std::to_underlying<E>(e)` — the canonical
C++23 enum-to-underlying conversion.

**Test:** `tests/std/utility/to_underlying_basic.skip`.

---

## CB-67 — `reverse_iterator(iter)` ctor doesn't bind `current`

**Partial.** Basic `auto rb = a.rbegin(); *rb` works on the current
binary (the original "ctor doesn't bind" failure landed). The
parked test still fails because the loop body uses
`it != a.rend()`, which is CB-109 (no synthesised `!=` for
reverse_iterator, and adding a free `!=` breaks unrelated `!=`).

```cpp
std::array<int, 3> a = {10, 20, 30};
auto rb = a.rbegin();
if (*rb != 30) return 1;   // ✅ works
auto re = a.rend();
for (auto it = rb; it != re; ++it) { ... }   // ❌ blocked on CB-109
```

**Std-side surface:** Canonical reverse-iteration loop pattern over
any container with `rbegin()` / `rend()`.

**Test:** `tests/std/array/reverse_iteration.skip` — gated jointly
on CB-67 (mostly closed) and CB-109 (open).

---

## CB-72 — `reference_wrapper` templated forwarding-ref ctor yields null

**Partial.** `std::reference_wrapper<int>(x)`, `std::cref(x); r.get()`,
and `reference_wrapper<const int>(x)` all work now. The remaining
case is `cref-of-cref` (`std::cref(std::cref(x))`).

Root cause investigation (2026-05-24): the recursive `cref(t.get())`
inside `cref(reference_wrapper<T> t)`'s body binds to the primary
cref template (`cref<T>@10:29`) rather than the cref<int> instance
that already exists. The substituted body's NameRef `t` carries
the primary template's param-decl resolved_decl pointer through
substitute, so subsequent infer_type/lookup yields the dependent
type slot (T as NameRef), and the recursive call's deduction
binds T_outer to NameRef("T") instead of int. Triggered only when
the `cref(const T&)` overload is `constexpr` — fully reproducible
with `&static_cast<T&>(u)` or `__builtin_addressof(static_cast<T&>(u))`
in the reference_wrapper ctor.

Fix requires either (a) substitute discarding the primary's
param resolved_decl on body re-pin, or (b) walk-on-instance re-
running lookup with the instance's param scope. Both touch
hot paths; deferred.

```cpp
#include <functional>
int main() {
    int x = 5;
    auto r1 = std::cref(x);
    auto r2 = std::cref(r1);    // ❌ "call target unresolved" inside cref(t.get())
    return r2.get();
}
```

```cpp
// Also still broken:
std::reference_wrapper<const int> r(x);   // ❌ "member-call on non-class type"
```

`reference_wrapper<T>` template ctor body uses
`__builtin_addressof(static_cast<T&>(u))`; for `T = const int` the
static_cast bind doesn't materialise the address.

**Std-side surface:** `std::cref(x)` end-to-end; any
`reference_wrapper<const T>` construction.

**Test:** `tests/std/functional/ref_cref.skip`.

---

## CB-74 — `priority_queue<T>` default via `typename C::value_type` doesn't parse

**Partial.** Two-default template-arg parse landed (CB-74 archive).
The residual is the canonical
`less<typename Container::value_type>` default: parser needs
`typename` keyword inside a template-arg position, but the rule
fires after `template_id_typed` has already formed the
TemplateArgList — chicken-and-egg.

```cpp
#include <queue>
int main() {
    std::priority_queue<int> pq;        // ❌ instantiation fails
    pq.push(3);
    return pq.top();
}
```

**Std-side surface:** `std::priority_queue<T>` with default
`Compare = less<typename Container::value_type>`.

**Test:** `tests/std/queue/priority_queue.skip`.

---

## CB-93 — `static_cast<size_type>(-1)` via decltype-alias chain doesn't wrap

**Partial.** Direct `static_cast<unsigned long>(-1)` wraps to all-
ones (CB-93 archive landed for non-template case). The residual is
the chain through `size_type = std::size_t = decltype(sizeof(0))`
inside a class template body:

```cpp
template<class T>
struct S {
    using size_type = std::size_t;
    static constexpr size_type npos = static_cast<size_type>(-1);
};
int main() { return S<int>::npos == (std::size_t)-1; }
// ❌ qualified-name expression: unsupported decl kind
```

Inside template-body lowering, the `decltype`-alias chain doesn't
land on `unsigned long`, so the static_cast emits `(UnaryOp Neg
(IntConst 1))` without a `Convert` node. With a DIRECT
`using size_type = unsigned long;` it works.

**Std-side surface:** Every container's `npos` defined via the
canonical `size_type(-1)` shape. Currently worked around with
literal `18446744073709551615ULL` in `std/string_view::max_size()`
etc.

---

## CB-97 — `using T = iterator_traits<It>::value_type; T()` doesn't fold

```cpp
template<class It>
void f(It first) {
    using T = typename std::iterator_traits<It>::value_type;
    *first = T();           // ❌ "call target unresolved" at T()
}
```

Same shape with `using T = X;` where X is a concrete builtin type
works. Affects all generic `uninitialized_*` and meta-aware
algorithm bodies that need a value-init `T()` derived from an
iterator's value_type. Worked around via a `__init(T*)` helper that
deduces T from the pointee.

**Std-side surface:** Bodies in `<memory>` / `<algorithm>` that
need an iterator-derived T value-init.

---

## CB-103 — Tag literal with extra args to ctor

**Partial.** Free-function `void f(std::in_place_t)` parses (CB-103
archive landed `func-param-rescue` for the unnamed-tag-param case).
The optional / expected ctor variants with extras still don't:

```cpp
#include <optional>
int main() {
    std::optional<int> opt(std::in_place, 42);   // ❌ unsupported expression kind
    return opt.has_value();
}
```

Needs both: (a) std-side `(in_place_t, Args&&...)` ctor declaration
on optional / expected (currently missing), AND (b) the parser /
resolver to route the `in_place` tag literal + extras into that
ctor's overload set.

**Std-side surface:**

- `std::optional<T>(in_place, args...)`
- `std::optional<T>(in_place, initializer_list, args...)`
- `std::expected<T, E>(in_place, args...)` / `(unexpect, args...)`
- `std::any(in_place_type<T>, args...)`
- `std::variant(in_place_index<I>, args...)` / `(in_place_type<T>, args...)`

Without this CB every `(in_place, args)` ctor stays unreachable —
users must construct via the value-ctor (which materialises a temp
T first), losing the no-copy guarantee.

---

## CB-105 — `requires` clause disambiguation fails for 3-arg member overload

**Fixed.** Root cause was `resolve_member_call` looking up member
candidates in the *primary* class template's scope, so any class-
scope `using It = T*;` stayed dependent and the picker couldn't
rank the template overload against a concrete `int*` arg.

Fix: when the receiver type is a TemplateId (`V<int>`),
`resolve_member_call` now spells the canonical instance name and
finds the registered instance via the registry; member-overload
lookup switches to that instance's class scope, where `It` and
similar aliases are already substituted to their concrete target.
The picker then sees the candidate's param types in concrete form
and ranks them directly.

A secondary fallback in `deduce_pattern` (final NameRef/QualifiedName
alias peel) covers the non-template-class shape `struct V { using
It = int*; … };` for completeness — the alias is unwrapped one
step and matching continues against the alias target.

**Std-side surface:** `vector::insert(const_iterator, InputIt,
InputIt)`. The plain-class case now picks the InputIt template
correctly. The std vector body trips on a separate "unsupported
pointer binary op" once the right overload runs — unrelated CB
downstream.

---

## CB-106 — Variadic template member with pointer first arg not found

**Fixed** by the same instance-scope-lookup change as CB-105. The
primary `V::emplace` has `T* pos` (dependent T), and `deduce_pattern`
rejects an `int*` arg against the unsubstituted `T*` pattern (T is
the outer-class param, not the function template's deducible name).
After the receiver-instance scope switch, the picker sees V<int>'s
emplace template with `int*` for pos, and deduction of `Args...`
proceeds against the remaining args.

**Std-side surface:** `vector::emplace(const_iterator, Args&&...)`
and every container `emplace(iter, args)` overload. `emplace_back`
(no iterator) works.

---

## CB-109 — `reverse_iterator` namespace-scope `operator!=` shadows ADL

**Severity: HIGH.** Adding free templated `operator!=` for
`reverse_iterator` at `std` scope (the canonical spelling to make
`it != end()` work in for-loops) breaks unrelated `!=`:

```cpp
#include <array>
#include <iterator>
namespace std {
template<class I1, class I2>
constexpr bool operator!=(const reverse_iterator<I1>&, const reverse_iterator<I2>&) {
    return false;
}
}
int main() {
    std::array<int, 3> a = {1, 2, 3};
    std::array<int, 3> b = {1, 2, 3};
    if (a != b) return 1;   // ❌ matches reverse_iterator's !=
    return 0;
}
```

Picker matches the reverse_iterator `!=` for unrelated TemplateId
args (`array<int, 3>`). Without the free `!=`, the for-loop pattern
silently terminates at iter 0 (no auto-synthesis from `==`).

**Std-side surface:** Every templated `operator!=` we'd want at
namespace `std` for an iterator wrapper. Currently only `==`
declared; `!=` relies on synthesis which doesn't fire in for-loop
contexts.

---

## CB-110 — `auto` deduction from static method via using-alias loses class type

**Partial.** The simpler forward-decl + body class-template
redeclaration case now coalesces correctly (default-arg merge in
`register_template_decl`), and `duration<long long>::zero()` /
`duration<long long, ratio<1>>::min()` (explicit 2 args) both work.
The full chrono `seconds::min()` chain still fails — the body's
`numeric_limits<Rep>::lowest()` call doesn't resolve inside the
substituted instance, and `auto z = ...; z.count()` still loses
class identity on the alias-target lookup.

```cpp
#include <chrono>
int main() {
    auto z = std::chrono::seconds::min();    // ❌ call target unresolved at chrono:70
    return (int)z.count();                   //    z.count() also member-call on non-class
}
```

Explicit `duration<long long, std::ratio<1>>::min()` works;
`seconds::min()` (1-arg using alias) still fails. The two pieces
(default-arg propagation through using alias to static-method
callee, and `auto` deduction restoring the class identity) are
separate residuals.

**Std-side surface:** Every chrono duration / time_point static
factory called through a using-alias spelling.

**Test:** `tests/std/chrono/zero_min_max.skip`.

---

## CB-111 — Brace-init second arg in multi-arg member call

```cpp
#include <vector>
int main() {
    std::vector<int> v = {10, 50};
    v.insert(v.begin() + 1, {20, 30, 40});   // ❌ multi-element brace-init not yet supported
    return 0;
}
```

CB-47 fixed `f({1,2,3})` against a single `initializer_list<E>`
parameter. The multi-arg member-call shape with init_list as a
non-first parameter still hits the placeholder; the
`build_il_call_arg_block` helper bails when the receiver is a
member-call (`obj.method(args)`) rather than a free function.

`v.insert(v.begin() + 1, il)` with an explicit-typed
`std::initializer_list<int> il{20, 30, 40};` local works.

**Std-side surface:** `vector::insert(pos, {a, b, c})` and the
same shape on string / deque / list / set / map. Worked around in
`tests/std/vector/insert_init_list.in` by hoisting the brace-init
to a local.

---

## CB-112 — Nested proxy class `operator=` assigned through subscript call

**Severity: HIGH.** When `operator[]` returns a nested `reference`
proxy class by value, `v[i] = x` reports "non-reference call used as
lvalue." A standalone (non-nested) proxy class with the identical
shape works.

```cpp
template<class A>
class V {
public:
    bool storage[4];
    class reference {                       // nested
        bool* p_;
    public:
        reference(bool* p) : p_(p) {}
        reference& operator=(bool x) { *p_ = x; return *this; }
    };
    reference operator[](int i) { return reference(&storage[i]); }
};

int main() {
    V<int> v;
    v[0] = true;                            // ❌ "non-reference call used as lvalue"
    return 0;
}
```

Moving `reference` to a non-nested location resolves the assignment.
Picker doesn't dispatch through `reference::operator=` when the LHS
is a call result whose return type is a nested class — it tries to
write into the temporary's storage slot instead.

**Std-side surface:** `std::vector<bool>::reference` (canonical proxy
pattern), `std::bitset::reference`, any future proxy-iterator
containers.

**Workaround:** Read-side works (`bool x = v[i];` invokes the
implicit `operator bool()` correctly). Write-side stays unreachable;
test `vector/bool_basic.in` exercises only read-side.

---

## CB-124 — `(T)x` / unqualified-call combinations in template body

**Severity: MEDIUM.** Partial.

Sub-cases known to fail / work in the latest binary:

| Form | Status |
|------|--------|
| `(T)sqrt(...)` (C-style cast + unqualified cmath call in template body) | ❌ "unsupported statement kind" |
| `static_cast<T>(sqrt(...))` (unqualified call inside `static_cast<T>`) | ❌ "call target unresolved" — picker can't see cmath via ADL inside template body |
| `static_cast<T>(std::sqrt(...))` (qualified call inside `static_cast<T>`) | ✅ works |
| `T r = sqrt(...); return r;` (implicit conversion via T variable) | ✅ works for non-template arithmetic, but cmath call still needs `std::` qualification |
| `(size_t)(end - begin)` (C-style cast on pointer-diff in non-template) | ❌ "unsupported statement kind" — workaround: assign to `ptrdiff_t`, then `static_cast<size_t>(diff)` |

### Std-side surface

- `std::abs(complex<T>)` and the rest of complex's free math fns —
  implemented using the `std::sqrt` + `static_cast<T>` pattern.
- `std::stoi` / `stol` / `stoll` / `stod` etc — pointer-diff for
  `*pos` out param uses the `ptrdiff_t diff = end - begin;
  *pos = static_cast<size_t>(diff);` two-step.

### Workaround

Always use `std::`-qualified cmath calls + `static_cast<T>` (not
C-style cast) inside function-template bodies. For pointer-diff
casts, store in `ptrdiff_t` first, then `static_cast<size_t>`.
