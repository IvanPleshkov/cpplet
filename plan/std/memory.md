# `<memory>`

**Status:** 🟡 partial — `std::allocator<T>` + `std::allocator_traits<Alloc>` track C++23 / C++26 for **all** typedefs + non-template methods + the `construct` and `destroy` member templates. Only `rebind_alloc` / `rebind_traits` remain blocked behind the parser gap, and `destroy` gates the actual dtor call on `__is_trivially_destructible(T)` because pseudo-destructor IR lowering for non-trivial types hasn't landed. Smart pointers + the uninitialised-memory algorithm family are still `throw 0;`.

## Legend

Same vocabulary as [`plan/bugs.md`](../bugs.md), narrowed to the
per-surface granularity this document tracks. Each row in the tables
below carries one of these states.

| Symbol | Meaning |
|:------:|---------|
| ✅ | Matches the standard for the surface noted (C++23 and/or C++26). Test-backed where a test is listed |
| 🟡 | Partial: a subset of the standard surface works; the rest is narrowed or stubbed. The cell explains which parts work and what's narrowed |
| ❌ | Diverges from the standard (different signature, narrowed body, or removed). Cell carries the impact + fix path |
| 🚧 | In progress — code in flight or behind a pending cpplet capability |
| 🚫 | Standard-removed under that version (e.g. `is_always_equal` under C++26 per [P2652R1]); kept as a parser-accepted shim under the earlier version |
| 📦 | Pure typedef / aliases / forwarding — no body expected |

`SC++23` / `SC++26` columns in the [Standards-version split](#standards-version-split-c23-vs-c26) table use the same symbols to mark "the standard for that version mandates X here".

## What works (test-backed)

| Test | Exercises |
|------|-----------|
| [`tests/std/memory/allocator_traits_basic.in`](../../tests/std/memory/allocator_traits_basic.in) | Direct `std::allocator_traits<std::allocator<int>>::allocate(a, n)` / `allocate(a, n, hint)` / `deallocate(a, p, n)` end-to-end |
| [`tests/std/vector/basic_il_ctor.in`](../../tests/std/vector/basic_il_ctor.in) | `allocator<int>::allocate / deallocate`, `allocator_traits<allocator<int>>::allocate / construct / destroy / deallocate` via `std::vector<int>` |

### `std::allocator<T>` ([allocator])

| State | Surface | Notes |
|:-----:|---------|-------|
| ✅ | `value_type`, `size_type`, `difference_type`, `propagate_on_container_move_assignment` | Standard typedefs, unchanged C++23/C++26 |
| 🚫 | `is_always_equal` member | `[[deprecated]] using is_always_equal = true_type;` under C++23, removed under `#ifdef CPPLET26` per [P2652R1] |
| ✅ | Special members `= default` | Triviality preserved. Synthesised empty body for declaration-only dtors landed in [`src/ir/lower.cpp`](../../src/ir/lower.cpp) so the runtime can dispatch the call |
| ✅ | `allocate(size_t n)` | → `new T[n]` |
| ✅ | `allocate_at_least(size_t n)` | → `{ allocate(n), n }` per the spec's lower-bound rule |
| ✅ | `deallocate(T* p, size_t)` | → `delete[] p` (size ignored — cpplet tracks the allocation length on the heap entry itself) |
| ✅ | `operator==` (non-member, free function) | `return true;` — `is_always_equal` for the default allocator |

### `std::allocator_traits<Alloc>` ([allocator.traits])

| State | Surface | Notes |
|:-----:|---------|-------|
| ✅ | `allocator_type`, `value_type` | Direct from `Alloc` |
| ✅ | `pointer / const_pointer / void_pointer / const_void_pointer` | `void_t`-based SFINAE detection (`__detail::alloc_*<A>::type`): picks `Alloc::X` if present, else the spec default. Lives in `namespace __detail` at the top of [`std/memory`](../../std/memory) |
| ✅ | `difference_type / size_type` | Same detection pattern |
| ✅ | `propagate_on_container_copy_assignment / _move_assignment / _swap` | Same detection pattern; default `false_type` |
| 🚫 | `is_always_equal` typedef | Gated `#ifndef CPPLET26` ([P2652R1] removes it from traits too). Default `is_empty_v<Alloc>` |
| ❌ | `rebind_alloc<T>` / `rebind_traits<T>` | Removed — see [Remaining conformance gaps](#remaining-conformance-gaps-in-allocator_traits) |
| ✅ | `allocate(a, n)` | Forwards to `a.allocate(n)` |
| ✅ | `allocate(a, n, hint)` | If `Alloc::allocate(n, hint)` exists, forwards; else discards hint and forwards to `a.allocate(n)`. Dispatch via `__detail::__has_allocate_hint<A>` named concept (inline `if constexpr (requires { … })` doesn't fold in cpplet's V1) |
| ✅ | `allocate_at_least(a, n)` | If `Alloc::allocate_at_least(n)` exists, forwards; else returns `{a.allocate(n), n}`. Same named-concept dispatch via `__has_allocate_at_least` |
| ✅ | `deallocate(a, p, n)` | Forwards to `a.deallocate(p, n)` |
| ✅ | `max_size(a)` | If `Alloc::max_size()` exists, forwards; else `numeric_limits<size_type>::max() / sizeof(value_type)`. Via `__has_max_size` |
| ✅ | `select_on_container_copy_construction(a)` | If `Alloc::select_on_container_copy_construction()` exists, forwards; else returns copy of `a`. Via `__has_socc` |
| 🟡 | `construct(a, p, args...)` | Now `template<class T, class Arg>` matching the standard's shape for the single-`Arg` case (vector's IL ctor exercises). Uses `*p = arg` instead of placement-new (cpplet's `allocate` returns cells already valid as T, so assignment is observable-equivalent for the test path). Full multi-`Args` perfect-forwarding lands once perfect-forwarding through member-template params stabilises |
| 🟡 | `destroy(a, p)` | Now `template<class T>` matching the standard. Body gates the actual `p->~T()` call on `__is_trivially_destructible(T)` — trivial Ts skip cleanly, non-trivial Ts hit a `(void)p` placeholder (the standard's pseudo-destructor lowering isn't wired into cpplet's IR yet, so the dtor call would land as "unsupported statement kind"). Once that lowering lands, drop the gate. For `delete[]` on the eventual deallocate the runtime still walks per-cell dtors, so non-trivial-T destruction isn't fully skipped — just not pinpointed through traits::destroy |

### `std::allocation_result<Pointer, SizeType = size_t>`

| State | Surface | Notes |
|:-----:|---------|-------|
| ✅ | Two-parameter shape with `SizeType = size_t` default | Matches the standard. `polymorphic_allocator::allocate_at_least` and `allocator::allocate_at_least` both rely on the default |

## Known gaps

### Remaining conformance gaps in `allocator_traits`

| State | Gap | Impact | Fix path |
|:-----:|-----|--------|----------|
| 🟡 | `construct` template covers single-`Arg` only, uses assignment instead of placement-new | Multi-`Args` calls aren't supported (compile error at the call site); non-trivial Ts where the ctor differs from `operator=` see assignment semantics rather than construction | Perfect-forwarding through `Args&&...` member-template params + placement-new IR lowering once cpplet's IR models raw uninitialised cells |
| 🟡 | `destroy` template gates the dtor call on `__is_trivially_destructible(T)` | Trivial Ts: no observable difference. Non-trivial Ts: the per-element dtor at destroy time is skipped — `delete[]` inside the allocator still walks the per-cell dtors, so destruction happens once, but it's not pinpointed via traits::destroy as the standard requires | Pseudo-destructor `p->~T()` lowering in cpplet's IR — currently lands as "unsupported statement kind" at AST→IR time, so the body has to dodge it via the trivial-T gate |
| ❌ | `rebind_alloc<T>` / `rebind_traits<T>` removed | Node-based containers (`list`, `map`, `set`) can't allocate node types — they need `rebind_alloc<Node>` | Parser still chokes on `typename Alloc::template rebind<T>::other`. Either fix the qualifier shape or detect on `Alloc<T, Args...>` via template-template parameters |
| ⚠️ | `if constexpr (!cond)` triggers iostream's `operator!` ADL pickup | Code that puts `!`-style negation in an `if constexpr` predicate inside a templated body bumps into a cpplet overload-resolution quirk where unary `!` on a constexpr `bool` binds to `operator!(const __istream&)`. Worked around in `destroy` by flipping the branches (so the predicate is the raw intrinsic, not `!intrinsic`) | Audit the operator-resolution path so a constexpr-bool operand doesn't reach iostream's overload via ADL — likely a missing built-in-operator filter in `resolve_operator` |

### Other `<memory>` surface still stubbed

| State | Surface | Notes |
|:-----:|---------|-------|
| 🟡 | `unique_ptr` | A few real bodies in [`std/memory:415-435`](../../std/memory#L415-L435). Smart-pointer arithmetic + custom-deleter paths are `throw 0;` |
| ❌ | `shared_ptr` / `weak_ptr` | All `throw 0;` |
| 🟡 | `make_unique` / `make_unique_for_overwrite` | `make_unique<T>(args...)` real for the non-array path; array forms `throw 0;` |
| 🟡 | `addressof`, `to_address` | Real bodies for the common cases; fancy-pointer paths stubbed |
| 🟡 | `pointer_traits` | Declarations + a few defaults |
| ❌ | `uninitialized_*` algorithm family (`uninitialized_copy/move/fill/default_construct/value_construct`, `destroy_at`, `destroy_n`, `construct_at` …) | All `throw 0;` except `destroy_at` which is a one-liner pseudo-dtor call |
| 🟡 | `allocator_arg_t` / `uses_allocator` family | `uses_allocator` works (concept-driven); `make_obj_using_allocator` / `uses_allocator_construction_args` / `uninitialized_construct_using_allocator` are `throw 0;` |
| ❌ | `indirect` / `polymorphic` value types (C++26) | Class shape only, all bodies `throw 0;` |
| ❌ | `hash<unique_ptr<T,D>>` and friends | `throw 0;` |

## Standards-version split (C++23 vs C++26)

cpplet gates C++26-only changes on the `CPPLET26` macro (set by `-std=c++26`, default). The differences in `<memory>` proper:

| Surface | SC++23 | SC++26 | cpplet |
|---------|:------:|:------:|--------|
| `std::allocator<T>::is_always_equal` member | ✅ `[[deprecated]] using is_always_equal = true_type;` | 🚫 Removed ([P2652R1]) | ✅ Both gated correctly under `#ifndef CPPLET26` |
| `std::allocator_traits<A>::is_always_equal` typedef | ✅ `[[deprecated]]` typedef present | 🚫 Removed ([P2652R1]) | ✅ Same gate |
| `std::indirect` / `std::polymorphic` value types | 🚫 Not in standard | ✅ Specified | 🟡 Declared (bodies `throw 0;`) — visible under both standards (no `#ifdef CPPLET26` gate yet — see [Pending cpplet blockers](#pending-cpplet-blockers-surfaced-here)) |
| Everything else above | ✅ | ✅ | ✅ Same shape under both |

`polymorphic_allocator<T>`'s `allocate` is still `throw 0;`. Lives in [`<memory_resource>`](../../std/memory_resource); a separate detail file once we route a test through pmr.

## Pending cpplet blockers surfaced here

| State | Blocker | What it unlocks |
|:-----:|---------|-----------------|
| ✅ | ~~Member-template lookup through qualified-name calls~~ — landed | Template `construct` / `destroy` member-template forms now route through `pick_best` + `instantiate_on_demand` via the extended `callee_path` + the `ThisExpr` `infer_type` case + the `_alloc`-style field-lookup multi-decl tie-break |
| 🚧 | Parser folds `typename Alloc::template rebind<U>::other` | Restore `rebind_alloc` / `rebind_traits` |
| 🚧 | `p->~T()` IR lowering | Drop the `__is_trivially_destructible(T)` gate in `destroy` so non-trivial Ts get their dtor pinpointed through traits |
| 🚧 | Inline `if constexpr (requires { … })` folds to constant | Drop the named-concept layer between `if constexpr` and the predicate |
| 🚧 | `requires { a.X(args...); }` arity-checks the call (not just name) | Today: name-only match → `__has_allocate_hint<allocator<int>>` fires TRUE despite `allocate` being 1-arg. Fix re-enables a meaningful 3-arg `allocate(a, n, hint)` dispatch instead of dead defensive code |
| 🚧 | `requires { a.X(...); }` does member-lookup on `decltype(a)` rather than global name lookup on `X` | Today: as soon as any class in the TU has a method named `X`, the concept fires TRUE for unrelated `a` — pulling `<memory_resource>` injects `select_on_container_copy_construction` / `max_size`, so `__has_socc` / `__has_max_size<allocator<int>>` flip to TRUE. Fix re-engages the negative-side traits fallbacks (`numeric_limits::max() / sizeof(T)` for `max_size`, `return rhs` for `select_on_container_copy_construction`) in TUs that reach `<memory_resource>` |
| 🚧 | Unqualified member access in method body | Drop the `this->field` workaround in `std/vector` + `std/memory` bodies |
| 🚧 | Chase-through-`using`-alias for `T::member` lookup | `using T = std::allocator_traits<…>; T::allocate(…)` resolves (the typical user-side spelling) |
| ✅ | ~~Unary `!` on constexpr bool dodges iostream `operator!` ADL pickup~~ — landed | `infer_type` now recognises `__is_*` / `__has_*` intrinsic CallExprs as returning `bool` so `rank_args_vec` can disqualify type-incompatible operator candidates instead of skipping the rank check. `destroy()` restored to natural `if constexpr (!__is_trivially_destructible(T))` form |
| 🚧 | `<memory>`-specific: gate `indirect` / `polymorphic` on `CPPLET26` | C++23 strictness — these types weren't in the standard until C++26 |
