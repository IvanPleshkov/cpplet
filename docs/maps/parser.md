# Parser (rule-rewriting fixpoint) — module map (2026-07-06)

Note: the post-parse rescue pass lives OUTSIDE src/parser — `semantics::parser_rescue` (src/semantics/parser_rescue.cpp), called right after `parse_tokens_spike` in every compiler.cpp pipeline copy.

## Entry points & flow
`parse_tokens_spike()` (parser.cpp:480) wraps tokens as a flat `Root`, then runs a 3-phase `Pipeline` (pipeline.h):
1. **PreFoldPhase** → `prefold_groups`/`close_frame` (parser.cpp:332, :128): one O(N) sweep builds `ParenGroup`/`BracketGroup`/`Block`/`ClassBody` nesting from raw punctuation, and detects class/namespace-head + function-declarator "silhouettes" to pre-tag ambiguous `(` groups (`is_pack`-as-decl-context marker) before any rule runs.
2. **SkeletonPhase** → `run_skeleton_pass` (skeleton.cpp:329): bottom-up `walk_recursive` (skeleton.cpp:271) canonicalises leaves (`compose_leaves_at_scope`), composes types in fixed priority order (`compose_types_at_scope`, skeleton_compose.cpp:175), then folds unambiguous decls at Root/NamespaceBody/ClassBody (`walk_decl_scope_impl`, skeleton.cpp:228). Dispatches via `try_apply_at` (skeleton.cpp:105), a lightweight duplicate of the driver's commit path (mutate/tombstone/trailing-splice), kept in lock-step by hand.
3. **RuleFixpointPhase** ("main-fixpoint") → `TreeRewriter::run` (driver.cpp:943) over `spike_rules()` (spike_rules.cpp:449): `all_rules()` (spike_rules.cpp:33) minus skeleton-covered rules, filtered **by rule-name string comparison** (spike_rules.cpp:453-470). `TreeRewriter::step` (driver.cpp:785) is post-order: recurse into children (skipping subtrees marked `parse_clean` this epoch), a leaf-conversion linear sweep, then a level-local priority-first fixpoint (`scan_rule_in_block`, driver.cpp:250) with one bounded compact-and-retry if tombstones remain (driver.cpp:901-920).

## Key data structures
- `Node` (ast.h:718) — single struct for every AST kind, ~25 payload fields shared/overloaded across kinds (see landmines).
- `ChildList` (ast.h:288, ~400 lines) — `vector<NodePtr>` plus parallel `kinds_`/`subs_` byte arrays, a live 128-bit kind bitmask (`kind_mask_lo/hi`), tombstone tracking (null slot + `kinds_[i]==0xFF`, `compact()` at ast.h:475), and a lazily-built `positions_of(kind)`/`positions_of_punct(id)`/`positions_of_kw(id)` sub-index (ast.h:648+).
- `Rule` (rule.h:43) — `apply(parent,i) -> RuleResult{consumed, replacement, trailing, trailing_extra}`; the `accepts_*_kind`/`accepts_*_punct_id`/`accepts_first_keyword_id`/`accepts_parent_kind`/`lookforward()`/`is_leaf_conversion()`/`produces_raw_container()` virtuals are pre-materialized into `RuleDispatch`/`PositionDispatch` bitmaps (driver.h:24, :36) once at `TreeRewriter` construction (driver.cpp:58) — never called directly in the hot loop.
- Rule registry = `all_rules()` (spike_rules.cpp:33-410), one `vector<RulePtr>`; **array position is priority**.

## Invariants & landmines
- **Parser emits zero diagnostics** — no error path exists in src/parser (only dev-trace comments mention "diagnostic"). A syntax error exits 0 with a partially-folded tree; the only tell is unfolded token-kind nodes (`TokenId`/`TokenPunct`/`TokenKw`/raw `Block`/`ParenGroup`) surviving deep in `--dump-ast` where a higher-level kind was expected.
- **Rule priority = array position** in `all_rules()` (spike_rules.cpp:33); `spike_rules()` filters that list **by rule-name string comparison** (spike_rules.cpp:453-470) — renaming a rule's `name()` silently drops it from the exclusion list, re-enrolling it in the main fixpoint. `compose_types_at_scope`'s composer array (skeleton_compose.cpp:183-212) is a **separately hand-maintained** mirror of that same priority intent.
- `CPPLET_DISABLE_SUBIDX=1` disables sub-anchor position-index selection (driver.cpp:118-122; checked once at `TreeRewriter` construction, never in the hot loop) — perf A/B only, no semantic effect.
- `TreeRewriter::run`'s outer fixpoint has `kSafetyCap=100` (driver.cpp:948); hitting it returns silently with a partially-reduced tree and **no diagnostic** (driver.cpp:951-956) — comment says "treat as a defect" but nothing surfaces it to the user.
- Assignment folds **left-associatively**: `a = b = c` parses as `(a=b)=c` (`op_precedence`, rule_helpers.h:605-650; comment at :633-636 admits "technically wrong"); ternary defers only when `my_prec<=10` (binary_op.cpp:199-212), so some `a || b ? c : d` shapes can misgroup.
- `peek(p, i, -1)->kind` null-derefs when every sibling back to index 0 is a tombstone (func_call.cpp:90, subscript_expr.cpp:29) — the 3-arg `peek` legitimately returns nullptr in that case (rule_helpers.h:283).
- `is_pack` is reused per-kind: variadic marker (TemplateTypeParam/ParamDecl), by-ref capture (lambda_expr.cpp:261,366,378), array-form `delete[]` (new_delete.cpp:347), placement-`new` marker (new_delete.cpp:92, paired with `int_value==4`), and decl-context hint on a prefolded `ParenGroup` (parser.cpp:150-328). Check the consuming kind before reading/reusing the flag.

## Debug recipe
- `--dump-ast`: each line is `(Kind payload child...)`. Look for `TokenId`/`TokenPunct`/`TokenKw`/`TokenIntLit`/… surviving below the top few levels, or a bare `ParenGroup`/`Block`/`BracketGroup` where a `FuncDecl`/`CallExpr`/`VarDecl` was expected — that position is where folding silently gave up.
- `CPPLET_PARSER_STATS=1` prints `[parser-stats] passes=... apps=... apply_calls=... kind_skips=... inner_iters=... outer_passes=...` (parser.cpp:523-526) plus `[skeleton-stats] matches=... positions_walked=... leaves_canon=...` (skeleton.cpp:341-345); value `2` adds a per-rule top-20 breakdown by failed apply_calls / total apply_calls / inner_iters (parser.cpp:528-574) — use to spot a spinning or misfiring rule.
- `CPPLET_SKEL_TRACE=1` traces skeleton walk-enter + successful fires; `=2` adds failed `try_decl_at`/`try_apply_at` attempts (very noisy) — see trace_* helpers, skeleton.cpp:34-96.
- Bisect by running dump flags in pipeline order: the first dump showing an unfolded/misshapen node names the phase (prefold vs skeleton vs main-fixpoint); the stats breakdown then names the rule.

## Hotspots
- driver.cpp:250-783 `scan_rule_in_block` — the entire dispatch hot path (block-mask short-circuits, dirty-window propagation, restart-skip, sub-anchor position jump) in one ~530-line function; an NDEBUG-gated `assert` (driver.cpp:565-591) is the only check that a firing's `apply()` agrees with the rule's own declared `accepts_*` dispatch.
- parser.cpp:128-330 `close_frame` — ~200-line silhouette detector deciding class-head/decl-context for prefolded groups from raw tokens only; an undocumented contract downstream rules rely on via `is_pack`.
- skeleton_compose.cpp:175-234 `compose_types_at_scope` — hardcoded composer-priority array + restart-from-zero loop that must be kept in sync with spike_rules.cpp's ordering by hand.
- rules/func_pointer.cpp (656 lines, 8 rule classes) — FuncPointerDecl/FuncPointerType/MemberFuncPointerType/MemberFuncPointerDecl/ArrayPointerDecl rules reimplement near-identical declarator-walk logic per rule.
- rules/template_id_typed.cpp (531 lines) — `<` template-arg-vs-comparison disambiguation walks back for an "unmatched `<`" context; the same heuristic is reimplemented with diverging edge cases in binary_op.cpp, func_call.cpp, and pointer_type.cpp.
- rules/template_decl.cpp:31-142 `try_match` — template-head param walk uses raw index arithmetic (`peek(p, i)`, `j+1`) instead of alive-offset peek between `template <` and its matching `>`; a tombstone from an earlier-priority firing inside that span breaks the walk.
