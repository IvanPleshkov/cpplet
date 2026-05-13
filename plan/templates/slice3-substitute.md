# Slice 3 — Substitution primitive

Add `substitute(subtree, mapping)` — a deep-copy walk that rewrites
every `is_dependent` NameRef whose `text` appears in `mapping` with a
deep-copy of the mapping target. Operates purely on the already-parsed
AST; never re-invokes the parser, the scope builder, or the resolver.

This is the building block. Slice 4 wraps it with the work queue,
caching, and re-lookup that turns it into a real instantiator.

## Why slice 3 alone

- Slice 2 left the AST tagged: every NameRef that depends on a
  template parameter has `is_dependent = true`. Slice 3 turns that
  tagging into actual rewriting power. After slice 3 we can hand any
  template-body subtree and a parameter-to-argument mapping to one
  function and get a concrete subtree back.
- Keeping substitute isolated from "when to instantiate" / "which
  cache slot" lets us validate the rewrite logic against golden tests
  before the queue mechanism complicates the picture.
- Slices 4-6 layer cleanly on top: slice 4 is "drive substitute from
  TemplateId usages, dedupe by (template, args)"; slices 5-6 are
  "substitute might fail; treat the failure as a candidate-pruning
  signal instead of a hard error."

## In scope

### `substitute(subtree, mapping)` API

```cpp
using SubstitutionMap = std::unordered_map<std::string_view, const Node*>;

NodePtr substitute(const Node& subtree, const SubstitutionMap& mapping);
```

- `subtree` is the wrapped declaration of a `TemplateDecl` (typically
  a `FuncDef`, `FuncDecl`, or `ClassDecl`), or any sub-tree of one.
- `mapping` maps each template-parameter name to the AST node that
  should replace it. Mapping values are borrowed (raw pointers); the
  function deep-copies them at each use site.
- Returns a fresh `NodePtr` owning the substituted subtree. The
  original `subtree` is never mutated.

### Substitution rules

- Visit each node. If `node.is_dependent && node.kind == NameRef`
  and the mapping has a value for `node.text`, return a `deep_copy`
  of the mapping target.
- Otherwise: create a fresh node copying every payload field
  (`kind`, locations, keyword_id, punct_id, text, int_value,
  float_value, is_dependent), and recurse into each child.
- The mapping target itself may contain `is_dependent` NameRefs (the
  argument is itself dependent on an enclosing template's parameter).
  Those stay flagged in the result, so a future substitute() call with
  a wider mapping can rewrite them too.

### Driving substitution from the CLI

A new `--dump-instantiations` mode:

1. Run the existing pipeline (preprocess → parse → scope-build →
   resolve → mark-dependent).
2. Walk the resolved AST. For every `TemplateId` whose first child
   (the template name) resolves to a declaration with `is_template`,
   look up the matching `TemplateDecl` AST node, pair its
   `TemplateParamList` against the `TemplateArgList`, build a
   `SubstitutionMap`, and call `substitute(wrapped, mapping)`.
3. Print the resolved AST first, then each unique substitution as a
   trailing block:

```
(Root … original AST …)
== Substitution: identity<int> ==
(FuncDef
  (BuiltinType int)
  …)
```

Deduplication by `(template-name, arg-spelling-tuple)` so the same
TemplateId appearing twice prints once.

## Out of scope

- **Work queue / lazy expansion / caching keyed by full AST.** Slice 4.
- **Re-resolution of the substituted subtree.** After substitute,
  NameRefs inside the new subtree (locals, free names) still point to
  the *original* scopes' Declarations (their `ast_node` back-pointers
  refer to the template body). Re-binding is slice 4.
- **Mangled names.** The substituted FuncDef keeps the original
  template name as its NameRef. Slice 4 will introduce mangled-name
  declarations.
- **SFINAE.** Substitution always succeeds at slice 3. If the
  result is nonsensical (e.g. `int::value`), we don't notice —
  downstream phases will eventually complain. Slice 6 turns
  substitution failures into candidate-pruning signals.
- **Nested templates that share parameter names.** Two enclosing
  templates with the same parameter letter `T` would collide. We rely
  on the fact that our `mark_dependent_names` pass marks against the
  innermost match. A more thorough analysis would carry scope info
  through the mapping. Deferred.
- **Substituting into TemplateParamList of the wrapped decl.** If the
  wrapped decl is itself a TemplateDecl (member templates), the
  inner template's param list would need shielding from substitution.
  Member templates aren't in scope yet (slice 1 R4) so this doesn't
  bite today.
- **Default template arguments.** If `TemplateArgList` has fewer args
  than `TemplateParamList`, we'd need to pull from the parameter's
  default expression. Slice 3 just bails on count mismatches.

## Risks

**R1. Deep-copying argument subtrees.** Each use of a template
parameter triggers a fresh `deep_copy` of the mapping target. For
mappings with large class types this is O(args × uses × arg-size).
Acceptable for slice 3; slice 4 can introduce structural sharing of
non-dependent fragments if it becomes hot.

**R2. The mapping is keyed by `string_view` of `node.text`.** That
view's lifetime is the source buffer, which outlives the symbol
table and any callers. Safe, but worth a one-liner comment so a
future contributor doesn't switch to `std::string` "for safety" and
regress allocations.

**R3. `is_dependent` outside NameRefs.** Today only NameRefs get
the marker. If slice 4 starts propagating dependence up the tree
(e.g. marking a whole `BinaryOp` as dependent because a child is),
the substitute walker should still work — it just won't try to
replace the outer node, only the inner NameRefs. The flag on the
outer node becomes informational.

**R4. CLI vs in-process testing.** Substitute is a small pure
function; a C++ unit test would be ideal. But the project's harness
is golden-text-based and adding a parallel C++ test framework is
slice-4-level work. The `--dump-instantiations` CLI mode covers the
substitution behaviour for goldens; failures show up as wrong
substituted ASTs.

## Test coverage

Under `tests/unit/instantiations/`:

- `instantiate_func_template.in` —
  `template <typename T> T identity(T x); int f() { return
  identity<int>(5); }`. Verifies type-param substitution.
- `instantiate_class_template.in` —
  `template <typename K, typename V> struct Pair { K first; V second;
  }; Pair<int, int> *p;`. Multi-param, class-template form.
- `instantiate_non_type_param.in` —
  `template <int N> int g() { return N; } int call() { return g<5>();
  }`. Non-type substitution (NameRef N → IntegerLit 5).
- `instantiate_nested.in` — `vector<vector<int>>` form (using a
  user-typed `vector`-like template). Outer substitution preserves
  the inner template-id's structure.
- `instantiate_dedup.in` — same TemplateId appears twice; only one
  substitution block emitted.

## Exit criteria

- [x] `substitute()` lives in `src/semantics/substitute.{h,cpp}` and
      is independent of the resolver / scope builder.
- [x] `--dump-instantiations` produces deterministic output (sorted
      by canonical spelling).
- [x] All slice-3 goldens pass; no regressions in 312 existing tests.
- [x] This file gets a "Slice 3 results" section.
- [x] Decision recorded: **proceed to slice 4 (work queue)**.

---

## Slice 3 results

5 new tests under `tests/unit/instantiations/`, 317/317 passing.
Two parser fixes landed alongside (see "what needed mid-slice
fixing"). Binary 504 KB (+21 KB from slice-2 end-state).

### What worked first try

- **`substitute()` primitive.** ~30 lines. Single recursive walk:
  if `(is_dependent && NameRef && in mapping)` deep-copy the target,
  otherwise copy node + recurse children. The `deep_copy` already
  preserves `is_dependent`, so nested-template arguments stay
  flagged for a future substitution pass.
- **CLI dedup by canonical spelling.** A small `spell()` helper
  turns any type/expression subtree into a canonical string
  (`identity<int>`, `Box<Box<int>>`, `times_n<5>`). Sorting by
  spelling gives deterministic golden output regardless of which
  TemplateId appears first in the source.
- **Class templates, function templates, non-type params, nested
  templates.** All covered by the same primitive. The `Box<Box<int>>`
  case produces two substitution blocks (outer + inner) because
  walking the AST sees both TemplateIds.

### What needed mid-slice fixing

**P1. `return x * y;` mis-parsed as a pointer declaration.** The
pointer-type rule fires on `[NameRef, *, NameRef, ;]` and the body
of any non-trivial template body trips it (`return x * N;`). Pre-
existing bug — the stress test happened to avoid the shape. Fix:
in pointer-type and reference-type's NameRef-Type branch, refuse
when the left context is `return` or `case` — those keywords open
an unambiguous expression context.

**P2. `times_n<5>(2)` parsed as a comparison chain.** The slice-1
`template-id-ambig` rule only accepted a single `NameRef` between
`<` and `>`. Extended to also accept `IntegerLit`, covering non-
type template-args.

Both fixes are small and feel right — both add explicit context
where the parser previously over-committed to one of two valid
shapes. No regressions in the 312 prior tests.

### What slice 4+ picks up

- **Work queue & lazy expansion.** Today every TemplateId in the
  source produces a substitution at dump time. A real instantiator
  expands on demand and caches results by (template, args).
- **Re-resolution of the substituted subtree.** Locals inside the
  substituted FuncDef still point (via `Declaration::ast_node` on
  the symbol-table side) to the *template* body's nodes. Slice 4
  re-runs scope-build + resolve on the freshly substituted tree.
- **Mangled names.** The substituted decl keeps the same name. Real
  instantiation registers a fresh `Declaration` named e.g.
  `identity<int>` so call sites can lookup it directly.
- **SFINAE** — slice 5/6.
- **Substituting into nested member-access / qualified-name** —
  slice 3 sees only NameRef leaves; `T::value` after substitution
  becomes e.g. `int::value` which is nonsense but doesn't crash.

### Verdict — proceed to slice 4

The substitute primitive is small (~30 lines of core logic) and
the `--dump-instantiations` mode shows it working on every target
case we wrote. Slice 4 wraps this with a queue + caching + re-
resolution and we have a real instantiator.
