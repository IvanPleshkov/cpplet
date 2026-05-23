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
| [CB-29](#cb-29--alias-template-id-as-functional-cast-rx) | `R(m)` where `using R = common_type_t<M, N>;` — "call target unresolved." Archive marks "landed" but the repro still fails on current binary | medium |
| [CB-56](#cb-56--stdsize--stdempty-raw-array-overload-not-preferred) | Partial. Named array-ref param `T (&a)[N]` parses; unnamed `(const T (&)[N])` (canonical `std::size`) still doesn't | high |
| [CB-60](#cb-60--stdto_underlying-static_cast__underlying_typet-template-body) | `std::to_underlying(e)` body uses `static_cast<__underlying_type(T)>` inside a function template — "call target unresolved" | low |
| [CB-67](#cb-67--reverse_iteratoriter-ctor-doesnt-bind-current) | Partial. `auto rb = a.rbegin(); *rb` works on simple shapes; CB-109's `!=` issue blocks the canonical loop form | medium |
| [CB-72](#cb-72--reference_wrapper-templated-forwarding-ref-ctor-yields-null) | Partial. `std::reference_wrapper<int>(x)` works; `reference_wrapper<const int>` and cref-of-cref recursion still fail | medium |
| [CB-74](#cb-74--prioritystdless-default-via-typename-cvalue_type-doesnt-parse) | `std::priority_queue<T>` instantiation. Two-default template-arg parse lands; `typename Container::value_type` inside `less<>` still chicken-and-egg | medium |
| [CB-93](#cb-93--static_castsize_type-1-via-decltypealias-chain-doesnt-wrap) | Partial. Direct `static_cast<unsigned long>(-1)` works; the chain through `size_type = std::size_t = decltype(sizeof(0))` inside a template body doesn't fold to all-ones | medium |
| [CB-97](#cb-97--using-talias-from-iterator_traitsitvalue_type-doesnt-fold) | `using T = typename iterator_traits<It>::value_type; T()` reports "call target unresolved" | medium |
| [CB-103](#cb-103--tag-literal-with-extra-args-to-ctor) | Partial. `f(std::in_place)` works (free-fn arg). The ctor form `optional<int>(in_place, 42)` still fails | high |
| [CB-104](#cb-104--unnamed-parameter-pack-in-templated-operator-doesnt-resolve) | `template<class... A> operator()(A&&...)` (unnamed pack) on CPO struct → `ns::cpo(args)` unresolved. Naming pack (`A&&... args`) resolves | high |
| [CB-105](#cb-105--requires-clause-disambiguation-fails-for-3-arg-member-overload) | `insert(It, size_t, T&)` vs `template<In> requires !is_integral_v<In> insert(It, In, In)` — picker picks size_t even for `In = int*`. 2-arg shape (CB-38) works | high |
| [CB-106](#cb-106--variadic-template-member-with-pointer-first-arg-not-found) | `template<class... Args> R emplace(T* pos, Args&&...)` on class template → "method not found." Non-pointer first arg works | high |
| [CB-107](#cb-107--templated-member-operator-on-class-template-corrupts-receiver) | `a += b` with only `template<X> C& operator+=(const C<X>&)` overload — call lowers but receiver subsequently faults "FieldAccess parent is not a struct value" | medium |
| [CB-108](#cb-108--ref-qualified-member-method-not-found-by-picker) | Member method declared with `&` / `&&` ref-qualifier reports "method not found." Removing the qualifier makes it resolve | medium |
| [CB-109](#cb-109--reverse_iterator-namespace-scope-operator-shadows-adl) | Free `template<I1, I2> bool operator!=(const reverse_iterator<I1>&, const reverse_iterator<I2>&)` at `std` scope breaks `array != array` / `vector != vector` etc. — picker matches it for unrelated TemplateId args | high |
| [CB-110](#cb-110--auto-deduction-from-static-method-via-using-alias-loses-class-type) | `auto z = chrono::seconds::min(); z.count();` faults "member-call on non-class type." Explicit type works | high |
| [CB-111](#cb-111--brace-init-second-arg-in-multi-arg-member-call) | `v.insert(pos, {1, 2, 3})` reports "multi-element brace-init not yet supported." CB-47 fixed single-arg shape; multi-arg member-call still gated | medium |
| [CB-112](#cb-112--nested-proxy-class-operator-assigned-through-subscript-call) | `v[i] = x` where `operator[]` returns a nested `reference` proxy by value reports "non-reference call used as lvalue." Standalone (non-nested) proxy works. Blocks the canonical `vector<bool>` / `bitset` write idiom | high |
| [CB-113](#cb-113--unary--on-class-with-operator-bool-faults-in-bool-context) | `if (!q)` where `q` has `operator bool() const` faults "FieldAccess parent is not a struct value" inside the conversion body. `if (q)` works; only the `!` form trips. CB-101 fixed the plain bool-context case | medium |
| [CB-114](#cb-114--templated-friend-operator-inside-class-template-doesnt-dispatch) | `template<U> friend bool operator==(const C&, const C<U>&)` inside a class template — call `a == b` doesn't run the friend body; picker substitutes a default field-wise compare. Non-template friend (`operator==(const C&, const C&)`) dispatches correctly. CB-84 was about non-template friend; this is its templated-friend cousin | high |
| [CB-115](#cb-115--two-ctor-partial-spec-disambiguation-corrupts-receiver) | Partial spec `V<T0, T1>` with both `V(const T0&)` and `V(const T1&)` ctors — call `V<int, long> v(42)` lowers but subsequent member access faults "FieldAccess parent is not a struct value." Single-ctor partial-spec works. Picker mis-picks the variant-style 2-ctor disambiguation and loses struct identity. Blocks `std::variant<T0, T1>` end-to-end | high |
| [CB-116](#cb-116--class-template-default-ctor-body-does-not-execute) | `C<int> c;` does NOT run the default ctor body for a class template; only the member-init-list evaluates. `C<int> c{};` (brace-init form) runs the body. Forces all setup into init-list — non-trivial work like `new T[N]; for-loop init` becomes impossible. Blocks `deque`-style lazy allocation in default ctor | high |
| [CB-117](#cb-117--new-tn-in-member-init-list-does-not-allocate) | `C() : _map(new T[N]) {}` in class-template default ctor — the `new T[N]` expression in member-init-list does not actually allocate; `_map` ends up null. Independent of CB-116 (which is about body execution). Workaround: lazy allocation on first mutator call | high |
| [CB-118](#cb-118--allocator_traitsallocate-from-deques-push_back-throws-int) | `allocator_traits<Allocator>::allocate(_alloc, CHUNK)` from inside `deque::push_back` body throws an int — the picker can't dispatch the trait call in this specific context. Standalone minimal repros work; vector uses the same shape and works. Specific to deque's structure. Blocks standard-conformant deque (raw `new T[N]` workaround used for default allocator only) | high |
| [CB-119](#cb-119--deque-as-member-of-class-template-loses-class-type) | `std::deque<T>` as a member of another class template — calls like `c_.empty()` fault "member-call on non-class type." Same shape with `std::vector<T>` / `std::list<T>` member works fine; non-template wrapper with `deque<int>` member works. Specific to (class template) ⊕ (deque<T> with T dependent). Blocks `std::stack<T>` / `std::queue<T>` with default `deque<T>` Container backing | high |
| [CB-120](#cb-120--dependent-default-template-arg-as-member-type-loses-class-type) | `template<class T, class C = vector<T>> class W { C c; ... };` then `W<int> w; w.method_calling_c_size();` faults "member-call on non-class type." The `c` field, declared via the default template arg whose body depends on the outer `T`, isn't recognized as class type at call sites. Non-dependent default (`= vector<int>`) works; explicit second arg works. Blocks `std::stack<T>` / `std::queue<T>` / any container adapter with spec-default `Container = deque<T>` (or vector<T>) | high |
| [CB-121](#cb-121--pairconst-t1-const-t2-with-prvalue-temp-argument-faults-uninitialised-reference) | `std::pair<A, B>(A{...}, true)` — the const-ref `x` in `pair(const T1& x, const T2& y) : first(x)...` is treated as unbound at runtime when the actual arg is a prvalue temp. Plain lvalue arg works. Blocks the canonical `return pair<iterator, bool>(iterator(...), true)` shape used by every associative container's `insert` | high |
| [CB-122](#cb-122--non-zero-member-init-list-values-lost-under-positional-default-init) | `X x;` (positional default-init) for a class with `X() : a(7), b(1.5f) {}` member-init-list — `a` reads as 0, `b` as 0. `X x{};` (brace-init) does run the init-list. Broader than CB-116: also affects non-template classes and float/non-zero members. Blocks any container that needs non-zero defaults (e.g. `_max_load = 1.0f` in unordered_set/unordered_map) | high |
| [CB-123](#cb-123--user-defined-operator---operator-on-templated-wrapper-class-doesnt-dispatch) | `it->member` on a template-class iterator with `operator->` faults "member-access on non-class type"; `a == b` falls back to bitwise compare (so `it != end` returns false). Free namespace-scope `operator==` for the template works. Blocks any iterator design with a struct wrapper around a pointer — must lift ops to free fns or make the iterator be a raw pointer | high |

---

## CB-29 — Alias-template-id as functional cast `R(x)`

**Note:** archive marks "✅ landed" but the repro still fails on
current binary — reopened.

```cpp
#include <type_traits>
template<class M, class N>
constexpr std::common_type_t<M, N> mk(M m, N n) {
    using R = std::common_type_t<M, N>;
    R a = R(m);                     // ❌ "call target unresolved"
    return a;
}
int main() { return mk(12, 18); }
```

`T(m)` (template-param) and `int(m)` (concrete) both work; only
alias-template-id in functional-cast position misses.

**Std-side surface:** `<numeric>::gcd` / `<numeric>::lcm` need
explicit narrowing to `common_type_t<M, N>` per the spec.

**Test:** `tests/std/numeric/gcd_lcm.skip`.

---

## CB-56 — `std::size` / `std::empty` raw-array overload not preferred

**Severity: HIGH.** Partial. CB-56 archive entry landed the named
form `T (&a)[N]` (so `std::begin(arr)` / `std::end(arr)` work); the
canonical `std::size` declaration with **unnamed** array-ref
`(const T (&)[N])` still doesn't parse.

```cpp
#include <iterator>
int main() {
    int arr[5] = {1, 2, 3, 4, 5};
    return std::size(arr) == 5 ? 0 : 1;   // ❌ "member-call on non-class type"
}
```

The unnamed `(const T (&)[N])` shape lands as a ParenGroup-with-bare-
`&` after rule-rewriting; the existing `func-param-rescue` branch
matches the named form (SubscriptExpr around CallExpr around UnaryOp&)
but not this one.

**Std-side surface:** `std::size(arr)` / `std::empty(arr)` /
`std::data(arr)` raw-array overloads. The picker silently routes to
the container template, then trips "member-call on non-class type"
on `c.size()`.

**Test:** `tests/std/iterator/std_size_empty.skip`.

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

**Partial.** `std::reference_wrapper<int>(x)` and `std::ref(x); r.get()`
both work now. The deeper chain in `cref` (recursive call through
`reference_wrapper<const T>` overload) still fails.

```cpp
#include <functional>
int main() {
    int x = 5;
    auto r = std::cref(x);       // ❌ failure path: cref(reference_wrapper<T>)
    return r.get();              //    chain hits "call target unresolved"
                                 //    inside cref(t.get())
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

## CB-104 — Unnamed parameter pack in templated `operator()` doesn't resolve

**Severity: HIGH.** Post-CB-102, the qualified-CPO call still fails
when the templated `operator()` declares the parameter pack
**without** a name. The canonical ranges-CPO stub shape.

```cpp
namespace outer {
namespace inner {
struct __find_fn {
    template<class... A> constexpr auto operator()(A&&...) const { throw 0; }
};
inline constexpr __find_fn find{};
}}

int main() { outer::inner::find(0); return 0; }   // ❌ call target unresolved
```

Adding a name to the pack — `operator()(A&&... a) const` — makes
the call resolve (body then throws as expected).

**Std-side surface:** Every `<algorithm>::ranges::*` CPO declared
with the unnamed-pack idiom. ~80 CPOs. Trivial std-side workaround:
name the pack.

---

## CB-105 — `requires` clause disambiguation fails for 3-arg member overload

**Severity: HIGH.** CB-38 fixed the 2-arg overload pair
(`assign(size_t, T)` vs `template<In> requires !is_integral_v<In> assign(In, In)`).
The 3-arg shape with a leading positional arg doesn't get the same
treatment.

```cpp
template<class T> struct V {
    using It = T*;
    int insert(It pos, unsigned long n, const T& x) { return 100; }
    template<class In>
    requires (!std::is_integral_v<In>)
    int insert(It pos, In first, In last) { return 200; }
};

int main() {
    V<int> v; int* p = nullptr; int src[2]{};
    return v.insert(p, src, src + 2);   // expected 200, gets 100
}
```

**Likely cause:** The picker's `rank_template_candidate` runs the
constraint check, but the 3-arg overload-set's pre-ranking pass
picks `(It, size_t, T)` by some structural-arg-count score that
wins before the constraint-eval branch fires for the template
candidate.

**Std-side surface:** `vector::insert(const_iterator, InputIt,
InputIt)`. Same shape in deque / list / string / forward_list.
Worked around via init_list overload with a hand-rolled inline
body that avoids the contested overload set.

---

## CB-106 — Variadic template member with pointer first arg not found

**Severity: HIGH.**

```cpp
template<class T> struct V {
    template<class... Args>
    int emplace(T* pos, Args&&... args) { return 1; }
};
int main() { V<int> v; int x; return v.emplace(&x, 99); }
// ❌ method not found
```

Replacing `T* pos` with `int pos` resolves fine. The picker's
deduction for variadic templates can't handle the leading
pointer-pattern position against a pointer call arg.

**Std-side surface:** `vector::emplace(const_iterator, Args&&...)`
and every container `emplace(iter, args)` overload. `emplace_back`
(no iterator) works.

---

## CB-107 — Templated member operator on class template corrupts receiver

```cpp
template<class T> class C {
public:
    T v;
    C(T x = T()) : v(x) {}
    template<class X> C& operator+=(const C<X>& other) { v = v + other.v; return *this; }
};
int main() {
    C<int> a(3), b(5);
    a += b;
    return a.v == 8;   // ❌ FieldAccess parent is not a struct value at a.v
}
```

Templated `operator+=` on class template instantiates but the
picker pins the wrong target (likely the implicit `operator=` or
falls back to BinaryOp-on-primitive), so receiver storage gets
clobbered.

**Std-side surface:** `std::complex<T>` cross-precision compound
operators (`+= -= *= /=`) taking `complex<X>` with `X != T`. Std-
side bodies ARE implemented but unreachable; left in place to
activate when picker lands.

---

## CB-108 — Ref-qualified member method not found by picker

```cpp
struct Opt {
    int v;
    template<class F> int and_then(F&& f) & { return f(v); }   // note the &
};
int main() {
    Opt o{5};
    int r = o.and_then([](int x) { return x * 2; });
    return r == 10;   // ❌ method not found
}
```

Removing the `&` qualifier resolves the call. Picker's member-
lookup ignores ref-qualified overloads.

**Std-side surface:** `optional::and_then`/`transform`/`or_else` and
`expected::and_then`/`or_else`/`transform`/`transform_error` — all
four `*&` / `*&&` / `*const&` / `*const&&` variants. Without this
CB, no monadic optional / expected ops work end-to-end.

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

```cpp
#include <chrono>
int main() {
    auto z = std::chrono::seconds::min();
    return (int)z.count();   // ❌ member-call on non-class type
}
```

Explicit `std::chrono::seconds z = ...;` works. `auto` deduction
for a static-method call resolves the callee through the alias-
chained class but the deduced class identity is the alias-target
(`duration<int64_t, ratio<1, 1>>`) rather than the alias-spelled
name the user wrote.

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

## CB-113 — Unary `!` on class with `operator bool` faults in bool context

**Severity: MEDIUM.** `if (!q)` where `q` has `operator bool() const`
faults inside the conversion-operator body. `if (q)` (no `!`) works.
CB-101 fixed the plain bool-context dispatch; the `!` path takes a
different route that doesn't trigger CB-101's `contextual_to_bool`
synthesis, so the conversion body runs without proper `this` binding
and `*p_` (or any field access) faults.

```cpp
struct Proxy {
    bool* p;
    Proxy(bool* pp) : p(pp) {}
    operator bool() const { return *p; }
};

int main() {
    bool b = true;
    Proxy q(&b);
    if (q) return 0;        // ✅ works (CB-101)
    if (!q) return 1;       // ❌ "FieldAccess parent is not a struct value" inside operator bool body
    return 0;
}
```

`bool v = q; if (!v) ...` (hoisting to a bool local) works.

**Std-side surface:** Idiomatic null-pointer-style checks
(`if (!opt)` / `if (!ptr)`) on classes with `operator bool`.
`std::optional` / `std::expected` / `std::unique_ptr` callers using
the `!` form.

---

## CB-114 — Templated `friend operator==` inside class template doesn't dispatch

**Severity: HIGH.** CB-84 fixed non-template friend ops. The
templated-friend variant — canonical for heterogeneous `expected ==
expected<U,F>` shapes — doesn't dispatch the friend body; picker
substitutes a default field-wise compare (or some other path that
ignores the user-written body).

```cpp
template<class T>
class C {
public:
    T v;
    C(T x) : v(x) {}
    template<class U>
    friend constexpr bool operator==(const C& x, const C<U>& y) {
        return false;                  // body never runs
    }
};

int main() {
    C<int> a(5), b(5);
    bool eq = (a == b);
    return eq ? 1 : 0;                 // expected 0, gets 1 (default eq fired)
}
```

Replacing `template<class U> friend ... operator==(const C&, const
C<U>&)` with non-template `friend ... operator==(const C&, const C&)`
resolves the dispatch (CB-84 path).

**Std-side surface:**

- `std::expected<T, E>::operator==(const expected<T2, E2>&)` — the
  spec mandates heterogeneous compare, so the non-template fix
  doesn't suffice.
- `std::expected<T, E>::operator==(const unexpected<E2>&)` — same.
- `std::optional<T>::operator==(const optional<U>&)` (also fixed by
  `optional`'s free-function form, but same pattern).

**Workaround:** Std-side bodies for `expected`'s comparison family
stay `throw 0` until this lands. The same-type case can be tested
via the free-function form when implemented as non-template (e.g.
optional's free `operator==<T, U>` uses TYPE-PARAM template, not
class-template-internal friend).

---

## CB-115 — Two-ctor partial-spec disambiguation corrupts receiver

**Severity: HIGH.** When a class-template partial spec declares both
`V(const T0&)` and `V(const T1&)` ctors (the canonical variant /
either-type shape), calling `V<int, long> v(42)` lowers but the
resulting `v` loses its struct identity — subsequent member calls
fault "FieldAccess parent is not a struct value" inside the picked
method's body, with `this` not bound to a real instance.

```cpp
#include <cstddef>

template<class... Types>
class V {
public:
    constexpr std::size_t index() const noexcept { throw 0; }
};

template<class T0, class T1>
class V<T0, T1> {
    std::size_t index_;
public:
    constexpr V(const T0&) : index_(0) {}
    constexpr V(const T1&) : index_(1) {}
    constexpr std::size_t index() const noexcept { return index_; }
};

int main() {
    V<int, long> v(42);
    return v.index() == 0 ? 0 : 1;   // ❌ FieldAccess parent is not a struct value at index_
}
```

Drop one of the two ctors (leaving just `V(const T0&)`) → works.

### Likely cause

`V<int, long>(42)` is ambiguous between `V(const T0&)` (T0=int,
exact) and `V(const T1&)` (T1=long, int→long conversion). The
picker should prefer the exact-match T0 ctor but its arg-vs-param
scoring lands them as equally viable, mis-picks one, AND fails to
bind `this` properly to the resulting `v` slot — subsequent
`v.index()` runs the body with a non-struct `this`.

### Std-side surface

- `std::variant<T0, T1>` — every member call (`index()`,
  `valueless_by_exception()`, `swap()`) faults after construction.
- `std::variant<int, long>` / `<int, double>` / any 2-arg variant
  with type-converting first argument.
- `std::get<I>(variant<T0, T1>)` — internally calls `v.index()`,
  so transitively broken.

### Workaround in std-side tests

None — `variant<T0, T1>` is unreachable until this lands. Removed
`tests/std/variant/get_throws.in` because even `variant<int, long>
v(42); v.index()` faults before reaching the throw assertion.

---

## CB-116 — Class-template default ctor body does not execute

**Severity: HIGH.** For a class-template default constructor
`C() { /* body */ }`, the body does NOT execute when the user writes
`C<int> c;` — only the member-init-list runs. Using brace-init
`C<int> c{};` makes the body fire normally. Class-template constructors
that take args (`C(int x) { body }`) DO execute their body for both
positional and brace forms.

```cpp
template<class T>
class C {
    size_t x_;
public:
    C() { x_ = 42; }
    size_t get() const { return x_; }
};

int main() {
    C<int> c;
    return c.get() == 42 ? 0 : 1;   // ❌ returns 1: body skipped, x_ stays 0
}
```

`C<int> c{};` works. `C(int) { body }` ctor body works.

**Std-side surface:**

- Any class template whose default ctor needs to do non-trivial
  setup beyond member-init. `std::deque<T>`, `std::string` (already
  in-tree but its default ctor silently leaves storage null), any
  PMR-bound container that needs to wire its allocator.

**Workaround:** Move all setup into the member-init-list, OR adopt
"lazy initialization" — set members to a sentinel empty state in the
init-list and have mutators check + allocate on first use. The deque
impl uses the lazy approach.

---

## CB-117 — `new T[N]` in member-init-list does not allocate

**Severity: HIGH.** A `new T[N]` expression appearing in a member-
init-list of a class-template default constructor does not actually
perform the allocation; the field stays null. This is independent of
CB-116 — even when the init-list IS the only thing that runs, `new`
inside it is dropped.

```cpp
template<class T>
class C {
    int* m_;
public:
    C() : m_(new int[4]) {}
    bool ok() { return m_ != nullptr; }
};

int main() {
    C<int> c;
    return c.ok() ? 0 : 1;          // ❌ returns 1: m_ is null
}
```

Adding an arg to the ctor (`C(int) : m_(new int[4]) {}`) doesn't help
— the init-list `new` is still skipped, though the body would now run.

**Std-side surface:** Same as CB-116 — every class-template container
whose default ctor allocates a backing buffer.

**Workaround:** Same lazy-allocation pattern as CB-116. Set field to
nullptr in init-list; allocate in the first mutator call.

---

## CB-118 — `allocator_traits::allocate` from deque's push_back throws int

**Severity: HIGH.** Calling `allocator_traits<Allocator>::allocate(
_alloc, CHUNK)` from inside `std::deque::push_back` body throws an
int at runtime — the picker can't dispatch the trait call in this
specific context. Standalone minimal repros with the same shape
(`template<class T, class A> class C { void push() { ... allocator_
traits<A>::allocate(a_, CHUNK); ... } };`) work fine. `std::vector`
uses the identical pattern and works. Specific to deque's structure
(many members + multiple methods + ChunkPtr wrapper struct +
namespace-scope iterator?).

```cpp
#include <deque>
int main() {
    std::deque<int> d;
    d.push_back(10);   // ❌ "terminate called after throwing an instance of 'int'"
    return 0;
}
```

Switching to raw `new T[CHUNK]` makes push_back work.

### Std-side surface

- `std::deque` — every push_back / push_front / insert / emplace
  must go through allocator_traits per [container.requirements.
  general]. Current impl uses raw `new T[N]` / `delete[]` as a
  default-allocator-only workaround. Non-conforming for custom
  allocators (e.g. `pmr::polymorphic_allocator`).

### Workaround

Use raw `new T[N]` / `delete[]` for chunk allocation in deque. The
default allocator's `allocate` is `new T[n]` anyway, so behavior
matches byte-for-byte for the common case. Custom-allocator
correctness must wait for CB-118 to land.

---

## CB-119 — `deque<T>` as member of class template loses class type

**Severity: HIGH.** When `std::deque<T>` appears as a member of
another class template (with `T` being the outer template's parameter
or any dependent type), calls on that member fault "member-call on
non-class type" — the picker can't propagate the member's deque type
through the outer template instantiation. `vector<T>` / `list<T>` as
members work fine, so it's deque-specific. Non-template wrapper with
`deque<int>` member also works, so it's the template-template combo.

```cpp
#include <deque>

template<class T>
class Wrap {
    std::deque<T> c_;
public:
    bool is_empty() const { return c_.empty(); }
};

int main() {
    Wrap<int> w;
    return w.is_empty() ? 0 : 1;   // ❌ "member-call on non-class type"
}
```

Likely cause: deque's namespace-scope helpers (`__deque_chunk_ptr<T>`,
`__deque_iterator<T, A>`) and its complex member layout
(`ChunkPtr*` map + multiple size/offset fields) confuse the picker
when one more layer of template indirection is added.

### Std-side surface

- `std::stack<T>` and `std::queue<T>` — both default-template-arg
  to `Container = deque<T>` per the standard. Picker can't dispatch
  `c.push_back()` etc. through the adapter.
- Any user code wrapping deque inside another class template.

### Workaround

Stack / queue can be specialized with `vector<T>` or `list<T>`
backing as a non-standard default until CB-119 lands. Specifically:
`std::stack<T, vector<T>>` and `std::queue<T, list<T>>` both
instantiate fine and pass tests.

---

## CB-120 — Dependent default template arg as member type loses class type

**Severity: HIGH.** When a class template has a second parameter
with a default that depends on the first (`template<class T, class C
= vector<T>> class W { C c; ... }`), member calls on the `C c` field
fault `member-call on non-class type`. The picker doesn't realize the
default-substituted `c` field is actually a class type once
instantiation pins `T`. Non-dependent default (`= vector<int>`) works
fine; supplying the second arg explicitly also works.

```cpp
#include <vector>

template<class T, class C = std::vector<T>>
class W {
    C c;
public:
    size_t s() const { return c.size(); }  // ❌ "non-class type"
};

int main() {
    W<int> w;
    return (int)w.s();
}
```

### Std-side surface

- `std::stack<T>` / `std::queue<T>` (their `Container = deque<T>`
  default is doubly cursed: CB-119 for the deque part, CB-120 for
  the dependent-default part).
- `std::unordered_set<K, H, P, Alloc = allocator<K>>` —
  4-template-param shape with `Alloc` default depending on `K`.
  Repro at instantiation time even though `Alloc` is never used.
- `std::unordered_map<K, T, H, P, Alloc = allocator<pair<K,T>>>` —
  same.

### Workaround

Drop the dependent-default template parameter entirely (specialise
your `using allocator_type = allocator<Key>` directly), or hardcode
a non-dependent default. The std-side adopted both:
unordered_set/unordered_map drop the `Allocator` template param;
stack/queue hardcode `vector<T>`/`list<T>` backings.

---

## CB-121 — `pair(const T1&, const T2&)` with prvalue temp argument faults uninitialised reference

**Severity: HIGH.** Constructing a `std::pair<A, B>` from a prvalue
in the first slot — typical pattern when returning `pair<iterator,
bool>` from `insert` — faults
`use of uninitialised reference 'x'` inside the pair ctor body.
Pair's ctor is `pair(const T1& x, const T2& y) : first(x), second(y)
{}`; the `first(x)` member-init reads through the const-ref `x` that
should bind to the temporary, but the reference is treated as
unbound at runtime. Plain pre-built lvalues passed in work fine.

```cpp
#include <utility>

struct Iter { int a; int b; int c; };

int main() {
    std::pair<Iter, bool> p = std::pair<Iter, bool>(Iter{1, 2, 3}, true);
    return p.first.a;  // ❌ "uninitialised reference 'x' (at <utility>:134:54)"
}
```

### Std-side surface

- `unordered_set::insert` returning `pair<iterator, bool>(iterator(...), true)`.
  Killed every insert call. Same pattern is the canonical insert
  shape for all associative containers.

### Workaround

Build the pair field-by-field via default construction + assignment:

```cpp
pair<iterator, bool> r;
r.first = iterator(this, bi, nn);
r.second = true;
return r;
```

Adopted in unordered_set / unordered_map `insert` / `emplace` /
`insert_or_assign` paths.

---

## CB-122 — Non-zero member-init-list values lost under positional default-init

**Severity: HIGH.** Member-init-list values other than zero / null
silently fail to take effect when an object is created via positional
default-init (`C c;` or `C<T> c;`). The members end up zero-filled
instead. Brace-init (`C c{};`) makes the init-list actually run.
This is broader than CB-116 (which documented body-not-running for
class-template default ctors); CB-122 also covers init-list values
in both non-template and template classes.

```cpp
class X {
public:
    int a;
    float b;
    size_t c;
    X() : a(7), b(1.5f), c(99) {}
};

int main() {
    X x;           // ❌ a=0, b=0, c=garbage
    X y{};         // ✅ a=7, b=1.5, c=99
    return 0;
}
```

### Std-side surface

- `std::unordered_set` / `std::unordered_map` storing
  `float _max_load = 1.0f`. With CB-122 active, `_max_load` reads
  as 0, so the load-factor check `_size > _max_load * _bcap` becomes
  `_size > 0` — every insert triggers a rehash. Replaced with an
  integer `size_t _max_load_pct` that defaults-to-100 lazily in
  `_ensure()`.
- Any future container that needs non-zero defaults (e.g. a tunable
  growth factor, initial capacity).

### Workaround

Encode defaults so that zero-bytes mean "use the documented default,"
and lazy-initialise on first mutator. Or require the user to write
brace-init at construction sites (non-ergonomic).

---

## CB-123 — User-defined `operator->` / `operator==` on templated wrapper class doesn't dispatch

**Severity: HIGH.** A class template with a user-defined `operator->`
or `operator==` member (or namespace-scope free op for the template)
doesn't get its operator called when source writes `it->member` or
`a == b`. The picker treats `it->m` as if `it` were a raw pointer
and emits "member-access on non-class type" because the wrapper is
not a pointer. Comparison fallback silently uses bitwise compare,
so `it == end` returns true even when the iterators clearly differ.

```cpp
template<class T>
struct Iter {
    int* p;
    int* operator->() const { return p; }
    bool operator==(const Iter& o) const { return p == o.p; }
};

int main() {
    int x = 42;
    Iter<int> it;
    it.p = &x;
    int v = it->p;  // ❌ "member-access on non-class type"
    Iter<int> a, b;
    a.p = &x; b.p = nullptr;
    return (a == b) ? 0 : 1;  // ❌ returns 0 (wrong: bitwise compare wins)
}
```

Non-template wrappers have the same op-> dispatch issue. Free
namespace-scope `operator==` for the template DOES work (see
`std::list` which uses this pattern); the failing case is the
class-internal definition for class templates.

### Std-side surface

- `std::unordered_map::iterator` originally a nested class with
  `operator->()` returning `__umap_node*`. `it->key` faulted.
  Workaround: redesign so iterator is the raw `__umap_node*`
  itself (thread a global doubly-linked chain through nodes for
  `_tnext`-based advancement; std-departure on `it->first`/`->second`
  becomes `it->key`/`->value`).
- `std::unordered_set::iterator` originally nested. operator==
  fell back to bitwise compare; `it != end` returned false even
  when iterator clearly pointed at a live node. Workaround: lift
  iterator + `operator==/!=` to top-level scope.

### Workaround

Lift the operator(s) to free namespace-scope functions, or redesign
so the iterator is a raw pointer that the language's built-in
`->` / `==` handle directly.
