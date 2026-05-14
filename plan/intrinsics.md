# Intrinsics required for std

A list of all compiler intrinsics and fundamental types/constructs the
compiler must support so the headers in `std/` parse and work
correctly. Most rows are unimplemented today — this file is the
tracking surface for the **B4.5 standard-concept-library** work and
the runtime-side intrinsics that come later. As each intrinsic lands,
flip its Status cell.

**Legend**:
- ✅ implemented per the standard
- 🟡 partially implemented / simplified (deviation from the standard, but
  works for common cases)
- ❌ not implemented
- ➖ not applicable (e.g. removed from the standard before our target
  version)

Every name below is actually used inside `std/*` headers. If an
intrinsic is missing — the compiler must either handle it as a built-in
or refuse to compile the header.

---

## 1. Type-traits intrinsics (compile-time)

Most `<type_traits>` rely on these builtins. In nearly every case they
are compile-time boolean predicates over types.

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ❌ | `__is_enum(T)` | `is_enum` | `true` if `T` is an enum |
| ❌ | `__is_union(T)` | `is_union` | `true` if `T` is a union |
| ❌ | `__is_class(T)` | `is_class` | `true` if `T` is a class/struct (not a union) |
| ❌ | `__is_trivial(T)` | `is_trivial` | trivially-constructible and trivially-copyable |
| ❌ | `__is_trivially_copyable(T)` | `is_trivially_copyable` | trivially copyable |
| ❌ | `__is_standard_layout(T)` | `is_standard_layout` | standard layout |
| ❌ | `__is_empty(T)` | `is_empty` | empty class |
| ❌ | `__is_polymorphic(T)` | `is_polymorphic` | has virtual functions |
| ❌ | `__is_abstract(T)` | `is_abstract` | has a pure virtual member |
| ❌ | `__is_final(T)` | `is_final` | declared `final` |
| ❌ | `__is_aggregate(T)` | `is_aggregate` | aggregate type |
| ❌ | `__is_base_of(Base, Derived)` | `is_base_of` | `Base` is a base of `Derived` |
| ❌ | `__is_convertible_to(From, To)` | `is_convertible` | `From` is convertible to `To` |
| ❌ | `__is_scoped_enum(T)` | `is_scoped_enum` | `enum class` |
| ❌ | `__is_layout_compatible(T, U)` | `is_layout_compatible` | layout-compatible |
| ❌ | `__is_pointer_interconvertible_base_of(Base, Derived)` | `is_pointer_interconvertible_base_of` | pointer-interconvertible base |
| ❌ | `__is_constructible(T, Args...)` | `is_constructible` | `T(Args...)` is valid |
| ❌ | `__is_trivially_constructible(T, Args...)` | `is_trivially_constructible` | trivially constructible |
| ❌ | `__is_nothrow_constructible(T, Args...)` | `is_nothrow_constructible` | nothrow constructible |
| ❌ | `__is_assignable(T, U)` | `is_assignable` | `T = U` is valid |
| ❌ | `__is_trivially_assignable(T, U)` | `is_trivially_assignable` | trivially assignable |
| ❌ | `__is_nothrow_assignable(T, U)` | `is_nothrow_assignable` | nothrow assignable |
| ❌ | `__is_trivially_destructible(T)` | `is_trivially_destructible` | trivially destructible |
| ❌ | `__has_virtual_destructor(T)` | `has_virtual_destructor` | has a virtual destructor |
| ❌ | `__has_unique_object_representations(T)` | `has_unique_object_representations` | trivially copyable + one representation |
| ❌ | `__reference_constructs_from_temporary(T, U)` | `reference_constructs_from_temporary` | C++23 |
| ❌ | `__reference_converts_from_temporary(T, U)` | `reference_converts_from_temporary` | C++23 |
| ❌ | `__underlying_type(T)` | `underlying_type` | underlying type of `enum` |
| ❌ | `__make_integer_seq<Tmpl, T, N>` | `make_integer_sequence` | expands `0..N-1` into a pack |
| ❌ | `__alignof(T)` | `aligned_union` | alignment of `T` (usually equivalent to `alignof`) |

---

## 2. Source location & diagnostics

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ❌ | `__builtin_FILE()` | `<source_location>` | string literal with the file name |
| ❌ | `__builtin_FUNCTION()` | `<source_location>` | string literal with the function name |
| ❌ | `__builtin_LINE()` | `<source_location>` | line number |
| ❌ | `__builtin_unreachable()` | `<utility>` (`std::unreachable`) | UB if reached |

---

## 3. Address / object lifetime

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ❌ | `__builtin_addressof(x)` | `<memory>`, `<utility>`, `<functional>` | `&x` bypassing `operator&` |

---

## 4. Variadic functions

| Status | Intrinsic / type | Used in | Semantics |
|--------|------------------|---------|-----------|
| ❌ | `__builtin_va_list` | `<cstdarg>` | the `va_list` type |
| ❌ | `__builtin_va_start(ap, last)` | `<cstdarg>` | start of variadic arguments |
| ❌ | `__builtin_va_end(ap)` | `<cstdarg>` | end |
| ❌ | `__builtin_va_arg(ap, T)` | `<cstdarg>` | fetch the next argument of type `T` |
| ❌ | `__builtin_va_copy(dst, src)` | `<cstdarg>` | copy a va_list |

---

## 5. Floating-point special values

Required for `<limits>` and `<cmath>`:

| Status | Intrinsic | Type | Used by |
|--------|-----------|------|---------|
| ❌ | `__builtin_huge_val()` | `double` | `numeric_limits<double>::infinity()`, `HUGE_VAL` |
| ❌ | `__builtin_huge_valf()` | `float` | `numeric_limits<float>::infinity()`, `HUGE_VALF` |
| ❌ | `__builtin_huge_vall()` | `long double` | `numeric_limits<long double>::infinity()`, `HUGE_VALL` |
| ❌ | `__builtin_inff()` | `float` | `INFINITY` macro |
| ❌ | `__builtin_nan(s)` | `double` | `numeric_limits<double>::quiet_NaN()`, `NAN` |
| ❌ | `__builtin_nanf(s)` | `float` | `numeric_limits<float>::quiet_NaN()` |
| ❌ | `__builtin_nanl(s)` | `long double` | `numeric_limits<long double>::quiet_NaN()` |
| ❌ | `__builtin_nans(s)` | `double` | `numeric_limits<double>::signaling_NaN()` |
| ❌ | `__builtin_nansf(s)` | `float` | `numeric_limits<float>::signaling_NaN()` |
| ❌ | `__builtin_nansl(s)` | `long double` | `numeric_limits<long double>::signaling_NaN()` |

---

## 6. Coroutines

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ❌ | `__builtin_coro_promise(addr, align, from_promise)` | `<coroutine>` (`coroutine_handle::from_promise`) | bridge between promise and frame |

Full keyword support is also required:
- ❌ `co_await`, `co_yield`, `co_return`
- ❌ `coroutine_traits`/`coroutine_handle` ABI

---

## 7. Extended floating-point types (C++23 `<stdfloat>`)

These are **types**, not intrinsics, but the compiler must recognize
them:

| Status | Type | Used as |
|--------|------|---------|
| ❌ | `_Float16` | `std::float16_t` |
| ❌ | `_Float32` | `std::float32_t` |
| ❌ | `_Float64` | `std::float64_t` |
| ❌ | `_Float128` | `std::float128_t` |
| ❌ | `__bf16` | `std::bfloat16_t` |

---

## 8. Language features (in addition to intrinsics)

The compiler must support:

### Basics
- ✅ `constexpr`, `consteval`, `constinit`
- ✅ `alignof`, `alignas`
- ✅ `decltype`, `decltype(auto)`
- ✅ `typename` in dependent contexts
- ✅ `nullptr`, `nullptr_t`
- ✅ `noexcept` (both as an operator and a specifier)
- ✅ Template alias `using`
- ✅ Variadic templates (`template<class... T>`, `sizeof...`, fold expressions)
- ✅ Trailing return type `-> T`
- 🟡 `auto` in parameters and return types
- ❌ Generic lambdas (`[](auto x) { ... }`)
- ❌ Init-captures (`[x = std::move(y)]`)
- 🟡 Structured bindings (`auto [a, b] = pair;`)
- 🟡 Designated initializers (`{ .x = 1, .y = 2 }`)
- ❌ `if constexpr`, `if consteval`
- ❌ Inline variables (`inline constexpr int x = 5;`)
- ✅ `[[nodiscard]]`, `[[noreturn]]`, `[[deprecated]]`, `[[maybe_unused]]`, `[[fallthrough]]`, `[[likely]]`, `[[unlikely]]`, `[[no_unique_address]]`

### Concepts (C++20)
- ✅ `concept` keyword
- ✅ `requires` clauses
- ✅ `requires` expressions with `requires { ... }`
- ❌ Abbreviated templates via `auto` parameters with concepts

### Three-way comparison (C++20)
- ❌ `operator<=>`
- ❌ `= default` for `<=>` and `==`
- ❌ `compare_three_way`, `partial_ordering`, `weak_ordering`, `strong_ordering` (provided by `<compare>`)

### Modules (C++20/23)
- ❌ `module;` (global module fragment)
- ❌ `export module name;`
- ❌ `export`, `export import`
- ❌ `import X;`, `import <header>;`, `import "header";`
- ❌ Header units (`import <vector>;`)
- ❌ BMI/PCM emission and consumption

### Coroutines (C++20)
- ❌ `co_await`, `co_yield`, `co_return`
- ❌ Awaitable protocol (`await_ready`/`await_suspend`/`await_resume`)
- ❌ Promise type protocol

### C++23-specific
- ❌ Multidimensional subscript `arr[1, 2, 3]`
- ❌ `static operator()` in classes
- ❌ `auto(x)` cast
- ❌ `if consteval`
- ❌ `[[assume(expr)]]`
- ❌ Deducing `this` (`auto&& self` in members)
- ❌ Floating-point literal suffixes (`f16`, `f32`, `f64`, `f128`, `bf16`)
- ❌ `size_t` literal `0zu`/`0z`
- ❌ `#elifdef`, `#elifndef`, `#warning`

---

## 9. What's needed for real function bodies (runtime support)

If you ever implement actual function bodies (rather than the `throw 0`
stubs):

### Memory
- ❌ `__builtin_memcpy`, `__builtin_memmove`, `__builtin_memset` — or external `memcpy`/etc
- ❌ `__builtin_alloca` — for VLA
- ❌ `operator new` / `operator delete` — usually library functions

### Atomic
- ❌ `__atomic_load_n`, `__atomic_store_n`, `__atomic_exchange_n`
- ❌ `__atomic_compare_exchange_n`, `__atomic_compare_exchange`
- ❌ `__atomic_fetch_add`, `__atomic_fetch_sub`, `__atomic_fetch_and`, `__atomic_fetch_or`, `__atomic_fetch_xor`
- ❌ `__atomic_thread_fence`, `__atomic_signal_fence`
- ❌ `__atomic_is_lock_free`, `__atomic_always_lock_free`

### Bit operations (`<bit>`)
- ❌ `__builtin_clz`, `__builtin_clzl`, `__builtin_clzll` — count leading zeros
- ❌ `__builtin_ctz`, `__builtin_ctzl`, `__builtin_ctzll` — count trailing zeros
- ❌ `__builtin_popcount`, `__builtin_popcountl`, `__builtin_popcountll`
- ❌ `__builtin_bswap16`, `__builtin_bswap32`, `__builtin_bswap64`
- ❌ `__builtin_bit_cast(T, x)` — for constexpr `bit_cast`
- ❌ `__builtin_rotateleft8/16/32/64`, `__builtin_rotateright8/16/32/64`

### Math (`<cmath>`)
- ❌ `__builtin_isnan`, `__builtin_isinf`, `__builtin_isfinite`, `__builtin_isnormal`
- ❌ `__builtin_signbit`, `__builtin_fpclassify`
- ❌ `__builtin_sqrt`, `__builtin_pow`, `__builtin_exp`, `__builtin_log`, etc.
- ❌ `__builtin_fabs`, `__builtin_copysign`

### Stacktrace (`<stacktrace>`)
- ❌ Platform-specific backtrace API (libunwind, `_Unwind_Backtrace`, etc.)

### TLS / threads
- ❌ `__thread` or `thread_local` storage support
- ❌ `__cxa_thread_atexit`
- ❌ pthread/Win32 thread API

### Exceptions
- ❌ `__cxa_throw`, `__cxa_catch`, `__cxa_rethrow`, `__cxa_allocate_exception`, `__cxa_free_exception`
- ❌ `__cxa_current_exception_type`, `__cxa_get_globals`
- ❌ Personality routine, EH tables

---

## 10. Where each intrinsic is used (cross-reference)

| Header | Dependencies |
|--------|--------------|
| `<type_traits>` | every `__is_*`, `__has_*`, `__underlying_type` |
| `<utility>` | `__builtin_unreachable`, `__make_integer_seq` |
| `<memory>` | `__builtin_addressof` |
| `<functional>` | `__builtin_addressof` |
| `<source_location>` | `__builtin_FILE/FUNCTION/LINE` |
| `<cstdarg>` | `__builtin_va_*` |
| `<limits>`, `<cmath>` | `__builtin_huge_val*`, `__builtin_nan*`, `__builtin_inff` |
| `<coroutine>` | `__builtin_coro_promise` |
| `<stdfloat>` | `_Float16/32/64/128`, `__bf16` |
| `<bit>` (for the real implementation) | `__builtin_clz/ctz/popcount/bswap`, `__builtin_bit_cast` |
| `<atomic>` (for the real implementation) | `__atomic_*` family |

---

## 11. Minimum set for parsing all headers

If the goal is just to **parse** all 112 headers (even if the bodies do
nothing), you need sections 1–7 (`__is_*`, `__has_*`,
`__builtin_FILE/LINE/FUNCTION/addressof/va_*/unreachable/coro_promise`,
`_Float*`, `__bf16`).

For **runtime support** you additionally need section 9.

---

## 12. C++26 additions (active under `-DCPPLET26`)

Define `CPPLET26` before including any std header to enable C++26 surface.
This unlocks new headers (`<debugging>`, `<hazard_pointer>`, `<rcu>`,
`<inplace_vector>`, `<linalg>`, `<simd>`, `<text_encoding>`) and additional
declarations gated by `#ifdef CPPLET26` inside existing headers.

### Additional intrinsics

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ❌ | `__is_virtual_base_of(B, D)` | `is_virtual_base_of` | C++26 P2985: `B` is a virtual base of `D` |
| ❌ | `__is_trivially_relocatable(T)` | `is_trivially_relocatable` | C++26 P2786: type is trivially relocatable |
| ❌ | `__is_replaceable(T)` | `is_replaceable` | C++26 P2786 |

`is_within_lifetime` is `consteval` and requires compiler-magic support
(P2641): no specific spelling is fixed yet by ISO — your compiler should
treat `std::is_within_lifetime` as a built-in.

### Language features

- ❌ **Reflection (P2996)**: language-level. Needs `^^` operator and the
  whole reflection facility. Not used by the headers currently.
- ❌ **Pack indexing (P2662)**: `pack...[I]`.
- ❌ **Variadic friends (P2893)**: `friend Ts...;`.
- ❌ **Deleted with reason (P2573)**: `= delete("text")`.
- ❌ **Structured binding pack (P1061)**: `auto [...xs] = ...`.
- ❌ **Trivial relocation (P2786)**: `trivially_relocatable_if_eligible` /
  `replaceable_if_eligible` keywords.

### Runtime requirements

- `<debugging>`: `breakpoint`/`is_debugger_present` need OS/debugger
  detection (ptrace on linux, `IsDebuggerPresent` on Windows, kinfo on
  macOS). For WASM stub: noop / return false.
- `<hazard_pointer>` / `<rcu>`: lock-free retire lists + thread-local
  hazard slot registry. Need atomic CAS already covered by section 9.
- `<simd>`: per-target intrinsics (`__builtin_*_v*` or
  `__attribute__((vector_size(N)))`). For scalar fallback ABI no extras.
- `<linalg>`: pure software BLAS in terms of `<cmath>`. No new
  intrinsics needed if using the scalar reference implementation.
- `std::execution` senders/receivers: pure library, no intrinsics.
