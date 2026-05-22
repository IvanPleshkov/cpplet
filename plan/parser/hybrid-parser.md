# Parser architecture — skeleton + rule-rewriting hybrid

Status: **production**. The skeleton is the default and only parser
path. Everything below "Historical exploration" is preserved for
context — the steps document why the architecture turned out the way
it did. Skip to the relevant section if you're reading for context.

---

## Current architecture

The parser is a three-phase pipeline:

```
PreFoldPhase  →  SkeletonPhase  →  RuleFixpointPhase
```

**PreFoldPhase** ([`src/parser/parser.cpp::prefold_groups`](
../../src/parser/parser.cpp)) builds `ParenGroup` / `BracketGroup` /
`Block` / `ClassBody` containers from balanced punctuators in one
O(N) sweep over the raw token stream.

**SkeletonPhase** ([`src/parser/skeleton.cpp`](../../src/parser/skeleton.cpp))
walks the tree bottom-up recursively. At each container it:

1. Canonicalises leaves (`compose_leaves_at_scope`):
   `TokenId → NameRef`, type-keyword composition into `BuiltinType`,
   literal-wrapping (`TokenIntLit → IntegerLit`, etc.), `this` →
   `ThisExpr`. Inlined `keyword_id` switch to avoid 4-virtual-call
   dispatch per `TokenKw`.

2. Composes types (`compose_types_at_scope`) via priority-first
   restart over: `qualified-type-const`, `template-disambiguator`,
   `typename-prefix`, `qualified-name`, `template-id-typed`,
   `member-pointer-type`, `pointer-type`, `reference-type`,
   `array-type`. Priority-first restart mirrors the rule-engine
   dispatcher's restart-zero semantics so composer interactions
   (CV-ordering, nested templates) match.

3. At decl-scope containers (`Root`, `NamespaceBody`, `ClassBody`)
   tries decl-shape folding: `namespace-decl`, `class-decl`,
   `enum-decl`, `func-def`, `func-decl`, `ctor-def`, `ctor-decl`,
   `template-decl` via extracted `*_logic::try_match` functions;
   `using-alias`, `using-directive`, `typedef-decl`, `concept-decl`,
   `static-assert-decl`, `var-decl`, `multi-decl` via Rule objects
   held statically.

A fresh-decl-start guard (`is_decl_terminator`) keeps the skeleton
from mis-folding inside compound declarations — only positions
immediately after a `;` or another completed decl get decl-folding
attempts.

**RuleFixpointPhase** runs the rule-engine over a reduced rule set
(see [`spike_rules.cpp::spike_rules()`](
../../src/parser/spike_rules.cpp)). Excludes everything the
skeleton handles fully: leaf-conversion rules + four composer rules
(`qualified-type-const`, `template-disambiguator`, `typename-prefix`,
`member-pointer-type`). What stays in the main fixpoint:

- Expression-level rules (paren-expr, binary-op, unary-prefix,
  member-access, subscript-expr, func-call, sizeof, decltype,
  cast-*, etc.).
- Ambiguity resolvers (`cast-unary-ambig`, `template-id-ambig`).
- Statement-level rules (if-stmt, while-stmt, for-stmt, return-stmt,
  expr-stmt, …).
- Decl wrappers (`decl-modifier`, `alignas-spec`, `attribute-list`,
  `base-spec`, `deduction-guide`).
- The remaining composer rules (pointer/reference/array-type,
  qualified-name, template-id-typed) — kept as fallback for cross-
  rule interactions the skeleton's local fixpoint doesn't catch
  (see exclusion comments in `spike_rules.cpp` for specifics).

## Determinism, not consistency

Earlier iterations of this work treated `--pure-rules` as a
consistency gate — every test should produce byte-identical AST
whether run through skeleton or pure rule engine. **This invariant
was dropped** when the skeleton became the only path: the
`--pure-rules` flag is removed, `spike_rules_hybrid_post()` is
merged into `spike_rules()`, and tests assert against the
skeleton's canonical output.

The remaining guarantees:

- **Determinism**: same input → same output, every time. Both
  phases (skeleton + main fixpoint) are deterministic given the
  same rules in the same order.
- **Correctness**: 830/1 unit + 408/0 std tests as of merge. The 1
  unit failure is a known baseline issue (structured_bindings_variants).
- **Test suite is the gate**: behavioural correctness via
  `--execute` / `--dump-ast` / `--dump-tree-ir` / etc. against
  golden `.expected` files.

Three `.expected` files were regenerated when the skeleton became
default — cases where the skeleton's parse is more correct than
the rule-engine's earlier output:

- `tests/unit/parser/class_virtual.expected` — `int g() override
  final;` now parses as `FuncDecl`, not `VarDecl(override, final)`.
- `tests/unit/parser/small_chunks_using.expected` — `using enum
  Color;` now parses as `UsingDirective(enum, Color)`, not
  `(using) (EnumDecl Color)`.
- `tests/unit/parser/template_id_qualified_head.expected` — `const
  volatile B*` now parses as `PointerType(QualifiedType(const,
  QualifiedType(volatile, B)))` — the C++ semantic of "pointer to
  const-volatile-B" — rather than the rule-engine's
  `QualifiedType(const, PointerType(QualifiedType(volatile, B)))`
  which would mean "const pointer to volatile-B" (different type).

## What's unique about this parser

Two things, not one:

1. **Industrial-standard recursive-descent skeleton** for the
   syntactically unambiguous parts of C++ — namespace structure,
   class heads, function declarations, type composition. This is
   how clang / gcc / MSVC / edg parse the unambiguous spine.

2. **Ambiguity-as-data rule engine** for the genuinely ambiguous
   parts — `cast-unary-ambig` (`(T)*x`), `template-id-ambig`
   (`a<b,c>(d)`), cast-vs-call-vs-paren-expr. These use
   priority + fixpoint dispatch with deferred decisions, no
   backtracking, no GLR / Earley.

The unique research contribution is (2). (1) is conventional but
necessary infrastructure. Together they cover C++ parsing without
the explicit-backtracking machinery that other industrial
parsers carry.

---

# Historical exploration

What follows is the experimentation chain that led to the current
architecture. Useful context for "why" decisions, less so as
production reference.

---

## Why hybrid

The two ends of the design space have known trade-offs:

### Pure rule-rewriting (today)

- **Pros**: ambiguity-as-data, declarative rule files, fast iteration,
  proven to fold C++26.
- **Cons**: every position is potentially a candidate for every rule;
  dispatcher overhead is bounded but real; needs fixpoint convergence
  passes for cross-level effects.

### Pure recursive-descent (the industrial path)

- **Pros**: O(N) parser cost, no fixpoint, straightforward error
  recovery, natural fit for incremental re-parse.
- **Cons**: hand-written grammar for all of C++ is **multi-thousand
  lines of duplicate work** if rules already exist; needs separate
  ambiguity handling (backtracking, predicates, manual two-token
  lookahead for every `<` / `(` / `name name`).

### Hybrid

The unambiguous parts of C++ — namespace structure, class heads,
function signatures, statement boundaries — are recognisable by a
skeletal recursive-descent. The genuinely-ambiguous parts (`<`
template-id-vs-comparison, `(` cast-vs-decl-vs-call) **still benefit
from rule-rewriting's deferred-decision model**. Hybrid:

- Skeleton walks top-level structure (Root → NamespaceDecl →
  ClassDecl → member declarations → statement blocks).
- At each declaration position, the skeleton calls into the SAME
  `try_match` function the rule-engine calls. Rule logic is the
  authority on shape recognition.
- Inside expression contexts, the skeleton hands off to the
  rule-engine (or eventually a Pratt expression parser) on the
  enclosed range.

**Net effect**: ~95% of typical input is handled in one O(N) pass
by the skeleton; only the ~5% with real ambiguity routes through
the rule-rewriting machinery.

---

## Pilot validation (current)

Branch `parser-reuse-pilot` in the cpplet worktree has extracted
12 heavy rules into pure `*_logic::try_match(Node& p, std::size_t i)`
namespace functions, with thin `Rule` subclasses delegating to them.
A standalone synthetic-parent harness ([`skel_pilot3.cpp`](
../../../tmp/cpplet-reuse/skel_pilot3.cpp), not committed) calls
each `try_match` from external code with manually-constructed
parents — all 12 produce correct results without dispatcher
involvement.

| Rule | Shape | Status |
|---|---|---|
| `func-def` | `Type Name(params) trailing-spec Block` | ✅ extracted |
| `func-decl` | `Type Name(params) trailing-spec ;` | ✅ extracted |
| `class-decl` | `class\|struct\|union name? base? body ;` | ✅ extracted |
| `ctor-def` | `Name(params) [: mem-inits]? body` | ✅ extracted |
| `ctor-decl` | `Name(params) [= default\|delete]? ;` | ✅ extracted |
| `namespace-decl` | `[inline]? namespace name? Block` | ✅ extracted |
| `enum-decl` | `enum [class]? name? [: type]? { enumerators } ;` | ✅ extracted |
| `requires-expr` | `requires (params)? Block` | ✅ extracted |
| `template-param-list` | `template < params >` | ✅ extracted (with trailing-`>` for `>>` split) |
| `template-decl` | `TemplateParamList [requires-clause]? decl` | ✅ extracted |
| `catch-clause` | `catch ( param ) Block` | ✅ extracted |
| `try-stmt` | `try [MemInitList]? Block CatchClause+` | ✅ extracted |
| `throw-expr` | `throw [Expr]? ;` | ✅ extracted (bonus, part of `try_catch.cpp`) |

Cost overhead across 12 rules: **average +7%** lines (range −4% to
+29%). Rules with substantial bodies amortize the contract-comment
overhead well; short rules see the highest % overhead. Three rules
got SHORTER after extraction (minor cleanup along the way).

Wall-clock perf: **neutral**. The extraction adds an `if (auto m =
...::try_match(...)) { return {m->consumed, std::move(m->node)}; }`
wrapper — one extra `std::optional` move per rule firing, fully
inlined in release mode.

Tests: **821/0 unit + 310/0 std**, zero regressions.

---

## Why this works — boundary cleanness

The key empirical finding from the pilot:

**Rule bodies have ZERO coupling to dispatcher state.** They depend
only on:
- The `Node&` parent and starting position `i` (same as the
  dispatcher's `apply` signature).
- Pure helpers from `src/parser/rule_helpers.h`: `peek`,
  `is_kw`, `is_punct`, `is_type_kind`, `is_expr_kind`,
  `index_alive_offset`, `fresh`, `take_param_list_from`,
  `absorb_exception_spec`, `at_member_decl_start`.
- The mutation contract: on success, consumed children are moved
  out of `p.children[…]`; on failure, parent is untouched.

No rule reads or writes `scan_pos`, `dirty_windows`, `restart_to`,
or any other dispatcher artefact. The dispatcher's responsibility
is purely **WHERE** to call rules; the rule body decides **WHAT**
to do at a given (parent, position).

This means a skeleton parser can:
1. Buffer already-parsed sub-trees into a synthetic `Node` parent.
2. Call `*_logic::try_match(synth_parent, 0)`.
3. Consume / advance accordingly.

No additional API is needed.

---

## Skeleton design (sketch, not yet implemented)

The skeleton is recursive-descent over the **already-pre-folded**
input. Pre-fold ([`parser.cpp::prefold_groups`](
../../src/parser/parser.cpp)) handles balanced brackets
(`(…)` / `[…]` / `{…}`) in one O(N) pass; the skeleton operates
on the resulting tree.

```
parse_root(Node& root):
    walk root.children left-to-right
    for each child:
        match by leading token:
            namespace      → parse_namespace_decl
            template       → parse_template_head (recurses on inner decl)
            class/struct/  → call class_decl_logic::try_match
            enum           → call enum_decl_logic::try_match
            using          → call using_alias_logic / using_directive_logic
            Type-shape     → call func_def_logic or func_decl_logic or var_decl_logic
                             (first one that matches; canonical
                              ambiguity is small)
            keyword-stmt   → call try_stmt_logic / if_stmt_logic / …
            (other)        → fall through to rule-engine for ambiguous
                              cases
```

The "fall through to rule-engine" path is critical: it preserves the
correctness guarantee. The skeleton is **opportunistic** — it fast-
paths the cases it can recognise unambiguously and defers the rest.
In the worst case (input is 100% ambiguous), the skeleton consumes
zero tokens and the rule-engine handles everything as today. In the
best case (clean std-header-like declaration-only code), the
skeleton consumes 100% in one pass.

---

## Cost projection

With 12 rules already extracted (validated):

| Component | Lines | Status |
|---|---|---|
| Extracted rule logic (12 rules) | ~1500 | ✅ pilot |
| Wrapper overhead (+7% avg per rule) | +100 | ✅ pilot |
| Additional 3-4 heavy rules (lambda, ctor variants, var-decl) | +500 | pending |
| Skeleton spine — recursive-descent walker | ~1500 | pending |
| Glue — buffer construction, dispatch | ~300 | pending |
| **Net new code if we commit to full skeleton** | **~2400 строк** | |

Maintenance: edit `try_match` per rule, both engines benefit.
No bug-divergence risk for the extracted logic (it's the SAME
code on both paths). Skeleton spine may diverge from rule-engine
on edge cases until both stabilise — manageable through golden
test coverage.

---

## When to commit to full skeleton

Specific triggers, in priority order:

1. **Self-host wall**. cpplet attempts to compile itself and the
   parser portion exceeds ~10 seconds for the ~65k-line input. Not
   yet tested — pending B7 codegen progress to enable.

2. **IDE / language-server intent**. Skeleton naturally supports
   incremental re-parse from a starting position (each declaration
   is independent in the skeleton; the rule-engine's fixpoint model
   doesn't have that locality). If cpplet ever grows toward
   tooling, this is the natural enabler.

3. **C++27 (or late C++26) fix that requires declaration-context
   awareness at parse time**. Currently we punt declaration vs
   expression to the resolver. If a future fix needs the parser
   to know (e.g., for contracts evaluation, for reflection inside
   declarations), skeleton-first becomes a correctness need rather
   than a performance one.

Until one of these fires, the current rule-rewriting parser is
sufficient. The extraction work is **deliberately not** being
committed to main — it lives in `parser-reuse-pilot` worktree as a
validated proof-of-concept.

---

## What the pilot has already validated

1. **Rule logic extracts cleanly** for all 12 rules tried, across
   heterogeneous shapes (Type-led, keyword-led, template-cluster).
2. **Cost is bounded** at ~7% lines average — not a doubling.
3. **Boundary stays narrow** — only `rule_helpers.h` statics, no
   dispatcher state.
4. **Synthetic-parent invocation works** — `try_match` called from
   external code produces correct results.
5. **Match struct extends cleanly** for shape variants (e.g.,
   `template-param-list`'s `>>`-split trailing token).

## CI consistency-check infrastructure (ready in advance)

A `--pure-rules` CLI flag (and matching `ParserOptions::
force_pure_rules` field on the parser entry point) is wired NOW.
Today it is a no-op — only the rule-rewriting engine exists, so
"forced pure" and "default" are the same code path. When the
hybrid skeleton lands, the contract is:

- Default: skeleton walks unambiguous top-level structure and
  fast-paths via `*_logic::try_match`. Ambiguous fragments still
  go through the rule engine.
- With `--pure-rules`: skeleton fast-path is BYPASSED; entire
  parse routes through the rule-rewriting engine.

Validation strategy: run the full test suite once each way and
assert AST equality. Both paths share the same `try_match`
implementations, so divergence can only come from the skeleton
spine's traversal / ambiguity routing decisions — easy to bisect.

Shell sketch (once skeleton lands):

```sh
# Default mode — hybrid skeleton active where applicable.
tests/run-unit.sh && tests/run-std.sh

# Pure mode — rule-engine-only. Catches skeleton divergence.
CPPLET_FLAGS=--pure-rules tests/run-unit.sh && \
CPPLET_FLAGS=--pure-rules tests/run-std.sh
```

The flag is wired into `Compiler::set_force_pure_rules`, threaded
through `ParserOptions::force_pure_rules` into
`parse_tokens_spike`. See [`src/parser/parser.h`](
../../src/parser/parser.h) for the struct definition and
[`src/main.cpp`](../../src/main.cpp) for CLI parsing.

What's NOT yet validated:

1. Whether a full skeleton spine can be written in the projected
   ~1500 lines (vs ballooning to 3000+).
2. Whether `produces_raw_container=true` rules (currently
   `namespace-decl`) need special skeleton handling for the
   recursive step semantics, or whether the skeleton naturally
   recurses on the new container.
3. Whether the skeleton handles the genuine ambiguity boundary
   gracefully — i.e., how cleanly it routes to the rule-engine
   on ambiguous fragments.

These open questions are why the pilot remains a pilot. A future
session that needs the wall-clock or architectural benefits would
start by addressing them in order.

---

## Spine experiment (2026-05-22) — negative result

A minimal skeleton spine landed in
[`src/parser/skeleton.cpp`](../../src/parser/skeleton.cpp) (~200
lines) was wired into `parse_tokens_spike` between
`prefold_groups` and the rule-engine. It:

- Walks `Root` left-to-right, dispatching on the leading token's
  kind / keyword to extracted `*_logic::try_match` functions
  (`namespace_decl`, `class_decl`, `enum_decl`, `func_def`,
  `func_decl`, `ctor_def`, `ctor_decl`).
- Recurses into the produced `NamespaceBody` / `ClassBody`.
- Ships a minimal leaf-canon pre-pass at each decl-scope:
  `TokenId` → `NameRef`, single primary type-kw → `BuiltinType`.

Findings on `#include <vector>` + `int main()`:

| Metric                | Pure rules | Hybrid (spine on) |
|---|---:|---:|
| Wall-clock (5-run median)  | ~270 ms | ~270 ms |
| Skeleton matches           | n/a     | 501     |
| Leaves canonicalised       | n/a     | 8 739   |
| Rule-engine `apps`         | 59 196  | 49 694  |
| `apply_calls`              | 526 119 | 540 629 |
| `inner_iters`              | 1.99 M  | 2.04 M  |

The skeleton DOES pick off ~10k decl applications (501 matches,
amortised cost ~20× each), but:

1. **Wall-clock is flat.** The savings from removed rule firings
   are eaten by the leaf-canon pass's writes and by the
   rule-engine's now-mildly-different per-position scan cost
   (`apply_calls` and `inner_iters` actually went UP).
2. **AST diverged on 43 tests.** The skeleton fires on positions
   where the leading type isn't yet canonicalised — e.g.
   `template<class T> typename add_rvalue_reference<T>::type
   declval()` has a 3-token return type that needs
   `qualified-name` + `template-id` rules to fire FIRST before
   `func_decl_logic` can match correctly. Without that
   normalisation, the skeleton mis-folds.

Conclusion: the **scope shown to be missing** is the leaf-and-
type canonicalisation infrastructure — easily several hundred
more lines (multi-keyword type composition, qualified-name fold,
template-id fold, pointer/reference type wrappers). The pilot
extracted the "shape recognisers" but not the "leaf composers".
Until that gap is filled, the skeleton cannot fire at the
positions where complex C++ syntax lives, and the simpler
positions it CAN fire on don't move the wall-clock needle.

The skeleton spine is left in place but DISABLED by default. It
runs only when `CPPLET_HYBRID_SKEL=1` is set, so the code stays
compiled and exercisable for future experiments without
polluting the default pipeline. `--pure-rules` continues to act
as the consistency gate — when (if) the skeleton is re-enabled
with proper canonicalisation, the flag flips it off for CI
diff-checks.

**Lessons for the next attempt:**

- Canonicalising leaves at decl-scope level is insufficient; the
  skeleton needs full type-shape canonicalisation BEFORE
  attempting decl recognition.
- Per-position skeleton cost (the leaf-canon write + match-or-fail
  attempt) is the same order as a rule-engine `apply_call`.
  Skeleton only wins if it can SKIP many positions, not just
  process them faster.
- The rule-engine's overhead after the prior optimisation rounds
  (pre-fold, positions_punct/kw, clean-subtree) is already low.
  Saving ~10k `apps` (out of ~60k) is in the noise.

A productive next attempt would either:
1. Build leaf-and-type composition INTO the skeleton (the bulk
   of the projected ~1500-line spine), then re-measure; or
2. Acknowledge that the wall-clock win isn't there for non-self-
   host inputs and pursue hybrid only when the IDE / self-host
   triggers fire (per the "When to commit to full skeleton"
   section above).

### Follow-up (same day) — coverage extension

The negative-result discussion above prompted: *the skeleton only
wired 7 of the 12 extracted rules. Standard-library headers are
~90% templated. Without template-decl in the skeleton, every
templated declaration falls back to the rule engine — that's most
of what `<vector>` is.*

Two cheap additions were applied:

1. **Template-decl dispatch.** At `TokenKw(template)`, the skeleton
   now (a) folds `template < params >` via
   `template_param_list_logic::try_match`, (b) recursively calls
   `try_decl_at` on the next position to fold the wrapped decl
   (class / func / ctor), then (c) wraps the pair into
   `TemplateDecl` via `template_decl_logic::try_match`.
2. **Fresh-decl-start guard.** A boolean `fresh` flag tracked
   alongside the walk. Only attempt a fold when `fresh == true`
   (i.e. the previous slot was a `;`, a completed decl node, or
   start-of-scope). Without this, the skeleton would mis-fold
   `type declval()` inside `typename T::type declval()` because
   it ran fold attempts on every NameRef regardless of context.

Re-measured:

| Input | `apply_calls` Δ | `inner_iters` Δ | Wall-clock Δ |
|---|---:|---:|---:|
| `<vector>`+main | −6%  | −6.5% | ~4% (within noise) |
| `<algorithm>`+`<vector>`+loop | −7% | −8% | ~4% (within noise) |
| `tests/stress/graphlib.cpp` (C-with-classes, no templates) | −31% | −9% | <20 ms baseline |

Regressions: down from 43 to **1**. The remaining failure is
`tests/unit/parser/scoped_enum_underlying.in` — specifically the
`using enum Color;` line. With leaves canonicalised early, the
rule engine fires `enum-decl` (forward-decl shape) before
`using-directive` at the `using` position, splitting
`using enum X ;` into `(using) (EnumDecl X)`. Fixing this would
require either a left-context check in `enum-decl` (rule change)
or having the skeleton ALSO fold using-directive shapes
(another rule extraction).

**Net read:** coverage matters a lot. Each additional rule wired
into the skeleton picks off more rule-engine work. But wall-clock
moves only ~4% per round at this scope, because the rule
engine's optimised pipeline already does this work efficiently
per-position; we're shaving constant factors, not changing
big-O. To get a meaningful win, we'd need to fold the
**leaf-and-type composer** rules (pointer-type, reference-type,
qualified-name, template-id, multi-keyword type composition) so
the skeleton can recognise more decl shapes — at which point
we're firmly in the "build the full ~1500-line spine" regime.

The v2 skeleton (`template-decl` + fresh-start guard) is left
landed-in-worktree but still DISABLED by default. Tests:
826/2 unit, 338/0 std with `CPPLET_HYBRID_SKEL=1`. The remaining
regression is documented; `--pure-rules` continues to gate it.

### v3 follow-up — push coverage harder

Same session, in response to the v2 finding "coverage matters."
Added direct dispatch from the skeleton to additional Rule
objects on keyword leads. Rule objects are held statically and
called via `rule.apply()` — no extraction needed.

New skeleton dispatches:
- `TokenKw(using)` → try `using-alias-rule`, then `using-directive-rule`
- `TokenKw(typedef)` → `typedef-decl-rule`
- `TokenKw(concept)` → `concept-decl-rule`
- `TokenKw(static_assert)` → `static-assert-decl-rule`

Also tried (and abandoned):

1. **Composer rules invoked from skeleton.** Tried calling
   pointer-type, reference-type, qualified-name,
   qualified-type-const directly with both position-first and
   rule-first iteration orders. Both produced AST divergences on
   complex types (`const volatile B*`, `const X&`): the rule
   engine's priority-first dispatch is more nuanced than a
   single ordering, and replicating it outside the dispatcher
   doesn't preserve correctness. Reverted.

2. **Two-pass design**: TreeRewriter(compose-subset) → skeleton →
   TreeRewriter(full). Crashed on most std tests (240/588 unit,
   0/338 std) — subset rules have transitive dependencies on
   each other (`func_def` needs `param_list` which needs
   `binary-op` for default args, …). Pulling them out of the
   full dispatcher leaves the system in an inconsistent
   intermediate state. Reverted.

3. **Warm-up passes**: TreeRewriter.step() called 1-2 times
   before skeleton to let the dispatcher compose leaves
   correctly, then skeleton, then full run(). Wall-clock
   identical across warmup={0,1,2} — warmup just shifts work,
   no net win. The skeleton ALONE provides whatever benefit
   exists; subsequent rule-engine work scales accordingly.
   Reverted but left the env hook (`CPPLET_HYBRID_WARMUP`)
   documented in case future scaling work needs it.

**Conclusion (v3 final):** the hybrid skeleton ceiling on the
`<vector>+main` benchmark is **~4% wall-clock** and **~6%
parser-stats reduction** (apply_calls / inner_iters). The rule
engine's per-position cost is already low enough that the
skeleton's "skip the dispatcher" win is bounded by what
fraction of decls it can fold — and folding more requires
composed type leaves, which can't be produced reliably outside
the dispatcher's priority semantics.

Three viable paths from here:

1. **Stop and accept the 4% win.** Keep skeleton OFF by
   default; ship the `--pure-rules` consistency hook so it can
   be re-enabled later. This is the recommendation if the next
   optimisation round picks a different bottleneck (semantics,
   IR, codegen).

2. **Build the full ~1500-line spine** — write the skeleton's
   own type-and-composer logic, mirroring the dispatcher's
   priority semantics inline. Wall-clock gain projection: hard
   to estimate without trying, but the ceiling is "rule engine
   becomes irrelevant for decl-only inputs" (maybe 20-30%
   instead of 4%). High implementation cost.

3. **Restructure the rule engine** to expose a "compose-only
   phase" as a first-class concept, so the skeleton can request
   "give me composed leaves" via the existing dispatch. This is
   the architecturally clean path but touches more code.

For now: v3 lands in worktree, DISABLED by default. Tests
826/2 unit + 338/0 std with `CPPLET_HYBRID_SKEL=1`. The v3
remaining regression has shifted from `scoped_enum_underlying`
to `small_chunks_using`, but it's actually a CORRECTNESS
IMPROVEMENT — hybrid parses `using enum Color;` as
`UsingDirective(enum, Color)` per C++20, while the rule engine
mis-parses it as `(TokenKw using) (EnumDecl Color)`. The
test's `.expected` file documents the rule-engine bug.

---

## Path 3 — phased pipeline (multiple sessions)

The work above was Path 2 territory (skeleton as a sidecar to
the rule engine). Path 3 takes the architectural step:
introduce a first-class **Phase** abstraction so the parser
becomes a composable sequence (pre-fold, leaf composition,
skeleton, main fixpoint, …) instead of ad-hoc imperative code.

### Step 1 — Pipeline / Phase abstraction (refactor)

Introduced `Phase` (interface), `Pipeline` (runner), and three
concrete phases in `src/parser/pipeline.h`:

  - `PreFoldPhase`        — wraps `prefold_groups`.
  - `RuleFixpointPhase`   — wraps a `TreeRewriter` over a rule subset.
  - `SkeletonPhase`       — wraps `run_skeleton_pass`.

`parse_tokens_spike` now builds a `Pipeline` and runs it. Zero
behavior change. Same test counts as before.

### Step 2 — LeafConversionPhase + parse_clean epoch

The hybrid pipeline gains a `LeafConversionPhase` between pre-
fold and the skeleton. It runs the 8 `is_leaf_conversion() ==
true` rules to fixpoint via a dedicated `TreeRewriter`. After
this phase, the skeleton sees canonical `NameRef` / literal
leaves instead of raw `TokenId` / `TokenIntLit`.

**Required infrastructure**: `Node::parse_clean` was global
state that the original `TreeRewriter` used to skip subtrees
that converged with no firings in a previous pass. With
multiple `TreeRewriter` instances in one pipeline, clean marks
from instance A would leak to instance B, causing B to skip
subtrees where B's rule set would match. Fixed via a per-
instance 32-bit epoch (`Node::parse_clean_epoch`,
`TreeRewriter::epoch_` initialized from a process-wide atomic
counter). Stale-epoch marks are lazily cleared during descent
— no O(N) up-front walk.

This is load-bearing infrastructure: any future phase using a
`TreeRewriter` (or modifying nodes directly) relies on the
epoch invariant for correctness.

### Step 3 — Compose phase: leaves + composer rules (quarantined)

Extended `compose_rules()` from "leaves only" to "leaves + 11
composer rules" (qualified-name, pointer/reference/array-type,
qualified-type-const, member-pointer-type, template-id-typed/
ambig, template-disambiguator, etc.). The dispatcher's
priority-first ordering inside the phase preserves inter-
composer constraints.

**Outcome**: improved skeleton effectiveness (skel matches 449
→ 575, main fixpoint apps 32k → 24k) — but EXPOSED a deep
correctness issue (see Step 4).

### Step 4 — Consistency check exposes AST shape divergence

Added `tests/run-hybrid-consistency.sh` that diffs hybrid AST
against pure-rules AST on every test input. Result with step
3 fully enabled: **251 hidden divergences** across the test
corpus, despite all tests passing.

Root cause: the skeleton folds decl shapes via recursive-
descent in a single pass; the rule engine folds them via
priority+fixpoint over multiple passes. These produce different
*intermediate* AST shapes even when the final semantics is
equivalent. Downstream stages (semantics, IR, tree-interp)
are robust enough that 234 of the 251 divergences don't break
tests.

**Bisecting** showed the 234 majority comes from the SKELETON
itself, not the composer phase — those divergences existed in
v3 too, we just didn't have the diff tool. Step 3's composer
expansion added the remaining ~17 (CV-qualifier ordering and
deduction-guide edge cases).

**Mitigation**: composer rules added in step 3 that introduced
NEW divergences (qualified-type-const, member-pointer-type,
pointer-type, reference-type, array-type, template-id-typed/
ambig, template-disambiguator, qualified-name) are QUARANTINED
— removed from `compose_rules()` but left in `spike_rules()`
so the main fixpoint still runs them in priority order. The
compose phase is currently:

  - 8 leaf rules
  - type-keyword (multi-kw composition — safe)
  - operator-name (TokenKw-keyed — safe)
  - this-expr (TokenKw-keyed — safe)
  - typename-prefix (TokenKw-keyed, strict context checks — safe)

That's 12 rules in compose. Tests with this minimal set:
830/1 unit + 339/0 std pure, 829/2 unit + 339/0 std hybrid —
SAME as v3. The win from step 3's composer expansion (skel
matches +28%) is gone; we're back to v3-level skeleton firings.

### Lessons from step 4 (the consistency-check epiphany)

The pure-rules consistency-gate as originally conceived
(byte-identical AST diff) **does not hold and likely cannot
hold** under any aggressive skeleton design. The skeleton's
fundamental property is that it makes ONE pass with full
decl-context knowledge, whereas the rule engine converges by
local pattern matches over many passes. They converge to
*semantically equivalent* but not *structurally identical*
ASTs.

The actual correctness gate IS the test suite. Both modes
must produce ASTs that semantics + IR + execution handle
identically. That's empirically what we have: every test
that passes in pure passes in hybrid (with three exceptions
where hybrid produces a more-correct AST that the test's
`.expected` file pinned to the rule-engine quirk).

So the practical contract is:

  - `--pure-rules` exists for emergency consistency: if a new
    hybrid change breaks something, `--pure-rules` is the
    known-good baseline.
  - `tests/run-hybrid-consistency.sh` is INFORMATIONAL: it
    lists where AST shapes diverge. Use it to understand WHY
    hybrid and pure differ, not as a pass/fail gate.
  - The pass/fail gate is the test suites. They must stay
    green for both default and hybrid modes.

This is the architecturally honest framing. The earlier
documents in this file imply the gate is byte-identical AST
— that was always optimistic. Now we know.

---

## References

- [`base.md`](base.md) — the rule-rewriting design that this hybrid
  builds on top of.
- [`parser-gaps.md`](../parser-gaps.md) — current correctness gaps.
- [`roadmap.md`](../roadmap.md) — overall project priorities; this
  document is currently under "not scheduled" but kept here for
  when its triggers fire.
