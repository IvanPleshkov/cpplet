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
| [CB-7](#cb-7--free-function-template-called-with-an-explicit-template-argument) | `f<T>(args)` — explicit template arg in a function call — never dispatches | **critical** |
| [CB-8](#cb-8--forwarding-via-static_castt-loses-the-argument-value) | `static_cast<T&&>(x)` in a forwarding template loses the actual value (returns 0) | **critical** |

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

```cpp
namespace n {
template<class T> constexpr T identity(T x) noexcept { return x; }
}
int main() {
    int x = 7;
    return n::identity<int>(x);   // EXPLICIT template arg fails
    // return n::identity(x);     // implicit deduction works
}
```

Tree-interp output:

```
cpplet: tree-interp: placeholder hit: call target unresolved (at 6:12)
```

Implicit deduction (`n::identity(x)`) returns `7`. The same call with an
explicit template argument (`n::identity<int>(x)`) never dispatches.

**Blocks (critical, affects almost every std header):**

- `std::get<I>(p)` / `std::get<T>(p)` — pair, tuple, array, variant
- `std::forward<T>(x)` — pervasive
- `std::move<T>(x)` (rare, usually implicit)
- `std::make_unique<T>(args...)`, `std::make_shared<T>(args...)`
- `std::launder<T>(p)`, `std::bit_cast<T>(x)`
- Almost every factory function in `<memory>` / `<utility>` / `<bit>`

This single blocker prevents writing tests for **most** std features.
Highest-impact item on the list.

## CB-8 — Forwarding via `static_cast<T&&>(x)` loses the argument value

```cpp
namespace n {
template<class T1, class T2>
struct P { T1 first; T2 second; constexpr P(T1 a, T2 b) : first(a), second(b) {} };
template<class T1, class T2>
constexpr P<T1, T2> make_p(T1&& t, T2&& u) {
    return P<T1, T2>(static_cast<T1&&>(t), static_cast<T2&&>(u));
}
}
int main() {
    auto p = n::make_p(7, 99);
    return p.first;   // expected 7, gets 0
}
```

`make_p` returns a `P` whose `first` is **0**, not the passed-in `7`.
The same pattern with by-value parameters (no `T&&` + `static_cast`)
returns `7` correctly:

```cpp
template<class T1, class T2>
constexpr P<T1, T2> make_p(T1 t, T2 u) {   // ← by value
    return P<T1, T2>(t, u);
}
```

That confirms the loss happens inside the `T&& → static_cast<T&&>`
forwarding chain itself.

**Blocks (critical):**

- `std::make_pair(a, b)` — observed exact failure
- Anything using `std::forward` (which is exactly this static_cast)
- All emplace-style functions across `<memory>`, `<vector>`, `<list>`,
  `<map>`, etc.

Together with [CB-7](#cb-7), forwarding is fundamentally broken in the
tree-interp, which gates the vast majority of std value-passing paths.

---

## Severity grouping

**Critical (blocks majority of std):**
- CB-7 — explicit template args on free function templates
- CB-8 — perfect-forwarding via `static_cast<T&&>`

**High (blocks specific large surfaces):**
- CB-1 — `T()` value-init for primitives → all `length`-style char_traits, default-fill containers
- CB-3 — static-method on specialisation via `#include` → direct user-side `Traits::*` access
- CB-4 + CB-5 + CB-6 — bit-width of `T` inside template → all of `<bit>`

**Medium (idiomatic test-side, workaround via local var possible):**
- CB-2 — C-style cast around member call

## Per-header impact (cross-reference)

| Header | Blocked by |
|--------|-----------|
| `<string_view>` | CB-1 (Traits::length body), CB-3 (direct Traits use) — see [string_view.md](string_view.md) |
| `<bit>` | CB-4 + CB-5 + CB-6 (cannot express bit width of T) — see [bit.md](bit.md) |
| `<utility>` | CB-7 (`get<I>`, `get<T>`, `make_pair` is partially impacted by CB-8) — see [utility.md](utility.md) |
| `<memory>` (smart pointers) | CB-7 (`make_unique<T>`, `make_shared<T>`), CB-8 (emplace, in_place) |
| `<vector>::emplace_back` / `<vector>::push_back(T&&)` | CB-8 |
| `<tuple>`, `<variant>`, `<array>` | CB-7 (`get<I>`) |

Resolving **CB-7 + CB-8** alone would unblock the largest fraction of
the std surface. After those, CB-1 unlocks `<string_view>`. CB-4/5/6
together unlock `<bit>`. CB-3 unlocks direct `char_traits` testing.
