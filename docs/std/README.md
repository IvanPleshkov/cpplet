# std — header-by-header status

Roadmap for cpplet's `<std/>` library. Companion to the `tests/std/`
runner — each header tracked here gets its own behavioural tests
under `tests/std/<header>/` when there's something to exercise. The
canonical inventory of unimplemented bodies remains
[`std/bodies.md`](../../std/bodies.md) (auto-derived from the
`throw 0;` stubs); this directory layers feature-level state and
known blockers on top of it.

## Legend

| Symbol | Meaning |
|:------:|---------|
| ✅ | Fully implemented for the surface cpplet exercises — at least one behavioural test passes end-to-end |
| 🟡 | Partial: some functions have real bodies and tests; rest are `throw 0;` stubs. Gaps documented in the per-header file |
| 🟥 | Stub-only: signatures present (so includes parse), every body is `throw 0;` or equivalent |
| 📦 | Aliases / typedefs only — no bodies expected (e.g. `<cstdint>`, `<limits>`, C-compat shim headers) |
| 🚫 | Removed / deprecated header kept as a stub to satisfy `#include` |

The ratio next to a header is `stubs / signatures` (count of `throw 0;`
versus count of declared functions / methods), refreshed via:

```bash
find std -maxdepth 1 -type f ! -name bodies.md | while read h; do
  echo "$(basename $h) $(grep -c 'throw 0' $h)/$(grep -cE \
    '^[[:space:]]*(template<|inline |constexpr |static |^[A-Za-z_])' $h)"
done | sort
```

## Per-header files

A header gets a dedicated file in this directory once cpplet has any
real implementation behaviour to document. Headers that are still
pure-stub (or pure-aliases) live only in the index below until then.
Detail-file convention:

- **Status** — one symbol from the legend + one-sentence summary.
- **What works** — bullets pointing at test files under `tests/std/<header>/`.
- **Known gaps** — what's still `throw 0;`, what's blocked on cpplet
  rather than the header itself.
- **Standards notes** — non-trivial cppref decisions or C++23/26
  conformance gaps the V1 narrowed.

## Status

Last refreshed: 2026-05-20.

### Containers + sequence

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| [`<vector>`](vector.md) | 🟡 | 72/163 | IL-ctor + `size`/`[]`/`begin`/`end` + dtor implemented through `allocator_traits` |
| `<array>` | 🟡 | 7/67 | CTAD aggregate path works, accessors mostly real |
| `<deque>` | 🟥 | 67/94 | |
| `<forward_list>` | 🟥 | 66/89 | |
| `<list>` | 🟥 | 75/101 | |
| `<inplace_vector>` | 🟥 | 69/91 | |
| `<span>` | 🟥 | 7/63 | Body-light, accessors and ctors mostly missing |
| `<mdspan>` | 🟥 | 67/235 | |
| `<bitset>` | 🟥 | 39/66 | |
| `<map>` | 🟥 | 113/197 | |
| `<set>` | 🟥 | 91/165 | |
| `<unordered_map>` | 🟥 | 94/165 | |
| `<unordered_set>` | 🟥 | 86/151 | |
| `<flat_map>` | 🟥 | 56/100 | |
| `<flat_set>` | 🟥 | 45/78 | |
| `<queue>` | 🟥 | 35/69 | |
| `<stack>` | 🟥 | 18/36 | |
| `<initializer_list>` | ✅ | 0/20 | Synthesised by cpplet's IL-ctor lowering; `begin`/`end`/`size` real |

### Strings + char

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<string>` | 🟥 | 260/460 | |
| [`<string_view>`](string_view.md) | 🚧 | 51/121 | Declarations complete; `char_traits<*>` bodies in `<string>` shipped; runtime blocked on [CB-1](compiler-blockers.md#cb-1--value-initialisation-of-a-primitive-via-a-using-alias) + [CB-3](compiler-blockers.md#cb-3--static-method-on-explicit-class-template-specialisation-via-include) |
| [`<charconv>`](charconv.md) | 🟡 | 22/57 | All 10 integer `to_chars` / `from_chars` overloads real (bases 2–36); float family still stubbed |
| `<format>` | 🟥 | 69/198 | |
| `<print>` | 🟥 | 16/23 | |
| `<cctype>` | ✅ | 0/15 | All ASCII classifiers + `tolower`/`toupper` implemented |
| `<cwchar>` | 🟥 | 64/68 | |
| `<cwctype>` | 🟥 | 18/21 | |
| `<cstring>` | 🟥 | 27/28 | |
| `<cuchar>` | 🟥 | 6/7 | |
| `<text_encoding>` | 🟥 | 19/51 | |

### Memory + allocators

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| [`<memory>`](memory.md) | 🟡 | 175/539 | `allocator<T>` + `allocator_traits` track C++23/C++26 for typedefs + non-template methods (`allocate`/`allocate_at_least`/`deallocate`/`max_size`/`socc`/hint-aware overload). `unique_ptr` partial; smart-ptr family + uninitialised algorithms still stubs |
| `<memory_resource>` | 🟥 | 37/85 | `polymorphic_allocator::allocate` still `throw 0;` |
| `<new>` | 🟥 | 2/35 | |
| `<scoped_allocator>` | 🟥 | 14/40 | |

### Algorithms + numeric

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<algorithm>` | 🟥 | 299/475 | |
| `<execution>` | 🟥 | 61/175 | |
| `<numeric>` | 🟥 | 48/50 | |
| `<random>` | 🟥 | 278/662 | |
| `<ranges>` | 🟥 | 475/1535 | Surface huge; range-for over containers blocks on iterator + sentinel infra |
| [`<bit>`](bit.md) | 🚧 | 12/24 | `popcount` real; rest blocked on [CB-4](compiler-blockers.md#cb-4--numeric_limitstdigits-through-a-template-parameter-returns-the-primary-template-value) + [CB-5](compiler-blockers.md#cb-5--sizeoft-for-a-template-parameter-inside-a-function-body-is-unresolved) + [CB-6](compiler-blockers.md#cb-6--t-1--1-loop-on-unsigned-template-parameter-hangs) (cannot express bit width of T inside template) |
| `<numbers>` | ✅ | 0/27 | Pure constexpr constants |
| `<linalg>` | 🟥 | 54/83 | |
| `<simd>` | 🟥 | 49/106 | |

### Iterators + iostream

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<iterator>` | 🟥 | 55/541 | |
| `<iostream>` | ✅ | 0/373 | `cout` / `cerr` chain works for built-in types + `const char*`; `cin` byte-level via `__cpplet_read_stdin_byte` |
| `<ostream>` | 🟥 | 44/88 | |
| `<istream>` | 🟥 | 47/75 | |
| `<iosfwd>` | 📦 | 0/70 | Forwards only |
| `<ios>` | 🟥 | 37/147 | |
| `<streambuf>` | 🟥 | 35/52 | |
| `<sstream>` | 🟥 | 28/84 | |
| `<fstream>` | 🟥 | 45/76 | |
| `<spanstream>` | 🟥 | 18/47 | |
| `<syncstream>` | 🟥 | 13/40 | |
| `<strstream>` | 🟥 | 13/46 | Deprecated since C++98 |
| `<iomanip>` | 🟥 | 9/27 | |

### Types + metaprogramming

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<type_traits>` | 🟡 | 3/308 | Almost every classifier folds at compile time via `fold_intrinsics`; only a handful still `throw 0;` |
| `<concepts>` | ✅ | 1/77 | Concept bodies map to cpplet's constraint evaluator |
| [`<utility>`](utility.md) | 🟡 | 6/124 | `move`, `forward`, `pair` covered by surrounding tests; `get<I>` / `get<T>` bodies added (correct, blocked on [CB-7](compiler-blockers.md#cb-7--free-function-template-called-with-an-explicit-template-argument)) |
| `<tuple>` | 🟥 | 41/105 | |
| `<variant>` | 🟥 | 37/76 | |
| `<optional>` | 🟥 | 59/111 | |
| `<any>` | 🟥 | 18/40 | |
| `<expected>` | 🟥 | 104/162 | |
| `<typeindex>` | 🟥 | 9/16 | |
| `<typeinfo>` | 🟥 | 4/18 | |
| `<limits>` | ✅ | 0/186 | All `numeric_limits<T>` specialisations constexpr-folded |
| `<meta>` | ✅ | 0/90 | C++26 reflection — `^^X`, `splice`, `template_of` end-to-end via Tier-12 fold |
| `<source_location>` | ✅ | 0/24 | `__builtin_*` intrinsics + struct layout |
| `<compare>` | 🟡 | 10/109 | Three-way comparison categories used through generated `<=>` |
| `<stdfloat>` | ✅ | 0/6 | Extended FP types as primary keywords |

### Concurrency + coroutines

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<atomic>` | 🟥 | 147/351 | |
| `<barrier>` | 🟥 | 4/12 | |
| `<condition_variable>` | 🟥 | 21/45 | |
| `<latch>` | 🟥 | 4/12 | |
| `<mutex>` | 🟥 | 30/108 | |
| `<semaphore>` | 🟥 | 5/16 | |
| `<shared_mutex>` | 🟥 | 24/59 | |
| `<stop_token>` | 🟥 | 11/39 | |
| `<thread>` | 🟥 | 33/55 | |
| `<future>` | 🟥 | 46/116 | |
| `<hazard_pointer>` | 🟥 | 15/32 | |
| `<rcu>` | 🟥 | 7/22 | |
| `<coroutine>` | 🟡 | 6/62 | `coroutine_handle` + promise routing works for the lower_coroutines pass |
| `<generator>` | 🟥 | 0/49 | Type shape only; needs coroutine plumbing end-to-end |
| `<execution>` | 🟥 | 61/175 | |

### Diagnostics + errors

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<exception>` | 🟥 | 11/36 | `throw 0;` recognised as the stub-cancel marker — the catch-all `try`/`catch` runtime is plumbed |
| `<stdexcept>` | 📦 | 0/41 | Class definitions only |
| `<system_error>` | 🟥 | 22/162 | |
| `<stacktrace>` | 🟥 | 33/77 | |
| `<debugging>` | 🟥 | 3/4 | |

### Time, locale, filesystem

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<chrono>` | 🟥 | 200/758 | |
| `<ctime>` | 🟥 | 10/26 | |
| `<locale>` | 🟥 | 144/408 | |
| `<clocale>` | 🟥 | 2/28 | |
| `<filesystem>` | 🟥 | 237/380 | |
| `<regex>` | 🟥 | 100/276 | |
| `<valarray>` | 🟥 | 127/180 | |

### Numerics + math

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<complex>` | 🟥 | 64/155 | |
| [`<cmath>`](math.md) | 🟡 | 263/276 | `abs` / `fabs` / `fmax` / `fmin` / `fdim` / `fma` / `fmod` / `floor` / `ceil` / `trunc` / `round` real for `double`; float / long-double overloads stubbed (header-local forwarder quirk) |
| `<cstdlib>` | 🟡 | 33/43 | `abs` / `labs` / `llabs` / `div` family + `atoi` / `atol` / `atoll` / `atof` real |
| `<cfenv>` | 🟥 | 11/14 | |
| `<ratio>` | ✅ | 0/43 | Pure compile-time arithmetic |

### Functional + functional

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<functional>` | 🟥 | 65/241 | |

### Misc / module aliases / C-compat shims

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<cstddef>` | ✅ | 12/23 | `size_t`, `ptrdiff_t`, `nullptr_t`, `byte` real; bit-byte op stubs documented |
| `<cstdint>` | 📦 | 0/29 | Fixed-width int aliases |
| `<cinttypes>` | 🟥 | 6/8 | |
| `<cstdio>` | 🟥 | 45/51 | |
| `<csetjmp>` | 🟥 | 2/3 | |
| `<csignal>` | 🟥 | 2/5 | |
| `<cstdarg>` | 📦 | 0/2 | Built-in macros |
| `<codecvt>` | 🟥 | 0/17 | Deprecated since C++17 |
| `<stdbit.h>` | 🟥 | 70/70 | C23 |
| `<cassert>`/`<assert.h>` | 📦 | 0/1 | Macro |
| C-compat shims (`<stdio.h>`, `<stdlib.h>`, `<string.h>`, `<math.h>`, `<time.h>`, `<float.h>`, `<limits.h>`, `<errno.h>`, `<setjmp.h>`, `<signal.h>`, `<wchar.h>`, `<wctype.h>`, `<ctype.h>`, `<inttypes.h>`, `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`, `<stdalign.h>`, `<stdarg.h>`, `<iso646.h>`, `<uchar.h>`, `<tgmath.h>`, `<fenv.h>`, `<complex.h>`, `<math.h>`, `<threads.h>`, `<stdatomic.h>`, `<stdnoreturn.h>`, `<ccomplex>`, `<cfloat>`, `<climits>`, `<ciso646>`, `<cstdalign>`, `<cstdbool>`, `<ctgmath>`) | 📦 | mostly 0/0–0/1 | Each `#include`s the C++ counterpart and pulls names into the global namespace; behaviour rides on the C++ header |

### C++20 modules + version

| Header | State | Ratio | Notes |
|--------|:-----:|:-----:|-------|
| `<std.cppm>` | 📦 | 0/668 | Aggregator module |
| `<std.compat.cppm>` | 📦 | 0/95 | Aggregator module |
| `<version>` | 📦 | 0/0 | Feature-test macro definitions |
