# Parser architecture — skeleton + rule-rewriting hybrid

Status: **production**. The skeleton is the default and only parser
path; `--pure-rules` and the historical `CPPLET_HYBRID_SKEL` gate are
removed. Correctness gate: the full unit + std test suite.

---

## Pipeline

`parse_tokens_spike` ([parser.cpp](../../src/parser/parser.cpp)) wires
three `Phase`s ([pipeline.h](../../src/parser/pipeline.h)):

```
PreFoldPhase  →  SkeletonPhase  →  RuleFixpointPhase
```

**PreFoldPhase** (`prefold_groups` in
[parser.cpp](../../src/parser/parser.cpp)) builds
`ParenGroup` / `BracketGroup` / `Block` / `ClassBody` containers from
balanced punctuators in one O(N) sweep over the raw token stream.

**SkeletonPhase** (`run_skeleton_pass`) walks the tree bottom-up. The
implementation is split across four files for navigation:

- [skeleton.cpp](../../src/parser/skeleton.cpp) — `walk_recursive`,
  `try_apply_at`, run-scope counters, trace helpers, public entry.
- [skeleton_compose.cpp](../../src/parser/skeleton_compose.cpp) —
  `compose_leaves_at_scope`, `compose_types_at_scope` (priority-first
  restart over composer rules).
- [skeleton_decls.cpp](../../src/parser/skeleton_decls.cpp) —
  `try_decl_at`, `try_class_member_at`; dispatch into
  `*_logic::try_match` per leading-token shape.
- [skeleton_internal.h](../../src/parser/skeleton_internal.h) — shared
  internals between the three .cpp files.

At each container `walk_recursive`:

1. recurses into all children first (bottom-up — composer guards
   inspect canon'd grandchildren via `parent.children` peeks);
2. canonicalises leaves (`TokenId → NameRef`, type-keyword composition
   into `BuiltinType`, literal wrapping, `this → ThisExpr`);
3. composes types (`qualified-type-const`, `template-disambiguator`,
   `typename-prefix`, `qualified-name`, `template-id-typed`,
   `member-pointer-type`, `pointer-type`, `reference-type`,
   `array-type`) via priority-first restart that mirrors the
   rule-engine dispatcher's restart-zero semantics;
4. at decl-scope (`Root` / `NamespaceBody` / `ClassBody`), folds decl
   shapes via extracted `*_logic::try_match` (namespace, class, enum,
   func-def, func-decl, ctor-def, ctor-decl, template-decl) and Rule
   objects held statically (using-alias, using-directive, typedef,
   concept, static-assert, var-decl, multi-decl).

A `Node::skel_walked` flag short-circuits redundant re-walks: when
`namespace_decl_logic` moves children from an already-walked Block
into a fresh wrapper, the wrapper's walk skips the recurse + compose
passes and only runs decl-folding (the actually-new work at the new
container's level).

A fresh-decl-start guard (`is_decl_terminator`) keeps the skeleton
from mis-folding inside compound declarations — only positions
immediately after a `;` or another completed decl are decl-fold
candidates.

`Block` is **not** a decl-scope. Inside function bodies the `T x(y)`
shape is ambiguous (var-decl with paren-init vs func-decl with
type-param) and only the rule-engine's priority semantics resolves
it correctly; Block-scope decls go through the main fixpoint.

**RuleFixpointPhase** runs the rule-engine over a reduced rule set
(`spike_rules()` in
[spike_rules.cpp](../../src/parser/spike_rules.cpp)). Skipped:
leaf-conversion rules + composers the skeleton handles fully
(`qualified-type-const`, `template-disambiguator`, `typename-prefix`,
`member-pointer-type`, `pointer-type`, `reference-type`,
`operator-name`, `access-spec`, `elaborated-type-spec` — registered
with `skeleton_only()` rather than `add()`). What stays:

- expression-level rules (paren-expr, binary-op, unary-prefix,
  member-access, subscript-expr, func-call, sizeof, decltype, cast-\*,
  …);
- ambiguity resolvers (`cast-unary-ambig`, `template-id-ambig`);
- statement-level rules (if-stmt, while-stmt, for-stmt, return-stmt,
  expr-stmt, …);
- decl wrappers (`decl-modifier`, `alignas-spec`, `attribute-list`,
  `base-spec`, `deduction-guide`);
- the remaining composers (`array-type`, `qualified-name`,
  `template-id-typed`) — kept as fallback for cross-rule interactions
  the skeleton's local fixpoint doesn't catch (see the registration
  comments in `spike_rules.cpp` for specifics).

## Diagnostics

- `CPPLET_PARSER_STATS=1` — main-fixpoint counters (passes, apps,
  apply_calls, kind_skips, inner_iters, outer_passes) and skeleton
  counters (matches, positions_walked, leaves_canon).
- `CPPLET_PARSER_STATS=12` — also dumps the top-K per-rule
  apply_calls / inner_iters in the main fixpoint.
- `CPPLET_SKEL_TRACE=1` — each successful skeleton rule/logic fire +
  every container walk entry on stderr.
- `CPPLET_SKEL_TRACE=2` — also failed `try_decl_at` attempts and
  `try_apply_at` skips (very noisy on large input).

## Determinism, not byte-identical AST

Earlier iterations treated `--pure-rules` as a consistency gate —
every test should produce a byte-identical AST whether through the
skeleton or pure rule engine. **That invariant was dropped** when the
skeleton became the only path: the flag is removed,
`spike_rules_hybrid_post()` is merged into `spike_rules()`, and tests
assert against the skeleton's canonical output.

Remaining guarantees:

- **Determinism** — same input → same output every time. Skeleton +
  rule-engine are both deterministic given the same rules in the same
  order.
- **Correctness** — 839/0 unit + 444/0 std (14 skipped via `.skip`
  files for compiler blockers tracked in
  [compiler-blockers.md](../std/compiler-blockers.md)).
- **Test suite is the gate** — behavioural correctness via
  `--execute` / `--dump-ast` / `--dump-tree-ir` against golden
  `.expected` files. Skeleton-divergent ASTs are acceptable when the
  test suite still passes.

Several `.expected` files were regenerated when the skeleton became
default — cases where the skeleton's parse is more correct than the
rule-engine's previous output:

- `class_virtual.expected` — `int g() override final;` now parses as
  `FuncDecl`, not `VarDecl(override, final)`.
- `small_chunks_using.expected` — `using enum Color;` now parses as
  `UsingDirective(enum, Color)`, not `(using) (EnumDecl Color)`.
- `template_id_qualified_head.expected` — `const volatile B*` now
  parses as `PointerType(QualifiedType(const, QualifiedType(volatile,
  B)))` ("pointer to const-volatile-B") rather than the rule-engine's
  `QualifiedType(const, PointerType(QualifiedType(volatile, B)))`
  ("const pointer to volatile-B", a different type).
- `structured_bindings_variants.expected` — three minor shape diffs
  where the skeleton is closer to the actual C++ structure.

## What's unique about this parser

Two things, not one:

1. **Industrial-standard recursive-descent skeleton** for the
   syntactically unambiguous parts of C++ — namespace structure,
   class heads, function declarations, type composition. This is how
   clang / gcc / MSVC / edg parse the unambiguous spine.
2. **Ambiguity-as-data rule engine** for the genuinely ambiguous
   parts — `cast-unary-ambig` (`(T)*x`), `template-id-ambig`
   (`a<b,c>(d)`), cast-vs-call-vs-paren-expr. Priority + fixpoint
   dispatch with deferred decisions — no backtracking, no GLR, no
   Earley.

The research contribution is (2). (1) is conventional infrastructure
but necessary scaffolding. Together they cover C++ parsing without
the explicit-backtracking machinery other industrial parsers carry.

## Why this works — boundary cleanness

Rule bodies have **zero coupling to dispatcher state**. They depend
only on:

- `Node&` parent + starting position `i` (the same signature
  `Rule::apply` uses);
- pure helpers from
  [rule_helpers.h](../../src/parser/rule_helpers.h) (`peek`, `is_kw`,
  `is_punct`, `is_type_kind`, `is_expr_kind`, `index_alive_offset`,
  `fresh`, `take_param_list_from`, `absorb_exception_spec`,
  `at_member_decl_start`, …);
- the mutation contract — on success consumed children are moved out
  of `p.children[…]`; on failure parent is untouched.

No rule reads `scan_pos`, `dirty_windows`, `restart_to`, or any other
dispatcher artefact. The dispatcher's job is purely **WHERE** to call
rules; the rule body decides **WHAT** to do at a (parent, position).
That's why the same `*_logic::try_match` functions back both the
skeleton's direct calls and the dispatcher's `Rule::apply`
indirection — one implementation, two callers.

## Key lessons (load-bearing)

Learnt the expensive way during the experimentation chain; preserved
here so the next attempt doesn't repeat them.

- **Leaf + type composition is mandatory before decl recognition.**
  An early spike folded decls without first canonicalising leaves
  and types and regressed 43 tests (e.g. `typename T::type
  declval()` needs `qualified-name` + `template-id` to fire first).
  The skeleton's bottom-up + compose-first ordering exists for this
  reason.
- **AST shape consistency between skeleton and rule engine cannot be
  guaranteed.** They converge to semantically equivalent but not
  structurally identical trees (251 hidden divergences across the
  corpus when we last measured). The pass/fail gate is the test
  suite, not byte-diff against `--pure-rules`.
- **Per-position skeleton cost is the same order as a rule-engine
  `apply_call`.** The win is in skipping positions, not in
  processing them faster. Coverage of decl shapes by the skeleton
  matters more than micro-optimising the walker.
- **Composer rules cannot be lifted out of the dispatcher without
  reproducing its priority semantics.** `compose_types_at_scope`'s
  priority-first restart is the minimal faithful reproduction;
  cheaper iteration orders break CV-ordering and nested templates.
- **Block-scope decl dispatch breaks ambiguity resolution.** Inside
  function bodies, `T x(y)` (var-decl vs func-decl) needs the
  dispatcher's priority semantics; skeleton's first-match dispatch
  picks the wrong one and broke `Box<int> bb(b);`. Block-scope
  decls stay in main fixpoint.
- **Multiple `TreeRewriter` instances need a per-instance epoch.**
  `Node::parse_clean` is global state; without epoch-stamping a
  clean mark from rewriter A would let rewriter B skip subtrees its
  rules would match. See `Node::parse_clean_epoch`.

## References

- [base.md](base.md) — the rule-rewriting design this hybrid builds
  on top of.
- [parser-gaps.md](../parser-gaps.md) — current correctness gaps.
- [roadmap.md](../roadmap.md) — overall project priorities.
