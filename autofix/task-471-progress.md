# Task #471 progress log

Branch: refactor/471-pickers. Read this before doing anything.

## Done

- **Stage 1 (characterization) — DONE.** All seven sites read in
  full; every behavioral difference is recorded as a named policy
  [P1]–[P9] in the header comment of `src/ir/callable_select.h`
  (that comment is the canonical characterization — do not
  duplicate it here). Engine API for the ctor side is declared
  there.
- **Stage 2 (ctor side) — DONE.** `src/ir/callable_select.cpp`
  implements `arity_window`, `ctor_trailing_defaults`,
  `param_is_rvalue_ref`, `pick_constructor_by_arity`,
  `ctor_param_score`, `pick_constructor_by_types`,
  `ctor_has_runtime_body` — all moved verbatim from their old
  homes (the only intentional delta: the three ctor-side inline
  rvalue-ref peeks now call `param_is_rvalue_ref`; identical
  logic). Migrated:
  - site 2+3: both `Lowerer::pick_constructor` overloads are now
    one-line delegates in lower_class_init.cpp; `ctor_param_score`
    (was lower_stmt.cpp) and `ctor_trailing_defaults` deleted from
    Lowerer (decls removed from lower_internal.h);
  - site 4: `inner_arity` / `ctor_meta` gates in
    try_instantiate_ctor_template now read `arity_window`
    (deduction/partial-ordering plumbing stays in Lowerer, as
    planned);
  - site 5: `effective` lambda → `ctor_has_runtime_body`;
    `ctor_param_is_rvalue_ref` deleted, 3 uses →
    `param_is_rvalue_ref`.
  Verified: unit 1107/1107, blast-radius std dirs 268/268, full
  std 773/773. Zero golden changes (no test files touched).

## Next

- **Stage 3**: method side — find_method (site 1) into the engine;
  site 6's `candidate_arity_ok` + inline scorer extracted as an
  engine function taking (hits, args_ast, arg_types); site 7's
  `arity_ok` (bind_callsites.cpp:877, operates on Declaration*)
  delegates to `arity_window`.
  Notes for the implementer:
  - `arity_window` already exists and handles FuncDef/FuncDecl
    (ParamList at children[2]) exactly like find_method's
    `arity_matches` and site 6's `candidate_arity_ok` derive it —
    but their [P1] fallbacks DIFFER (KEEP vs
    PARAM_COUNT_UPPER_BOUND); keep the fallback at each site or
    pass it as the policy flag.
  - site 6's fourth copy of the rvalue-ref peek is at
    lower_call.cpp:~2152 (inside the re-pick scorer) → replace
    with `param_is_rvalue_ref` when migrating site 6.
- **Stage 4**: delete dead copies, update docs/maps/lowerer.md
  (note: issue says "ir-lowering.md" — the real file is
  lowerer.md) and the CLAUDE.md find_method landmine line; full
  suites.

## Behavioral differences discovered (gold — do not rediscover)

All in `callable_select.h` [P1]–[P9]. Highlights the next session
must not regress:
- [P1] three different missing-AST arity fallbacks (keep /
  params-upper-bound / exact).
- [P6] deleted/body-less filtering is a site-5-only POST-pick
  filter; pushing it into shared pickers would change dispatch at
  ~15 call sites.
- [P8] the two IR-layer lvalue-arg classifiers genuinely differ
  (QualifiedName / `*p` / ParenExpr recursion vs a 4-kind list) —
  do not unify. `ctor_arg_ast_is_lvalue` stays file-local in
  lower_class_init.cpp on purpose.
- [P9] required-arity derivation differs (position-independent vs
  trailing-run) — identical only on legal C++ signatures.
- Site 6's fallback when a candidate has no AST uses an UPPER
  bound only (`argc <= params.size()-1`) — not the [required,
  total] window; find_method keeps the candidate unconditionally.
- The old comment on `pick_constructor(types)` claimed it "falls
  back to the arity-only variant when arg_types is empty" — the
  CODE never did that (empty args just score 0 with the exact-
  arity +1 bonus). The stale claim was dropped during the move;
  do not "restore" the fallback.

## Verification gates (from the task prompt)

Unit suite must stay 1107/1107; std 773/773 after stages 2 and 4.
Blast-radius std dirs after any ctor/method-picking stage:
memory/ map/ multimap/ vector/ unordered_map/ unordered_set/
expected/ algorithm/ bitset/ ranges/; unit canary:
tests/unit/tree_interp/. ZERO golden changes, no --bless.
