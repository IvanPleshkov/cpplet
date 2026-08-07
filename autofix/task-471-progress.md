# Task #471 progress log

Branch: refactor/471-pickers. Read this before doing anything.

## Done

- **Stage 1 (characterization) — DONE.** All seven sites read in
  full; every behavioral difference is a named policy [P1]–[P10]
  in the header comment of `src/ir/callable_select.h` (canonical —
  do not duplicate here).
- **Stage 2 (ctor side) — DONE** (commit 022fba5).
  `callable_select.cpp` implements `arity_window`,
  `ctor_trailing_defaults`, `param_is_rvalue_ref`,
  `pick_constructor_by_arity`, `ctor_param_score`,
  `pick_constructor_by_types`, `ctor_has_runtime_body`. Sites
  2/3/4/5 migrated; both `Lowerer::pick_constructor` overloads are
  one-line delegates. Verified: unit 1107/1107, blast dirs
  268/268, FULL std 773/773.
- **Stage 3, site 7 — DONE** (commit b4e514d). bind_callsites'
  free-call `arity_ok` reads `arity_window` with its [P1] KEEP
  fallback + a FuncDef/FuncDecl guard (keeps the engine's ctor arm
  unreachable = pre-#471 behavior). Unit + blast dirs green.
- **Stage 3, site 6 — DONE** (commit 3147ca1). The
  ambiguity-recovery block in lower_call.cpp is now
  `callable_select::repick_method_by_score(hits, args_ast,
  arg_types)`; arity gate via `arity_window` ([P1]
  PARAM_COUNT_UPPER_BOUND + kind guard). Unit + blast dirs +
  string*/optional green.

## Next

- **Stage 3, site 1 (find_method) — the ONLY picker left.**
  `Lowerer::find_method` (lower_operators.cpp:1388, decl
  lower_internal.h:1038) → engine. It is pure (reads only
  cls/name/receiver flags — verify no Lowerer state before
  moving). Carries policies [P2] SoftArityFilter, [P3]
  ConstReceiverFallback, [P4] RefQualifierFilter (CB-162), [P5]
  OwnShadowsInherited; its `arity_matches` lambda ≡
  `arity_window` + [P1] KEEP (call_arg_count<0 disables the
  filter). Keep `Lowerer::find_method` as a delegate (~10 call
  sites in lower_operators.cpp, lower_call.cpp,
  bind_callsites.cpp).
- **Stage 4**: update docs/maps/lowerer.md (issue says
  "ir-lowering.md" — real file is lowerer.md) + the CLAUDE.md
  find_method landmine line; sweep for stale comments naming the
  old homes; FULL std suite (773/773) as the final gate.

## Behavioral differences discovered (gold — do not rediscover)

All in `callable_select.h` [P1]–[P10]. Highlights:
- [P1] three missing-AST arity fallbacks (KEEP /
  params-upper-bound / exact). Sites 6+7 got explicit
  FuncDef/FuncDecl guards during migration so `arity_window`'s
  CtorDef arm cannot widen their old FuncDef-only readers.
- [P6] deleted/body-less filtering is a site-5-only POST-pick
  filter; must not be pushed into shared pickers.
- [P8] the two IR-layer lvalue-arg classifiers genuinely differ —
  do not unify. `ctor_arg_ast_is_lvalue` stays file-local in
  lower_class_init.cpp; site 6's 4-kind list moved into
  `repick_method_by_score` unchanged.
- [P9] required-arity derivation differs (position-independent vs
  trailing-run).
- [P10] (found this session) site 6's rref peek is AST-only —
  `is_rvalue_ref_param` is deliberately NOT consulted there;
  delegating to `param_is_rvalue_ref` changes ambiguity outcomes
  for synthesized copy/move assignment pairs. Session-1's "four
  inline copies" note was off by one — only the three ctor-side
  copies were unified.
- The old comment on `pick_constructor(types)` claimed an
  empty-args fallback to the arity variant — the CODE never did
  that; stale claim dropped, do not "restore" it.

## Verification gates (from the task prompt)

Unit suite must stay 1107/1107; std 773/773 after stages 2 (done,
green) and 4. Blast-radius std dirs after any ctor/method-picking
stage: memory/ map/ multimap/ vector/ unordered_map/
unordered_set/ expected/ algorithm/ bitset/ ranges/; unit canary:
tests/unit/tree_interp/. ZERO golden changes, no --bless.
