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
| ✅ ~~Copy / move ctor dispatch~~ — landed | Three compiler-side fixes: (1) `pick_constructor` is now type-aware — when multiple ctors match by arity, each candidate's param types are scored against the lowered arg types, so `H b(a)` with both `H(int)` and `H(const H&)` ctors picks the copy ctor. (2) `build_class_ctor_call_block` uses `bind_ref` for Reference-typed params, mirroring `lower_call_args` — copy ctor's `const T&` param receives a `Value*` instead of a struct value. (3) NamedCast lowering for Reference target types (`static_cast<T&&>(lvalue)`) routes through `bind_ref` so the result carries an honest `Value*` payload — required for move-ctor dispatch on xvalues. Pinned by [`tests/std/vector/copy_move_ctor.in`](../../tests/std/vector/copy_move_ctor.in). Caveat: the class-template self-reference param type (`const vector&` inside `vector<T, Allocator>`) lowers to `Reference(nullptr)` because cpplet's substitution doesn't yet expand the injected class name — std/vector writes the full `vector<T, Allocator>` instead. |
| ✅ ~~`operator==` for class types~~ — landed | Two compiler-side fixes: (1) `infer_type` for `MemberAccess` now peels one `ReferenceType` / `QualifiedType` layer on the receiver, so `p.x` where `p` is `const P&` returns the field's `int` type instead of null; the rank_args_vec "null = free pass" loophole that caused the user op== to be picked for plain `int == int` is closed. (2) `conversion_rank` extended to compare two `TemplateId` nodes by their resolved class Declaration + arg list, even when their head spellings differ (qualified vs unqualified post-substitution). Pinned by [`tests/std/vector/equality.in`](../../tests/std/vector/equality.in). Remaining gap: `operator<=>` body is still `throw 0;` (needs a real comparison-result-returning impl) and `operator!=` isn't auto-derived from `==` per C++20 [over.match.oper]/9. |
| ✅ ~~`push_back(T&&)` overload dispatch~~ — landed | Three compiler-side fixes: (1) `conversion_rank` for ReferenceType param now treats rvref-binding-lvalue as `kSubRefBindInvalid` instead of a 1-tick penalty — without this, `&&` ranked better than `const&` for lvalue args because the cv-adjust hit on the const side outweighed the mismatch penalty. (2) `resolve_member_call` extracts the receiver-class lookup path from TemplateId receivers (qualified or not) and walks past the TemplateParams scope wrapper to the class scope — without this the resolver never even ran pick_best on `v.push_back(...)` for templated receivers. (3) IR lowerer adds an AST-side tiebreak (`ReferenceType.punct_id` for `&` vs `&&`) when `find_method` reports two same-name same-const-ness hits as ambiguous, sidestepping the primary-vs-substituted ast_node mismatch in `fn_ast_to_ir_`. Pinned by [`tests/std/vector/push_back_rvalue.in`](../../tests/std/vector/push_back_rvalue.in). |
| `at(n)` const + non-const overloads | The const-vs-non-const split is already disambiguated by `find_method`'s `pick_by_const`. The remaining gap is calling on a const receiver — cpplet's IR strips cv on receivers, so the non-const overload always wins regardless of receiver const-ness. Tests calling on const receivers still work since their bodies happen to match. |
| 🔥 `emplace_back<Args...>(args...)` | **Deferred — needs member-template-of-class-template architectural work.** Three pieces converge to make this fail: (1) `resolve_member_call` extracts the inner template's params (`A = int, int`) but not the outer class's (`T = int`), so the substituted body keeps class fields pinned to the primary template's slots. (2) The materialised instance's canonical name uses the primary class's prefix (`vector::emplace_back<int, int>`, not `vector<int>::emplace_back<int, int>`), so it doesn't unambiguously identify which `vector<X>` instance owns it. (3) The IR's `collect_functions` walks `inst->tree` for member-template instances with `owning_class = nullptr` — the FuncDef has no `this` param and class-field references inside the body lower as "ambiguous or unresolved name". A V1 heuristic that picks "the unique `V<X>` instance whose `specialization_of` matches the eb instance's owning primary" got `eb` working in isolation, but std headers bring multiple `vector<X>` specs so the disambiguation tie-breaks ambiguously. Proper fix: thread the receiver type through `materialise_pick`, augment the canonical name with the substituted outer-class instance name, and have `collect_functions` look up the owning IR Class by that fully-qualified name. |
| Reverse iterators (`rbegin`/`rend` + `crbegin`/`crend`) | Defined as `std::reverse_iterator<iterator>`. Need to verify the `<iterator>` template actually instantiates end-to-end (`operator*` / `operator++` / `operator--` / `operator+` etc.). Probably a separate slice of compile-time work for the wrapper class. |
| Remaining write-side APIs (`insert`, `erase`, `resize`, `assign`) | Same growable-storage substrate is now in place via `_grow_storage`. These are mostly variations on the migration loop — the compiler doesn't block them once the above are in. |
| `swap` | Member field swap path. Mostly body work now that copy / move ctor dispatch lands; plus `allocator_traits` propagation flags. |
| `operator= ` (copy / move assign) | Same dispatch family as copy / move ctor — once `pick_constructor`'s type-aware logic generalises to `pick_method` for operator-resolution, the assign overloads slot in. Body work is largely identical to ctor (destroy then copy / move). |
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
