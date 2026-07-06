# Slice 2 — Template-parameter scope and dependent-name marking

Build the `TemplateParams` scope when a template declaration is parsed.
Register each template parameter as a `Declaration` of kind
`TemplateParam`, with `is_dependent = true`. Run a pass over the
resolved AST that marks every `NameRef` resolving to a `TemplateParam`
as dependent on the AST node itself, so later slices (substitution,
instantiation) can find them in O(touched-nodes).

## Why slice 2 alone

- Slice 1 left template declarations syntactically recognised but
  semantically inert: the parameter names are still bare NameRefs to
  the scope builder, and lookups inside the wrapped declaration miss
  them entirely. Anything referencing `T` falls back to whatever was
  declared at outer scope (if anything) — wrong.
- Substitution (slice 3) needs to know *which* NameRefs to rewrite.
  Either we re-do the lookup at substitute-time, or we annotate up
  front. Up-front annotation is cheaper and matches the AST's
  rewrite-in-place philosophy.
- Demand-driven Ambiguous (slice 5) sees dependent and non-dependent
  contexts very differently; having the marker before that lands keeps
  the slice-5 design clean.

## In scope

### Scope-builder changes

- `register_template_decl` builds a `Scope { kind = TemplateParams,
  parent = <outer> }` for the `TemplateDecl`'s parameter list.
- Each parameter becomes a `Declaration` in that scope:
  - `TemplateTypeParam` → `DeclKind::TemplateParam`, name from
    `children[0]` (the NameRef).
  - `TemplateNonTypeParam` → `DeclKind::TemplateParam`, name from
    `children[1]` (the NameRef; `children[0]` is the type).
  - Both flagged `is_dependent = true`.
- The wrapped declaration's introduced scope (Function for FuncDef,
  Class for ClassDecl) is **re-parented** so its lookup chain runs
  through TemplateParams. The wrapped Declaration itself stays
  registered in the outer scope (so callers find it).

### Dependent-name marking

- New flag on `Node`: `bool is_dependent`.
- New pass `mark_dependent_names(SymbolTable&, Node& root)` runs after
  `resolve_ambiguous`. It walks the AST tracking a scope cursor (same
  pattern as the resolver), looks up each `NameRef` it sees, and sets
  `is_dependent = true` when the lookup resolves to one or more
  declarations all flagged dependent. (Mixed results — some dependent,
  some not — leave the NameRef unmarked, since the call site is then
  unambiguous-by-shape.)
- `print_ast` adds a trailing `" dependent"` chip when the flag is
  set, so `--dump-resolved-ast` reveals the annotation.

## Out of scope

- **Substitution.** Slice 3 picks up the `is_dependent` markers to
  drive AST rewriting; slice 2 only sets them.
- **Instantiation.** Slice 4.
- **Deep dependence.** A NameRef inside `T::value` or `vec.size()`
  (where `vec` is `vector<T>`) is conceptually dependent, but we don't
  yet propagate dependence through qualified-name / member-access /
  call expressions. Slice 2 marks only NameRefs that resolve *directly*
  to a TemplateParam.
- **Member templates** — still parent-guarded to `is_decl_scope_kind`.
- **Two-phase lookup.** The standard requires resolving non-dependent
  names at template-definition time and dependent names at
  instantiation time. We do single-phase: lookup at scope-build time,
  re-lookup at instantiate time for dependent subtrees.

## New mechanism summary

| What                            | Where                                 |
|---------------------------------|---------------------------------------|
| `TemplateParams` scope          | per `TemplateDecl`, between outer and wrapped scope |
| `DeclKind::TemplateParam` decl  | inside `TemplateParams`               |
| `Declaration::is_dependent`     | flipped on each TemplateParam decl    |
| `Node::is_dependent`            | flipped on each NameRef that resolves to a TemplateParam |
| `mark_dependent_names()` pass   | new entry point, runs after `resolve_ambiguous` |
| Dump output `(NameRef T dependent)` | rendered when the Node flag is set |

## Risks

**R1. Re-parenting the wrapped scope mid-build.** The wrapped FuncDef
/ ClassDecl creates its introduced scope as a child of the outer
scope. To make `T` visible inside the body we splice in the
TemplateParams scope as the new parent. The splice walks
`old_parent->children`, removes the inner, appends to
`tparam_scope->children`, and patches `inner->parent`. Touched in one
place — `register_template_decl` — so the surgery doesn't leak.

**R2. Out-of-line template member definitions.** `template <typename
T> void Box<T>::foo() { ... }` would need to *attach* to the in-class
declaration, not create a fresh one. Out-of-line definitions land in
the same boat as out-of-line dtors today (we register a function
scope but no declaration). Slice 2's TemplateParams scope wraps the
function scope, but lookup of `T` inside that body still works because
TemplateParams is its parent. Acceptable for slice 2 — full
re-binding to the in-class decl is a separate problem.

**R3. Dependence propagation.** Today `mark_dependent_names` only
flags direct NameRef hits. A more thorough analysis would mark any
expression whose subtree contains a dependent NameRef. We don't need
that for slice 3 (substitute walks the whole AST anyway and only
rewrites flagged NameRefs), so we defer.

**R4. Performance.** The marking pass adds a second AST walk after
the resolver's walk. Both are linear; combined they remain trivially
fast on the stress test. If it ever matters we'll fold the marker
into the resolver's walk.

## Test coverage

Under `tests/unit/symbols/`:

- `symbols_template_func.in` — `template <typename T> T f(T x);`
  expected: TemplateParams scope with one `Decl TemplateParam T`,
  Function scope chained through it.
- `symbols_template_class.in` — `template <typename K, typename V>
  class Pair { K first; V second; };` — two TemplateParam decls, Class
  scope chained through TemplateParams.
- `symbols_template_non_type_param.in` — `template <int N>` — one
  TemplateParam decl named `N`.

Under `tests/unit/resolved_ast/`:

- `template_dependent_marker.in` — `template <typename T> T f(T x) {
  T y = x; return y; }` — every `T` and the `x`/`y` usages get
  resolved; only `T` (which resolves to the TemplateParam) gets the
  `dependent` chip.
- `template_non_type_dependent.in` — `template <int N> int g() {
  return N; }` — the `N` inside the body is marked dependent.

## Exit criteria

- [x] Symbol-table dump shows TemplateParams scope with the params.
- [x] Resolved-ast dump marks NameRefs that hit a TemplateParam.
- [x] No regressions in the existing tests.
- [x] This file gets a "Slice 2 results" section at the end.
- [x] Decision recorded: **proceed to slice 3 (substitute)**.

---

## Slice 2 results

5 new tests, 312/312 passing, 1 existing golden refreshed for the new
`dependent` chip. Binary 483 KB (+1 KB from slice-1 end-state plus
later low-hanging fruits, +21 KB cumulative from pre-templates).

### What worked first try

- **TemplateParams scope splice.** Visiting the wrapped decl with
  `parent` left the outer Declaration where callers expect it, and
  re-parenting the inner Function/Class scope onto the TemplateParams
  scope made `T` reachable from inside the body without changing any
  lookup code. The splice is six lines plus a tracker comment.
- **`introduced_scope = TemplateParams` on the wrapping decl.** Made
  the symbol-table dump render `Decl → TemplateParams → Function/Class`
  as one nested group. Loose anon-scope rendering avoided.
- **`Node::is_dependent` + `mark_dependent_names()` pass.** A
  single-pass walk in resolver.cpp, ~25 lines. Uses the existing
  `lookup()` API — no new lookup surface. All-or-nothing semantics
  on mixed candidate sets keeps the marker conservative.
- **Render chip in `print_ast`.** Single `if (n.is_dependent) out
  << " dependent";` line — applies uniformly to any node kind, so a
  future "mark whole expressions as dependent" extension just sets
  the bit without touching the dumper.
- **Non-type template params** (`template <int N>`). The same
  scope-builder branch handles them via the `TemplateNonTypeParam`
  shape (children = (Type, NameRef [, default])). Marked as
  TemplateParam decl, marked dependent, dumped correctly.

### What needed mid-slice fixing

Nothing notable. The symbol-table dump's "anonymous sub-scope"
detection initially rendered every TemplateParams scope twice
(once as introduced_scope of the outer Decl, once as anon child
of Global). Fix was to point `introduced_scope` at the
TemplateParams scope instead of the inner Function/Class. No
other rewrites needed.

### What slice 3+ picks up

- **Substitution** — slice 3. `substitute(node, mapping)` walks the
  AST and rewrites each `is_dependent` NameRef. Non-dependent
  subtrees are reused (optionally shared) as-is.
- **Instantiation work queue** — slice 4.
- **Deep dependence propagation.** `T::value` and `vec.size()` (where
  `vec : vector<T>`) need to propagate the dependent marker through
  qualified-name / member-access. Today only direct-resolution-to-
  TemplateParam is marked. Slice 3 may need a second pass to bubble
  the bit up.
- **Demand-driven Ambiguous + SFINAE** — slices 5-6.

### Verdict — proceed to slice 3

The TemplateParams scope + dependent-NameRef marker fall out of the
existing architecture cleanly. Substitution can now walk the AST
visiting only `is_dependent` nodes and replace them with the
corresponding template-argument subtree. We have the building blocks.
