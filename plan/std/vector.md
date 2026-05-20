# `<vector>`

**Status:** 🟡 partial — IL-ctor, read-side accessors, range-for, the
write-side `push_back` / `pop_back` / `clear` / `reserve` quartet,
plus the dtor all go end-to-end through `allocator_traits`.

Per-element construct/destroy + storage acquisition all route through
the bound `Allocator` (not bare `new T[N]`) per [vector.cons]. The
default allocator hits `new T[N]` / `delete[]` under the hood; a
custom Allocator is observed through the standard hooks.

## What works (test-backed)

| Test | Exercises |
|------|-----------|
| [`tests/std/vector/basic_il_ctor.in`](../../tests/std/vector/basic_il_ctor.in) | `std::vector<int>{10,20,30,40}` initializer-list ctor, `size()`, `operator[]`, dtor — printed via `std::cout` so each value is visible in the golden |
| [`tests/std/vector/range_for.in`](../../tests/std/vector/range_for.in) | `for (int x : v)` desugar through the iterator typedefs (`iterator = pointer = typename allocator_traits<Alloc>::pointer`) — both non-const and `const auto&` over a `const vector&` |
| [`tests/std/vector/push_back_growth.in`](../../tests/std/vector/push_back_growth.in) | Geometric-growth path (cap 0→1→2→4→8), element preservation across reallocations, implicit-`this` dispatch on the bare `_grow_storage(...)` call from inside `push_back` |
| [`tests/std/vector/pop_back_clear.in`](../../tests/std/vector/pop_back_clear.in) | `pop_back` (size−1, traits-driven destroy), `clear` (mass destroy, capacity preserved), buffer reuse after clear |
| [`tests/std/vector/reserve.in`](../../tests/std/vector/reserve.in) | `reserve(n)` widens capacity, push_backs within the reserved range don't reallocate (verified by `data()` pointer stability), shrinking reserve is a no-op |

Real (non-`throw 0;`) bodies in the header:

- `vector() noexcept(...)` / `vector(const Allocator&) noexcept` — default + alloc-only ctors.
- `vector(initializer_list<T>, const Allocator& = Allocator())` — IL ctor through `allocator_traits<Allocator>::allocate / construct`.
- `~vector()` — through `allocator_traits<Allocator>::destroy / deallocate`.
- `begin() / end() / cbegin() / cend()` — both const and non-const overloads.
- `empty()`, `size()`, `capacity()`, `data()`.
- `operator[]` (const + non-const), `at()` (with bounds check throwing on overflow), `front()`, `back()`.
- `push_back(const T&)`, `pop_back()`, `clear()`, `reserve(n)` — all routed through the private `_grow_storage(new_cap)` helper for the migration path.

## Known gaps

| Gap | Blocker / next step |
|-----|---------------------|
| Remaining write-side APIs (`emplace_back`, `insert`, `erase`, `resize`, `assign`) | Same growable-storage substrate is now in place via `_grow_storage`; these are mostly variations on the migration loop plus arg-forwarding (emplace_back needs the variadic `construct<Args...>` path that the memory tests already pin). |
| `push_back(T&&)` rvalue overload | Resolver sees two `push_back` overloads at the same class scope and rejects member lookup as "ambiguous member — multiple subobjects" (mis-applied diagnostic). Single `const T&` covers both call sites for V1; restoring the `&&` overload needs the receiver-class lookup to collapse same-name-different-signature methods into one overload set before the subobject-ambiguity guard fires. |
| Copy / move ctor + assignment | Same growable-path machinery; also needs `allocator_traits::select_on_container_copy_construction` for the COCC rule |
| `swap` | Trivial once member field swap is wired; gated on the same allocator-propagation flags |
| Iterator types | Defined as raw `pointer` / `const_pointer` via traits — accessors return them and they work as pointers. Real `reverse_iterator` plumbing needs `<iterator>` first |
| `max_size()`, `shrink_to_fit()`, `get_allocator()` | `throw 0;` |
| `range`-aware ctors (C++23 `from_range_t`) | Needs `<ranges>` work first |
| `vector<bool>` specialization | Class body present, all methods `throw 0;` — the bit-packed implementation is a separate sub-project |
| Comparison ops + non-member `erase` / `erase_if` | `throw 0;` |
| `formatter` specialisation | `throw 0;` |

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
