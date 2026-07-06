# Slice 5 — Basic overload resolution

Resolve which `Declaration` each call-site name refers to when lookup
returns more than one candidate. For slice 5 we use the simplest
discriminator that works on real code: **argument count**. Type-match
tie-breaking and template-argument deduction wait for slices 6-7.

A pragmatic note: the original slice-5 sketch (in
[demand-driven-ambiguous.md](demand-driven-ambiguous.md)) layered a
full state-based refactor of `Ambiguous` underneath the overload
machinery. After looking at the existing code paths, we're deferring
that refactor — the eager mutate-in-place resolver works fine for the
cast / template-id cases we have, and the overload-set case fits
better as a direct *annotation* on the callee NameRef than as another
Ambiguous shape. The state-based Ambiguous design is still on the
books for SFINAE (slice 6); slice 5 just doesn't need it yet.

## Why slice 5 alone

- Slice 4 made templates instantiate, but the resulting symbol table
  now contains *more* declarations sharing a name (the original
  template, the bare-name parameter Decls, every mangled instance).
  Without overload selection, `f(5)` against a multi-candidate
  symbol table is unanswerable — and the next slice (SFINAE) needs a
  working overload model to attach failures to.
- A single call-site annotation pass is enough to land working
  overload selection. We don't need a new AST kind or a new pass
  pipeline — just one more semantic walk that the dumper renders.
- Argument-count matching covers the dominant real-world case
  (different arities for the same name) and exposes the few cases
  where ties truly need type info (slice 7 territory).

## In scope

### New `Node` field

```cpp
struct Node {
    // existing fields …
    const Declaration* resolved_decl = nullptr;
};
```

Forward-declares `Declaration` in `ast.h`. The pointer is set by the
overload-resolution pass and consulted by the dump. `nullptr` means
"unresolved / not applicable." Not copied by `deep_copy` — the new
context (instances, transplanted subtrees) re-resolves from scratch.

### `resolve_overloads()` pass

A new pass in `src/semantics/overload.cpp` that runs after
`resolve_ambiguous` and `mark_dependent_names`:

```cpp
void resolve_overloads(SymbolTable& st, Node& root);
```

Walks the AST. For every `CallExpr(callee, args)`:

1. Identify the callee's name (`NameRef::text` or
   `QualifiedName`'s last component).
2. Run a lookup from the current scope.
3. Filter candidates: only `DeclKind::Function` survive. (Templates
   resolved by slice 4 also register an instance Decl + the
   original is_template Decl; we keep both, the instance wins on
   exact-arg-count match.)
4. If a single candidate matches the call's arg count (counting
   `ArgList` children), set `callee.resolved_decl` to it.
5. If multiple candidates tie on arg count, leave
   `resolved_decl = nullptr` and flag the situation as ambiguous-
   tie in the dump (a chip `overloads(N)`).
6. If zero candidates match, leave nullptr (no diagnostic — the
   call may still be valid against an as-yet-unseen extension).

The same pass also handles trivial single-candidate annotations:
when a `CallExpr` callee has exactly one candidate (no overload),
we still set `resolved_decl` so the dump can show the link. This
is useful for slice-6 diagnostics and slice-7 deduction.

### Dump format

`print_ast` renders the chip when `resolved_decl != nullptr`:

```
(NameRef f → f@2:0)        ; resolves to the f declared at line 2 col 0
(QualifiedName → a::b@5:4)  ; on a qualified callee
```

The location-tagged target avoids ambiguity in dumps when two
declarations share the same name (template + instance + bare-name).
For instances created in slice 4 the resolved_decl points at the
instance Decl, whose `name` already includes the mangled form
(`identity<int>`), so the chip renders that name verbatim.

If the resolution is a tie, the chip becomes `overloads(N)` where
`N` is the candidate count.

## Out of scope

- **Type-based tie-breaking.** Slice 7 (template-argument deduction)
  picks this up; slice 6 (SFINAE) needs it to prune candidates.
  Today multi-candidate-with-matching-arg-count stays unresolved.
- **Implicit conversions.** Even `f(int)` vs `f(double)` against
  `f(3)` requires comparing IntegerLit vs double for an implicit
  promotion. Slice 7.
- **Member-function calls.** `obj.method(x)` has the callee inside
  a `MemberAccess`; the lookup would have to start in `obj`'s
  class scope. Deferred.
- **Operator overloading.** Resolution of `a + b` against
  user-defined `operator+(A, B)`. Future slice.
- **State-based Ambiguous refactor.** Stays deferred. Eager mutate-
  in-place is unchanged in slice 5.
- **SFINAE failures.** Slice 6 — when substitute() fails on a
  template candidate, prune it instead of crashing.

## Risks

**R1. Instance vs original template selection.** After slice 4 the
symbol table has `Decl Function identity<int>` AND `Decl Function
identity template` in the same scope. Lookup on `identity` returns
both. Arg-count match: the instance has 1 param, the original has 1
param too — tie. We need to break the tie: **prefer the instance**
(it has concrete types; the original is_template Decl is the
"genericised" form that produced the instance). Implementation:
filter out `is_template` candidates when at least one non-template
candidate is present. Slice 6 will revisit when SFINAE makes some
template candidates valid and others not.

**R2. Bare-name shadow declarations.** `register_declaration` on a
substituted instance also creates a `Decl Function identity`
(unmangled) inside Global because the visitor doesn't know the
caller wanted only the mangled form. We saw this in slice 4's
in-progress output. Filter: in `resolve_overloads`, skip
declarations whose `ast_node` is in an instance subtree (we can
detect: the instance Decl's `ast_node` is the wrapped instance
tree, and any other Decl pointing into that same tree is shadow
state we created mechanically). The cleanest fix in
slice 5 is "deduplicate by `ast_node`": within an overload set,
two Decls pointing to the same `ast_node` count as one, and the
mangled-name Decl wins.

**R3. NameRef inside a QualifiedName callee.** `a::b(x)` has a
QualifiedName as the callee. The resolved_decl belongs on the
*outermost* callee node (the QualifiedName), not on the inner
NameRef `b`. Both work in principle; choose the outermost so the
dump cleanly annotates the whole qualified reference.

**R4. Argument count vs ParamList shape.** `ParamList` children
include `ParamDecl`s — count those, not raw children. Variadic
params (`...`) bump up the matchable count to "≥N"; we don't have
variadics yet so this stays a strict-equality check.

## Test coverage

Under `tests/unit/resolved_ast/`:

- `overload_arg_count.in` — two `f` declarations with different
  arities; one call resolves to each.
- `overload_template_vs_concrete.in` — a concrete `f(int)` plus a
  template `f<T>(T)` instance. Call to `f(5)` after slice 4
  produces both candidates; arg-count is tied; the non-template
  (mangled-instance) wins via R1's tie-breaker.
- `overload_tied.in` — two `f(int)` declarations (one shadowed),
  arg-count match yields a tie; chip reads `overloads(2)`.
- `overload_call_through_qualified.in` — `ns::f(5)` resolves via a
  QualifiedName callee.

## Exit criteria

- [x] `Node::resolved_decl` lives in `ast.h` with a forward-declared
      `Declaration`.
- [x] `src/semantics/overload.{h,cpp}` contains the new pass.
- [x] `--dump-resolved-ast` shows the resolved-decl chip on call
      sites.
- [x] All slice-5 goldens pass; no regressions in the 322 prior
      tests (now 326).
- [x] This file gets a "Slice 5 results" section.
- [x] Decision recorded: **proceed to slice 6 (SFINAE)**.

---

## Slice 5 results

4 new resolved_ast goldens, ~120 lines of new code total. 326/326
tests passing. Binary 505 KB (+1 KB).

### What worked first try

- **`Node::resolved_decl` back-pointer** (~5 lines including the
  forward-decl and the deep_copy non-copy). The forward-decl
  pattern keeps `ast.h` clean of semantics; `ast.cpp` pulls in
  `declaration.h` for the print path.
- **`resolve_overloads()` pass** (~80 lines). Single-walk with a
  scope cursor (the same pattern as `mark_dependent_names` and
  the eager resolver). For each `CallExpr`, extract the callee
  path, look it up, filter to functions, dedupe by `ast_node`,
  arg-count match, tie-break non-template-wins.
- **Dedupe by `ast_node`** (slice 5 R2). After slice 4, an
  instance Decl and its bare-name shadow point at the same AST
  node — `unordered_set<const Node*>` deduplicates them in one
  line. No special-case logic for "is this a shadow."
- **Tie-break non-template-wins** (slice 5 R1). When concrete and
  template candidates share an arity, prefer the concrete. Two
  lines. Will be revisited by slice 7 (deduction) when the
  template *is* the right pick after deduction.
- **`-> name@line:col` chip rendering.** Slot in the dump after
  the existing `dependent` chip — same pattern, one extra `if`.
  The `@line:col` cleanly disambiguates same-name decls without
  needing scope qualifiers.

### What needed mid-slice fixing

Nothing notable. The first thing I tried (single-walk annotation
pass, no AST-shape changes, no state-bearing refactor of
`Ambiguous`) is what shipped.

### What slices 6-7 pick up

- **Substitution-failure pruning (SFINAE).** Slice 6 — when a
  template candidate substitutes to nonsense (e.g. `int::value`),
  prune it from the overload set instead of crashing later.
  Hooks into the same `resolve_overloads` path: try each
  template candidate, attempt the substitute, drop the failed.
- **Type-based tie-breaking.** Slice 7 — `f(5.0)` against
  `f(int)` and `f(double)` shouldn't tie on arg-count; type
  matching picks `f(double)`. Requires a small `infer_type()`
  on literals plus traversal of named types through `Declaration`
  back-pointers.
- **Template-argument deduction.** Slice 7 again — `f(5)` without
  `<int>` should still drive `template <T> f(T)` instantiation.
  Today the call falls through to the non-template variant by
  the tie-breaker; with deduction the template would actually
  participate in the candidate set as `f<int>`.
- **Member-function calls.** `obj.method(x)` — callee is a
  `MemberAccess`, lookup starts inside the receiver type. Future.
- **State-based `Ambiguous`.** Still deferred. May be picked up
  alongside SFINAE if the design becomes useful there.

### Verdict — proceed to slice 6

Overload resolution lands as a single annotation pass without
touching the existing `Ambiguous` mechanism. SFINAE plugs into the
same path: extend the candidate-filtering step to *attempt
substitution* for template candidates and drop the failures.
