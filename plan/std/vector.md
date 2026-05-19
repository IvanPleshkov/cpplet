# `<vector>`

**Status:** 🟡 partial — IL-ctor + read-side accessors + dtor go end-to-end through `allocator_traits`.

Per-element construct/destroy + storage acquisition all route through
the bound `Allocator` (not bare `new T[N]`) per [vector.cons]. The
default allocator hits `new T[N]` / `delete[]` under the hood; a
custom Allocator is observed through the standard hooks.

## What works (test-backed)

| Test | Exercises |
|------|-----------|
| [`tests/std/vector/basic_il_ctor.in`](../../tests/std/vector/basic_il_ctor.in) | `std::vector<int>{10,20,30,40}` initializer-list ctor, `size()`, `operator[]`, dtor — printed via `std::cout` so each value is visible in the golden |

Real (non-`throw 0;`) bodies in the header:

- `vector() noexcept(...)` / `vector(const Allocator&) noexcept` — default + alloc-only ctors.
- `vector(initializer_list<T>, const Allocator& = Allocator())` — IL ctor through `allocator_traits<Allocator>::allocate / construct`.
- `~vector()` — through `allocator_traits<Allocator>::destroy / deallocate`.
- `begin() / end() / cbegin() / cend()` — both const and non-const overloads.
- `empty()`, `size()`, `capacity()`, `data()`.
- `operator[]` (const + non-const), `at()` (with bounds check throwing on overflow), `front()`, `back()`.

## Known gaps

| Gap | Blocker / next step |
|-----|---------------------|
| All write-side APIs (`push_back`, `emplace_back`, `insert`, `erase`, `clear`, `resize`, `reserve`, `assign`, `pop_back`) | Need growable-storage path: a second allocation + element migration. Element migration depends on a real `allocator_traits::construct` (currently V1-narrowed). |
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
- Unqualified member access on a class field inside a method body
  needs `this->_alloc.foo()` rather than `_alloc.foo()` — see vector's
  IL ctor / dtor for the workaround pattern. Fix is on the parser
  agenda; until then **document the `this->` requirement in every new
  body** that calls through a class-typed field.
