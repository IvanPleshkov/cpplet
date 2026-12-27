# `<vector>`

**Status:** 🟡 partial — IL-ctor, read-side accessors, range-for, the
write-side `push_back` / `pop_back` / `clear` / `reserve` quartet,
plus the dtor all go end-to-end through `allocator_traits`.

Per-element construct/destroy + storage acquisition all route through
the bound `Allocator` (not bare `new T[N]`) per [vector.cons]. The
default allocator hits `new T[N]` / `delete[]` under the hood; a
custom Allocator is observed through the standard hooks.

All two compiler-side correctness blockers have landed: class-typed
VarDecl now dispatches the copy / move ctor (see the copy-move ctor
row in [What works](#what-works-test-backed)), and `operator==` on
class types now dispatches the user-defined free-function template
(see the equality row). `operator<=>` body and `operator!=`
auto-derivation from `==` remain — see [Known gaps](#known-gaps).

## What works (test-backed)

| Test | Exercises |
|------|-----------|
| [`tests/std/vector/basic_il_ctor.in`](../../tests/std/vector/basic_il_ctor.in) | `std::vector<int>{10,20,30,40}` initializer-list ctor, `size()`, `operator[]`, dtor — printed via `std::cout` so each value is visible in the golden |
| [`tests/std/vector/range_for.in`](../../tests/std/vector/range_for.in) | `for (int x : v)` desugar through the iterator typedefs (`iterator = pointer = typename allocator_traits<Alloc>::pointer`) — both non-const and `const auto&` over a `const vector&` |
| [`tests/std/vector/push_back_growth.in`](../../tests/std/vector/push_back_growth.in) | Geometric-growth path (cap 0→1→2→4→8), element preservation across reallocations, implicit-`this` dispatch on the bare `_grow_storage(...)` call from inside `push_back` |
| [`tests/std/vector/pop_back_clear.in`](../../tests/std/vector/pop_back_clear.in) | `pop_back` (size−1, traits-driven destroy), `clear` (mass destroy, capacity preserved), buffer reuse after clear |
| [`tests/std/vector/reserve.in`](../../tests/std/vector/reserve.in) | `reserve(n)` widens capacity, push_backs within the reserved range don't reallocate (verified by `data()` pointer stability), shrinking reserve is a no-op |
| [`tests/std/vector/copy_move_ctor.in`](../../tests/std/vector/copy_move_ctor.in) | Copy ctor (deep-copy through `allocator_traits::allocate` + per-element `construct`) and move ctor (storage transfer, source nulled). End-to-end through the type-aware `pick_constructor` (copy vs move arg disambiguation via lvalue / rvalue-ref param + arg's IR ref type tag) |
| [`tests/std/vector/equality.in`](../../tests/std/vector/equality.in) | `operator==(const vector<T,A>&, const vector<T,A>&)` template instantiated via ADL on the receiver type's namespace + size+element compare. End-to-end through the extended `conversion_rank` (TemplateId head-spelling-agnostic) and the `infer_type` MemberAccess ref-peel (fields read via class references no longer return null type, so the picker can rank them against builtin operators correctly) |
| [`tests/std/vector/push_back_rvalue.in`](../../tests/std/vector/push_back_rvalue.in) | `push_back(const T&)` + `push_back(T&&)` overload pair on `std::vector<int>`. Three compiler-side fixes: rvref-binds-lvalue is now invalid in `conversion_rank`; `resolve_member_call` extracts the class lookup path from TemplateId receivers + walks past TemplateParams; IR-side tiebreak picks by AST `ReferenceType.punct_id` when find_method reports two same-name same-const hits as ambiguous |
| [`tests/std/vector/emplace_back.in`](../../tests/std/vector/emplace_back.in) | `std::vector<P>::emplace_back<Args...>(args...)` variadic-member-template dispatch end-to-end. Four pieces: `materialize_one` gets `outer_class_inst` hint, `Instance::synth_args_tree` preserves outer args, `resolve_member_call` routes via `materialise_pick_with_outer`, IR registry-walk binds non-static member-template instances as methods of the substituted class |

Real (non-`throw 0;`) bodies in the header:

- `vector() noexcept(...)` / `vector(const Allocator&) noexcept` — default + alloc-only ctors.
- `vector(initializer_list<T>, const Allocator& = Allocator())` — IL ctor through `allocator_traits<Allocator>::allocate / construct`.
- `~vector()` — through `allocator_traits<Allocator>::destroy / deallocate`.
- `begin() / end() / cbegin() / cend()` — both const and non-const overloads.
- `empty()`, `size()`, `capacity()`, `data()`.
- `operator[]` (const + non-const), `at()` (with bounds check throwing on overflow), `front()`, `back()`.
- `push_back(const T&)`, `pop_back()`, `clear()`, `reserve(n)` — all routed through the private `_grow_storage(new_cap)` helper for the migration path.
- `vector(const vector& x)` — copy ctor: `select_on_container_copy_construction` on the allocator, fresh allocation via `allocate(_alloc, n)`, per-element `construct` from `x._data`. Deep-copy semantics.
- `vector(vector&& x) noexcept` — move ctor: transfer `_data` / `_size` / `_cap` / `_alloc` and null `x`. Constant-time, no allocation.
- `operator==(const vector<T,A>&, const vector<T,A>&)` — size compare + per-element `==` walk via `data()`. Free-function template, picked via ADL on the receiver type's enclosing namespace.

## Known gaps

Compiler-side blockers (vector code is mostly ready; the resolver / IR
lowerer needs to land these first):

| Gap | Compiler blocker |
|-----|------------------|
| ✅ ~~Copy / move ctor dispatch~~ — landed | Three compiler-side fixes: (1) `pick_constructor` is now type-aware — when multiple ctors match by arity, each candidate's param types are scored against the lowered arg types, so `H b(a)` with both `H(int)` and `H(const H&)` ctors picks the copy ctor. (2) `build_class_ctor_call_block` uses `bind_ref` for Reference-typed params, mirroring `lower_call_args` — copy ctor's `const T&` param receives a `Value*` instead of a struct value. (3) NamedCast lowering for Reference target types (`static_cast<T&&>(lvalue)`) routes through `bind_ref` so the result carries an honest `Value*` payload — required for move-ctor dispatch on xvalues. Pinned by [`tests/std/vector/copy_move_ctor.in`](../../tests/std/vector/copy_move_ctor.in). |
| ✅ ~~`operator==` for class types~~ — landed | Two compiler-side fixes: (1) `infer_type` for `MemberAccess` now peels one `ReferenceType` / `QualifiedType` layer on the receiver, so `p.x` where `p` is `const P&` returns the field's `int` type instead of null; the rank_args_vec "null = free pass" loophole that caused the user op== to be picked for plain `int == int` is closed. (2) `conversion_rank` extended to compare two `TemplateId` nodes by their resolved class Declaration + arg list, even when their head spellings differ (qualified vs unqualified post-substitution). Pinned by [`tests/std/vector/equality.in`](../../tests/std/vector/equality.in). Remaining gap: `operator<=>` body is still `throw 0;` (needs a real comparison-result-returning impl). |
| ✅ ~~`operator!=` rewrite from `operator==`~~ — landed | C++20 [over.match.oper]/9 rewritten candidate: when overload resolution for `a != b` finds no viable `operator!=`, retry with `operator==` and emit `!(a == b)`. Three pieces: (1) new `is_rewritten_eq` flag on `Node` (propagated by `deep_copy` and `substitute` so template instances preserve the marker). (2) `resolve_operator` in [src/semantics/overload_operators.cpp](../../src/semantics/overload_operators.cpp) retries `==` lookup when `!=` had no candidates, gated on `operand_is_class_typed(args[0])` — without the gate, builtin `int != int` inside std headers would force a free-operator-`==` lookup whose `pick_best` instantiates candidate templates for ranking and explodes the instance set. (3) `lower_binary_op` wraps the resulting `Call` with a `UnaryOp LogicalNot` when the flag is set. Pinned by [`tests/unit/tree_interp/operator_neq_rewrite.in`](../../tests/unit/tree_interp/operator_neq_rewrite.in) (member-`==` + non-const + builtin-`int` negative-control) and [`tests/std/vector/operator_neq.in`](../../tests/std/vector/operator_neq.in) (free-template `==` via ADL). |
| ✅ ~~`push_back(T&&)` overload dispatch~~ — landed | Three compiler-side fixes: (1) `conversion_rank` for ReferenceType param now treats rvref-binding-lvalue as `kSubRefBindInvalid` instead of a 1-tick penalty — without this, `&&` ranked better than `const&` for lvalue args because the cv-adjust hit on the const side outweighed the mismatch penalty. (2) `resolve_member_call` extracts the receiver-class lookup path from TemplateId receivers (qualified or not) and walks past the TemplateParams scope wrapper to the class scope — without this the resolver never even ran pick_best on `v.push_back(...)` for templated receivers. (3) IR lowerer adds an AST-side tiebreak (`ReferenceType.punct_id` for `&` vs `&&`) when `find_method` reports two same-name same-const-ness hits as ambiguous, sidestepping the primary-vs-substituted ast_node mismatch in `fn_ast_to_ir_`. Pinned by [`tests/std/vector/push_back_rvalue.in`](../../tests/std/vector/push_back_rvalue.in). |
| ✅ ~~`at(n)` const-receiver dispatch~~ — landed | `find_method`'s `pick_by_const` was already there, but every call site in the IR lowerer passed `receiver_is_const = false` — IR types strip cv, so the non-const overload always won regardless of the receiver's source-level type. Fix lives at the AST-side probe (`ast_receiver_is_const` + `ast_pointer_deref_is_const`, since moved to [src/ir/lower_operators.cpp](../../src/ir/lower_operators.cpp) when the Lowerer was split): walks the receiver expression's source shape — NameRef → decl type's top-level const, `*p` → pointee const-ness, `this` / arrow-on-this → enclosing method's const-ness, MemberAccess → propagates base const + checks field type. Plumbed through the `.`/`->` member-call site in [src/ir/lower_call.cpp](../../src/ir/lower_call.cpp) (the pre-split `lower.cpp` line anchors this row used to carry are gone). The implicit-`this` call path (`m()` inside a method body, same file) gets a re-pick when the resolver's pinned target is non-const but the enclosing method is const — covers std-container methods that internally call a same-named const sibling. Pinned by [`tests/unit/tree_interp/const_receiver_dispatch.in`](../../tests/unit/tree_interp/const_receiver_dispatch.in) (covers all five receiver shapes) and [`tests/std/vector/at_const_receiver.in`](../../tests/std/vector/at_const_receiver.in) (end-to-end through `std::vector`'s `at` overloads). |
| ✅ ~~`emplace_back<Args...>(args...)` dispatch~~ — landed | Four compiler-side fixes: (1) `materialize_one` takes an optional `outer_class_inst` parameter (member-template-of-class-template hint). When set, the augmented mapping binds the outer class template's params (`T → P`, `Allocator → allocator<P>`) before substituting the method body, and the new method instance's canonical name uses the substituted outer class name (`vector<P, allocator<P>>::emplace_back<int>`). (2) `Instance` struct now carries a `synth_args_tree` slot holding the original instantiation's TemplateArgList AST, so auto-generated class instances (which don't have `specialization_args` set the way explicit specs do) can still expose their outer args to the member-template-augment path. (3) `resolve_member_call` spells the receiver TemplateId's canonical name, looks it up in the registry to find the substituted spec instance Declaration, and routes the template pick through `materialise_pick_with_outer`. Bare-name fallback covers the namespace-stripped naming. (4) IR `collect_functions`' registry-walk loop now detects member-template-of-class-template instances via `decl->owning_scope` and binds them as proper methods of the substituted IR Class, threading `this`. Static member templates (e.g. `allocator_traits::construct<T, Args...>`) skip this path via `is_static_member` and stay free-function-shaped. Pinned by [`tests/std/vector/emplace_back.in`](../../tests/std/vector/emplace_back.in). |
| ✅ ~~`construct<P, P>` aggregate-init bug~~ — landed | `lower_binary_op`'s `*p = T(args)` special case now uses the type-aware `pick_constructor(cls, arg_types)` (consistent with `build_class_ctor_call_block`), AND adds an implicit-copy fallback: when no ctor matches AND the single arg's type (after peeling Reference) is the same class as T, emit a plain `*p = arg` assign — mirroring the language's implicit copy-assignment fallback. Required for `allocator_traits::construct<P, P>` (the migration path in `_grow_storage` for class-typed elements). [`tests/std/vector/emplace_back.in`](../../tests/std/vector/emplace_back.in) now exercises the grow path end-to-end (5 emplace_backs through cap 1→2→4→8) without `reserve()`. Same fix unblocks `push_back(P)` with a forced reallocation. |
| Reverse iterators (`rbegin`/`rend` + `crbegin`/`crend`) | Defined as `std::reverse_iterator<iterator>`. Need to verify the `<iterator>` template actually instantiates end-to-end (`operator*` / `operator++` / `operator--` / `operator+` etc.). Probably a separate slice of compile-time work for the wrapper class. |
| Remaining write-side APIs (`insert`, `erase`, `resize`, `assign`) | Same growable-storage substrate is now in place via `_grow_storage`. These are mostly variations on the migration loop — the compiler doesn't block them once the above are in. |
| `swap` | Member field swap path. Mostly body work now that copy / move ctor dispatch lands; plus `allocator_traits` propagation flags. |
| ✅ ~~`operator=` dispatch for class types~~ — landed | `resolve_class_decl` previously did one `lookup` call and stopped at the first scope with hits; from a method body's Function scope `walk_chain` reached the class scope, found the ctor Declarations (registered under the class's own name by `register_ctor_or_dtor`), and returned them. The Type-filter then rejected all candidates and returned null — so `const H&` param types lowered to `Reference(nullptr)` and any `o.field` access on them tripped "member-access on non-class type". Fix: rewrite the unqualified-NameRef branch to walk the scope chain manually, keeping going past scopes whose hits don't include a ClassDecl-shaped Type. Mirrors the injected-class-name read of [class.pre]/2 at the type-resolution layer without registering a synthetic decl in class_scope (which would re-enter the template instantiator for self-referential template bodies and never terminate). Pinned by [`tests/unit/tree_interp/class_assign_operator.in`](../../tests/unit/tree_interp/class_assign_operator.in). Body work for `vector::operator=(const vector&)` / `vector::operator=(vector&&)` is still pending — the dispatch path is now unblocked. |
| ✅ ~~Injected class name expansion in templates~~ — landed | Inside a class-template body, bare `Box` refers to the current specialisation per [class.pre]/2 — without expansion, `const Box&` lowered to `Reference(nullptr)` after substitution and field / method access on the param tripped a runtime placeholder. Fix in [src/semantics/substitute.cpp](../../src/semantics/substitute.cpp) adds an `InjectedClassName` bundle threaded through the walker: when instantiating a class template, the bundle carries the synth `TemplateId` for the current spec plus two key channels — (a) `Declaration*` keys for the primary class type Decl AND each same-named ctor Decl (the resolver pins one of these on bare class-name NameRefs when the body has a single ctor); (b) the bare name as a fallback when the resolver couldn't pin (multi-ctor classes like `std::vector` see lookup return many candidates and leave `resolved_decl` null), gated on a type-shape parent (`ReferenceType`, `PointerType`, `QualifiedType`, `ArrayType`, `MemberPointerType`, `FunctionType`, `TemplateArgList`, plus the type slot of `VarDecl` / `ParamDecl` / `FieldDecl`) so VarDecl / member-access name slots don't get accidentally rewritten. The walker also suppresses expansion in the head slot of a `TemplateId` so an explicit `Box<U>` reference doesn't expand to `Box<P><U>`. Pinned by [`tests/unit/tree_interp/injected_class_name.in`](../../tests/unit/tree_interp/injected_class_name.in) and [`tests/std/vector/injected_class_name.in`](../../tests/std/vector/injected_class_name.in). Caveat: the `vector&&` form still has to be spelled `vector<T, Allocator>&&` because the parser can't disambiguate `vector && x` from a binary-`&&` expression without type lookup (separate parsing concern). |
| `max_size()`, `shrink_to_fit()`, `get_allocator()` | Body-only work, no compiler block. |
| `range`-aware ctors (C++23 `from_range_t`) | Needs `<ranges>` work first. |
| `vector<bool>` specialization | Class body present, all methods `throw 0;` — the bit-packed implementation is a separate sub-project. |
| Non-member `erase` / `erase_if` | Body-only work; will use the above-fixed `==`/iterator machinery. |
| `formatter` specialisation | `throw 0;`. Needs `<format>` work. |
| `hash<vector<…>>` | `throw 0;`. Needs the wider `hash` infrastructure. |

## Standards notes

C++23 surface points where the V1 narrows visibly:

- IL ctor calls `allocator_traits<Allocator>::construct(_alloc, ptr, src[i])`. The traits' `construct` is currently a **non-template** narrowed to `(Alloc&, pointer, const value_type&)` — it uses `*p = arg` rather than placement-new. See [`memory.md`](memory.md) for the full conformance breakdown. For trivially-destructible `T` (the test exercises `T = int`) the effect is observable-equivalent. For non-trivial `T` the user-defined ctor is **not** invoked through this path — assignment semantics apply.
- Dtor's per-element `destroy` is currently a no-op (the V1 `destroy` is non-template + no-op). cpplet's `delete[]` then walks per-cell dtors during the storage release, so non-trivial-`T` destruction does still happen — once. The standard contract (one destroy per construct) is satisfied **only** because of that double-coverage; the moment we move to placement-new semantics the per-element destroy must become real.
- `vector<int> v{...}` triggers the implicit-ctor CTAD guide that the
  earlier slice landed (`[over.match.class.deduct]/1.7` shape). The
  test pins this end-to-end; without the apply_ctad work the brace
  init would have hit "multi-element brace-init not yet supported".

## Pending parser / lower blockers surfaced from this header

- Multi-overload functions inside a class body re-parse cleanly after
  substitution **only when params don't trigger the `MultiDecl`
  alias-after-alias trap**. Fix landed in
  [`src/parser/rules/multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp);
  if a new method-shape regresses to "ParenGroup with raw tokens" in
  `--dump-instantiations`, it's likely the same parser corner.
- ~~Sibling for-init scope collision~~ — landed. The scope-builder
  now opens a fresh `ScopeKind::Block` for each `ForStmt`'s init/cond/
  iter/body per [stmt.for]/1, so `for (size_type i = 0; ...) { ... }
  for (size_type i = 0; ...) { ... }` no longer aliases the two `i`s
  in the enclosing function scope. Fix in
  [`src/semantics/scope_builder.cpp`](../../src/semantics/scope_builder.cpp).
- ~~`&v[0]` (address-of a reference-returning method result)~~ —
  landed. Two pieces converged: (1) `lower_type`'s class-scope alias
  chase is now gated on the alias target being non-dependent — primary-
  template `using reference = T&;` stays as-is (`T` is dependent),
  but the substituted instance carries `int&` (concrete) and the
  chase peels through, so `operator[]`'s return type comes out
  `Reference(Int 32 signed)` instead of `?`. (2) `to_rvalue` now
  treats Reference-returning Call / VirtualCall as lvalues and wraps
  them in `LValueToRValue` for consumption by non-ref contexts;
  tree-interp's `LValueToRValue(Call)` auto-derefs when the call's
  rvalue carries a `Value*` payload (honest reference return like
  `AddrOf(...)`) and falls back to the value as-is when the body
  emitted `LValueToRValue(...)` directly (cpplet V1's `std::move`).
