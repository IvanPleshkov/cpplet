# `<memory>`

**Status:** 🟡 partial — `std::allocator<T>` + `std::allocator_traits<Alloc>` track C++23 / C++26 for **all** typedefs + non-template methods + the `construct`, `destroy`, and `rebind_alloc` / `rebind_traits` member templates. The remaining alias-template gap is `using AT = allocator_traits<…>; AT::rebind_alloc<U>` — the direct `allocator_traits<…>::rebind_alloc<U>` use site works, but routing through an intermediate using-alias to a class-template instance doesn't peel the NameRef→TemplateId hop yet. Smart pointers + the uninitialised-memory algorithm family are still `throw 0;`.

## Legend

Same vocabulary as [`docs/bugs.md`](../bugs.md), narrowed to the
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
| [`tests/std/memory/allocator_concepts.in`](../../tests/std/memory/allocator_concepts.in) | Member-detection concepts: positive `__has_allocate_at_least` plus negatives `__has_allocate_hint` / `__has_max_size` / `__has_socc`. Includes `<iostream>` on purpose to drag `<memory_resource>` in and pin the receiver-class resolver + arity-check |
| [`tests/std/memory/destroy_nontrivial.in`](../../tests/std/memory/destroy_nontrivial.in) | `allocator_traits<…>::destroy(a, p)` routes through `p->~T()` and observes the side effect on a non-trivial dtor; trivial-T destroy stays a no-op |
| [`tests/std/memory/concept_inline_requires.in`](../../tests/std/memory/concept_inline_requires.in) | Inline `if constexpr (requires { … })` folds without a named-concept indirection — `RequiresExpr` lowers directly in expression position |
| [`tests/std/memory/ctor_noexcept_meminit.in`](../../tests/std/memory/ctor_noexcept_meminit.in) | Default ctor with `noexcept(…)` exception spec + mem-init list folds correctly; sibling ctors' bare-field lookups don't trip over the previously-leaking phantom CtorDef |
| [`tests/std/memory/alias_chase_simple.in`](../../tests/std/memory/alias_chase_simple.in) | Single-level `using` alias chase — `using T = NonTemplateClass; T::member()` resolves through `alias_target_scope`; `using MySize = unsigned long;`-shaped param ranks against an `int` arg via `conversion_rank`'s alias peel |
| [`tests/std/memory/alias_template_instance.in`](../../tests/std/memory/alias_template_instance.in) | Template-instance alias chase — `using T = std::allocator_traits<…>; T::allocate(a, n)` resolves end-to-end; the param `size_type` peels through `__detail::alloc_size_type<…>::type → A::size_type → decltype(sizeof(0))` down to `unsigned long` |
| [`tests/std/memory/construct_multi_arg.in`](../../tests/std/memory/construct_multi_arg.in) | Variadic `construct(a, p, args...)` for zero / one / many args. Builtin T = int (single-arg functional-cast lowering), class T with positional ctor `Point(int, int)`, and aggregate T with zero-init. |
| [`tests/std/memory/nested_template_chain.in`](../../tests/std/memory/nested_template_chain.in) | Nested-template instantiation chain — `Box<T>::rebind<U>::other` resolves to the inner class instance, both as a direct var-decl type and through namespace / function-scope `using` aliases |
| [`tests/std/memory/rebind_alloc_parse.in`](../../tests/std/memory/rebind_alloc_parse.in) | `typename A::template rebind<U>::other` qualifier chain parses through the template-disambiguator + extended qualified-name rules. Declaration-only; use-site resolver chase is a separate follow-up |
| [`tests/std/memory/rebind_alloc_use.in`](../../tests/std/memory/rebind_alloc_use.in) | `std::allocator_traits<UserAlloc<int>>::rebind_alloc<long>` USE site — alias-template body inlines in place so the resolver sees the concrete inner instance `UserAlloc<int>::rebind<long>::other` → `UserAlloc<long>`. Direct use only; indirection through an intermediate `using AT = allocator_traits<…>;` is the remaining gap |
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
| 🟡 | `rebind_alloc<T>` / `rebind_traits<T>` | Direct `std::allocator_traits<UserAlloc<int>>::rebind_alloc<long>` use site resolves end-to-end: `lower_type` falls back to alias-template inline expansion when canonical lookup fails, substituting the outer class-template params (`Alloc → UserAlloc<int>`) + the alias's own params (`U → long`) and recursively lowering. Direct `Box<T>::rebind<U>::other` and namespace / function-scope aliases also work. Remaining gap: routing through an intermediate `using AT = allocator_traits<…>;` doesn't currently peel the `NameRef AT → TemplateId(allocator_traits, …)` hop from the QualifiedName prefix |
| ✅ | `allocate(a, n)` | Forwards to `a.allocate(n)` |
| ✅ | `allocate(a, n, hint)` | If `Alloc::allocate(n, hint)` exists, forwards; else discards hint and forwards to `a.allocate(n)`. Dispatch via `__detail::__has_allocate_hint<A>` named concept (inline `if constexpr (requires { … })` doesn't fold in cpplet's V1) |
| ✅ | `allocate_at_least(a, n)` | If `Alloc::allocate_at_least(n)` exists, forwards; else returns `{a.allocate(n), n}`. Same named-concept dispatch via `__has_allocate_at_least` |
| ✅ | `deallocate(a, p, n)` | Forwards to `a.deallocate(p, n)` |
| ✅ | `max_size(a)` | If `Alloc::max_size()` exists, forwards; else `numeric_limits<size_type>::max() / sizeof(value_type)`. Via `__has_max_size` |
| ✅ | `select_on_container_copy_construction(a)` | If `Alloc::select_on_container_copy_construction()` exists, forwards; else returns copy of `a`. Via `__has_socc` |
| ✅ | `construct(a, p, args...)` | `template<class T, class... Args> construct(Alloc&, T* p, Args&&... args)` — the standard's variadic + forwarding-reference pack signature. Body is `*p = T(args...)`; the IR lowerer special-cases this shape to a direct `Call(ctor, p, args...)` when T has a matching user-declared ctor, so the user ctor body + mem-inits run in place of placement-new. Aggregate-init `Construct(args)` + Assign for aggregates / builtins. Standard `forward<Args>(args)...` is omitted — cpplet's V1 doesn't materially distinguish move from copy |
| ✅ | `destroy(a, p)` | `template<class T>` body is one line: `p->~T()`. Pseudo-destructor lowering through the parser → resolver → IR pipeline. Non-trivial Ts have their dtor pinpointed via traits; trivial Ts compile to a void no-op |

### `std::allocation_result<Pointer, SizeType = size_t>`

| State | Surface | Notes |
|:-----:|---------|-------|
| ✅ | Two-parameter shape with `SizeType = size_t` default | Matches the standard. `polymorphic_allocator::allocate_at_least` and `allocator::allocate_at_least` both rely on the default |

## Known gaps

### Remaining conformance gaps in `allocator_traits`

| State | Gap | Impact | Fix path |
|:-----:|-----|--------|----------|
| 🟡 | `construct` body uses functional-cast assignment instead of placement-new | Multi-arg variadic + forwarding-reference `Args&&...` pack now works end-to-end. For class Ts with user-declared ctors `*p = T(args...)` lowers to a direct `Call(ctor, p, args...)`, so the ctor body fires on the existing storage. For aggregates / builtins the path stays `Construct(args)` + Assign. cpplet's V1 doesn't materially distinguish move/copy, so the standard `forward<Args>(args)...` step is elided |
| 🟡 | `using AT = allocator_traits<…>; AT::rebind_alloc<U>` routing | Direct `allocator_traits<UserAlloc<int>>::rebind_alloc<long>` works (the alias-template inline at `lower_type` substitutes the outer class-template params + the alias's own params). But going through `using AT = allocator_traits<UserAlloc<int>>;` and then `AT::rebind_alloc<long>` produces a placeholder on the rebound type's member access — `try_inline_alias_template` looks for `QualifiedName(TemplateId(Outer<…>), NameRef alias)` and doesn't peel a `NameRef AT → TemplateId(…)` hop on the prefix | When the QualifiedName prefix is a NameRef resolving to a using-alias whose body is a TemplateId class-template instance, peel the alias and re-form `QualifiedName(TemplateId, NameRef alias)` before the outer-template substitution step in `try_inline_alias_template` |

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
| ✅ | ~~Parser folds `typename Alloc::template rebind<U>::other`~~ — landed | New [template-disambiguator](../../src/parser/rules/template_disambiguator.cpp) strips the `template` keyword after `::` / `.` / `->`; extended [qualified-name](../../src/parser/rules/qualified_name.cpp) accepts `[lhs, ::, QualifiedName]` / `[lhs, ::, TemplateId]` and flattens. `rebind_alloc<T>` / `rebind_traits<T>` declarations are back in `allocator_traits`; pinned by [`tests/std/memory/rebind_alloc_parse.in`](../../tests/std/memory/rebind_alloc_parse.in). Resolver-side chase through nested-class-template typedefs is a separate follow-up |
| ✅ | ~~`p->~T()` IR lowering~~ — landed | Parser folds `[Expr, ->|., ~, NameRef]` and marks the resulting `MemberAccess` with `is_destructor_name`; resolver dispatches it to the receiver class's DtorDef (ignoring the substituted method-slot, which may be a BuiltinType after `T = int`); IR lowerer either calls the dtor or emits a void no-op for trivial Ts. `allocator_traits::destroy(a, p)` is now a one-line `p->~T()` without the trivial-T gate. Pinned by [`tests/std/memory/destroy_nontrivial.in`](../../tests/std/memory/destroy_nontrivial.in) |
| ✅ | ~~Inline `if constexpr (requires { … })` folds to constant~~ — landed | `lower_expr`'s `RequiresExpr` case calls `evaluate_constraint` directly, producing a `BoolConst` the surrounding `if constexpr` can branch on. Named-concept indirection in `allocator_traits` could now be inlined; left as-is for readability. Pinned by [`tests/std/memory/concept_inline_requires.in`](../../tests/std/memory/concept_inline_requires.in) |
| ✅ | ~~`requires { a.X(args...); }` arity-checks the call (not just name)~~ — landed | `well_formed` now matches the `recv.method(args)` shape, resolves the receiver class, and verifies the call's arg count fits at least one overload's `[pc_min, pc]` (or any count for a variadic). `__has_allocate_hint<allocator<int>>` now evaluates FALSE, so the 3-arg `allocate(a, n, hint)` dispatch actually routes through the fallback that discards `hint` |
| ✅ | ~~`requires { a.X(...); }` does member-lookup on `decltype(a)` rather than global name lookup on `X`~~ — landed | The receiver-class resolver now chases through `QualifiedName(NS, TemplateId(Name, …))` shapes and forward-decl→definition redeclarations via `canonical_class_decl` + `resolve_class_decl_for_concept` in [`src/semantics/constraint.cpp`](../../src/semantics/constraint.cpp). `__has_socc` / `__has_max_size<allocator<int>>` stay FALSE even when `<memory_resource>` is in the TU |
| ✅ | ~~Unqualified member access in method body~~ — landed | Root cause was `constexpr X() noexcept(…) : … _field() {}` ctor head failing to fold: `mem-init-list` rule's look-back from `:` expected `[Name, ParenGroup, :]` directly and bailed when a noexcept exception specifier (bare keyword OR `noexcept(expr)` form) sat between. The trailing `_field()` mem-init then re-parsed as a phantom CtorDef for class `_field`, creating a Function declaration that conflicted with bare-`_field` field lookups in sibling ctors. Fixed by peeling noexcept-specifiers in [mem_init_list.cpp](../../src/parser/rules/mem_init_list.cpp)'s look-back. `std/vector` no longer needs the `this->_alloc` workaround. Pinned by [`tests/std/memory/ctor_noexcept_meminit.in`](../../tests/std/memory/ctor_noexcept_meminit.in) |
| ✅ | ~~Chase-through-`using`-alias for `T::member` lookup~~ — landed | Two-stage fix: (1) [`scan_for_requests`](../../src/semantics/instantiate_requests.cpp) now falls back to a live `args_are_concrete` check when the cached `is_dependent` flag (inherited verbatim by `substitute` from the dependent primary source) would otherwise skip a fully-substituted nested TemplateId — so `__detail::alloc_size_type<allocator<int>>` and friends materialise alongside the outer `allocator_traits<…>` instance. (2) [`conversion_rank`](../../src/semantics/overload_conversions.cpp)'s alias peel chains through `Cls<args>::member` QualifiedNames (via `resolve_qname_member` + canonical-name lookup) AND `decltype(sizeof(…))` typedefs (synthesised to `unsigned long`), unwrapping `allocator_traits<…>::size_type` → `__detail::alloc_size_type<…>::type` → `A::size_type` → `size_t` → `unsigned long`. Also: `build_mapping` + `synth_template_id` handle UNNAMED template params (`template<class A, class = void>` — the second carries only the default). Pinned by [`tests/std/memory/alias_template_instance.in`](../../tests/std/memory/alias_template_instance.in) |
| ✅ | ~~Unary `!` on constexpr bool dodges iostream `operator!` ADL pickup~~ — landed | `infer_type` now recognises `__is_*` / `__has_*` intrinsic CallExprs as returning `bool` so `rank_args_vec` can disqualify type-incompatible operator candidates instead of skipping the rank check. `destroy()` restored to natural `if constexpr (!__is_trivially_destructible(T))` form |
| ✅ | ~~Alias-template inlining at instance member-template use site~~ — landed | `lower_type`'s TemplateId branch now falls back to alias-template inline expansion when canonical lookup fails: builds a SubstitutionMap from the outer class-template's args + the alias's own args, substitutes the alias body, and recursively lowers. `try_inline_alias_template` in `fold_variable_templates` mirrors the outer-substitution step for the UsingAliasDecl body slot (restricted to `QualifiedName(TemplateId, …)` head so simple alias-of-alias chains stay intact). `scope_builder` pins `template_decl_node` on UsingAliasDecl / TypedefDecl so the inliner can find the alias primary. Pinned by [`tests/std/memory/rebind_alloc_use.in`](../../tests/std/memory/rebind_alloc_use.in) |
| 🚧 | `<memory>`-specific: gate `indirect` / `polymorphic` on `CPPLET26` | C++23 strictness — these types weren't in the standard until C++26 |
