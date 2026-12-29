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
| ✅ | `__is_enum(T)` | `is_enum` | `true` if `T` is an enum |
| ✅ | `__is_union(T)` | `is_union` | `true` if `T` is a union |
| ✅ | `__is_class(T)` | `is_class` | `true` if `T` is a class/struct (not a union) |
| 🟡 | `__is_trivial(T)` | `is_trivial` | conservative: true for built-ins / structs without user-declared ctor/dtor |
| 🟡 | `__is_trivially_copyable(T)` | `is_trivially_copyable` | same conservative path as `__is_trivial` |
| 🟡 | `__is_standard_layout(T)` | `is_standard_layout` | same conservative path |
| ✅ | `__is_empty(T)` | `is_empty` | no own fields + no virtual members |
| ✅ | `__is_polymorphic(T)` | `is_polymorphic` | has virtual members |
| ✅ | `__is_abstract(T)` | `is_abstract` | walks ClassBody for a FuncDecl whose `is_pure_virtual` flag is set (`= 0`) |
| ✅ | `__is_final(T)` | `is_final` | reads ClassDecl's `is_final` (captured when the source spells the contextual `final` keyword) |
| ✅ | `__is_aggregate(T)` | `is_aggregate` | no user-declared ctor + no virtual members |
| ✅ | `__is_base_of(Base, Derived)` | `is_base_of` | walks `Declaration::bases` recursively |
| 🟡 | `__is_convertible_to(From, To)` | `is_convertible` | same-type or derived→base; full conversion ranks deferred |
| ✅ | `__is_scoped_enum(T)` | `is_scoped_enum` | `enum class` / `enum struct` |
| ✅ | `__is_layout_compatible(T, U)` | `is_layout_compatible` | same Declaration / same BuiltinType keyword |
| ✅ | `__is_pointer_interconvertible_base_of(Base, Derived)` | `is_pointer_interconvertible_base_of` | same is-base-of as `__is_base_of` |
| ✅ | `__is_constructible(T, Args...)` | `is_constructible` | SFINAE probe — walks candidate ctors / operator=, ranks each via `conversion_rank`, accepts implicit copy/move ctor + default ctor + aggregate-init |
| ✅ | `__is_trivially_constructible(T, Args...)` | `is_trivially_constructible` | same probe + matched ctor must be `= default` or declaration-only (no user-written body) |
| ✅ | `__is_nothrow_constructible(T, Args...)` | `is_nothrow_constructible` | same probe + matched ctor must carry `noexcept` spec |
| ✅ | `__is_assignable(T, U)` | `is_assignable` | SFINAE probe — walks `operator=` overloads; same-class fast-path covers implicit copy/move-assign |
| ✅ | `__is_trivially_assignable(T, U)` | `is_trivially_assignable` | same probe + operator= must be declaration-only / built-in |
| ✅ | `__is_nothrow_assignable(T, U)` | `is_nothrow_assignable` | same probe + operator= must be `noexcept` |
| 🟡 | `__is_trivially_destructible(T)` | `is_trivially_destructible` | same conservative path as `__is_trivial` |
| ✅ | `__has_virtual_destructor(T)` | `has_virtual_destructor` | scans ClassBody for `virtual` modifier on a DtorDecl/DtorDef |
| 🟡 | `__has_unique_object_representations(T)` | `has_unique_object_representations` | conservatively `true` |
| 🟡 | `__reference_constructs_from_temporary(T, U)` | `reference_constructs_from_temporary` | conservatively `true` (C++23) |
| 🟡 | `__reference_converts_from_temporary(T, U)` | `reference_converts_from_temporary` | conservatively `true` (C++23) |
| 🟡 | `__underlying_type(T)` | `underlying_type` | parser-side intrinsic that folds the CallExpr into `BuiltinType int`. Refinement: honour `enum E : long {}` explicit underlying type — currently every enum is reported as int-backed |
| 🟡 | `__make_integer_seq<Tmpl, T, N>` | `make_integer_sequence` | fold-pass rewrites `__make_integer_seq<Tmpl, T, N>` with literal `N` to `Tmpl<T, 0, 1, …, N-1>`. Direct root-scope use works; the std/utility pattern (`make_integer_sequence` alias instantiated then used through `::value`) needs follow-up — the substituted body is the magic TemplateId but downstream resolution of the alias's RHS isn't yet wired |
| ❌ | `__alignof(T)` | `aligned_union` | not yet routed; covered by the existing `alignof` operator most cases |

---

## 2. Source location & diagnostics

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ✅ | `__builtin_FILE()` | `<source_location>` | folds to a StringLit carrying the input file path interned via `SymbolTable::intern` |
| ✅ | `__builtin_FUNCTION()` | `<source_location>` | folds to a StringLit carrying the enclosing FuncDef's name (the intrinsics walker tracks the cursor) |
| ✅ | `__builtin_LINE()` | `<source_location>` | folds to an `IntegerLit` carrying the call site's line |
| ✅ | `__builtin_unreachable()` | `<utility>` (`std::unreachable`) | folds to an empty Block (no-op at runtime); refinement: route to a host-side terminate |

---

## 3. Address / object lifetime

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| ✅ | `__builtin_addressof(x)` | `<memory>`, `<utility>`, `<functional>` | rewritten at fold-time to `UnaryOp(Amp, x)` — emits a plain IR `AddrOf` without going through any user-defined `operator&` |

---

## 4. Variadic functions

| Status | Intrinsic / type | Used in | Semantics |
|--------|------------------|---------|-----------|
| 🟡 | `__builtin_va_list` | `<cstdarg>` | injected at root scope as a synthetic `Type` Declaration so `using va_list = __builtin_va_list;` resolves; runtime side is a stub (cpplet doesn't model variadic function bodies) |
| 🟡 | `__builtin_va_start(ap, last)` | `<cstdarg>` | injected stub function Declaration; no runtime model |
| 🟡 | `__builtin_va_end(ap)` | `<cstdarg>` | injected stub |
| 🟡 | `__builtin_va_arg(ap, T)` | `<cstdarg>` | injected stub |
| 🟡 | `__builtin_va_copy(dst, src)` | `<cstdarg>` | injected stub |

---

## 5. Floating-point special values

Required for `<limits>` and `<cmath>`:

| Status | Intrinsic | Type | Used by |
|--------|-----------|------|---------|
| ✅ | `__builtin_huge_val()` / `_valf` / `_vall` | infinity (per width) | folds to `FloatLit` carrying host's `infinity()` |
| ✅ | `__builtin_inf` / `_inff` / `_infl` | infinity | folds to `FloatLit` carrying host's `infinity()` |
| ✅ | `__builtin_nan(s)` / `_nanf` / `_nanl` | quiet NaN | folds to `FloatLit` carrying host's `quiet_NaN()` |
| ✅ | `__builtin_nans(s)` / `_nansf` / `_nansl` | signaling NaN | folds to `FloatLit` carrying host's `signaling_NaN()` |

---

## 6. Coroutines

| Status | Intrinsic | Used in | Semantics |
|--------|-----------|---------|-----------|
| 🟡 | `__builtin_coro_promise(addr, align, from_promise)` | `<coroutine>` (`coroutine_handle::from_promise`) | injected stub function Declaration; lands at full B3 coroutine slice |

Full keyword support is also required:
- ❌ `co_await`, `co_yield`, `co_return`
- ❌ `coroutine_traits`/`coroutine_handle` ABI

---

## 7. Extended floating-point types (C++23 `<stdfloat>`)

These are **types**, not intrinsics, but the compiler must recognize
them:

| Status | Type | Used as |
|--------|------|---------|
| ✅ | `_Float16` | `std::float16_t` | recognised as a type keyword by the lexer, lowers to IR `Float(16)` |
| ✅ | `_Float32` | `std::float32_t` | → IR `Float(32)` |
| ✅ | `_Float64` | `std::float64_t` | → IR `Float(64)` |
| ✅ | `_Float128` | `std::float128_t` | → IR `Float(128)` |
| ✅ | `__bf16` | `std::bfloat16_t` | → IR `Float(16)` (same carrier as `_Float16` for v1) |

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
- ✅ `__builtin_memcpy`, `__builtin_memmove`, `__builtin_memset` and the rest of `<cstring>`,
  `__builtin_malloc` / `calloc` / `realloc` / `free`, `__builtin_object_size` (always "unknown"),
  `__builtin_assume_aligned`: rows of the table in src/gnu_builtins.cpp
- ❌ `__builtin_alloca`, `__builtin_frame_address`, `__builtin_return_address`
- ❌ `operator new` / `operator delete` — usually library functions

**The table of src/gnu_builtins.cpp** (#2562, #3462) holds a definition in C++ of each GNU
builtin that g++ and clang++ share. The ones a TU names, and what they call, are put in front
of its declarations, so every backend and every target runs them, and one whose body is
`constexpr` is a constant where its arguments are. A row makes a family: `{s}` stands for the
suffixes (none, `l`, `ll`; none, `f`, `l`), `{U}` / `{S}` / `{F}` for the type. `kOwn` lists the
builtins that the compiler handles itself. `__has_builtin(x)` asks these two lists and nothing
else, so a new builtin goes there first. Unknown on purpose: the printf / scanf family (it needs
the engine of `<cstdio>`), and what only one of the two compilers has.

### Atomic
- ✅ `__atomic_load_n` / `load` / `store_n` / `store` / `exchange_n` / `exchange`
- ✅ `__atomic_compare_exchange_n` / `compare_exchange`, `__atomic_fetch_*`, `__atomic_*_fetch`,
  `__atomic_test_and_set`, `__atomic_clear`, the fences, `__atomic_is_lock_free` /
  `always_lock_free`, and the older `__sync_*`

### Bit operations (`<bit>`)
- ✅ `__builtin_clz` / `ctz` / `clrsb` / `ffs` / `parity` / `popcount` with their `l` and `ll`
  forms, `__builtin_bswap16` / `32` / `64`, `__builtin_add_overflow` / `sub` / `mul` and the typed forms
- ❌ `__builtin_rotateleft8/16/32/64`, `__builtin_rotateright8/16/32/64` (clang only)

### Math (`<cmath>`)
- ✅ the functions of `<cmath>` in all three widths, `__builtin_powi`
- ✅ `__builtin_isnan`, `isinf`, `isinf_sign`, `isfinite`, `isnormal`, `signbit`, `fpclassify`,
  `isgreater` … `isunordered`
- ❌ `__builtin_issignaling`, `__builtin_exp10`, `__builtin_nexttoward`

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
