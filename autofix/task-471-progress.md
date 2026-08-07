# Task #471 progress log

Branch: refactor/471-pickers. Read this before doing anything.

## Status: ALL FOUR STAGES DONE (2026-08-07, session 3)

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
- **Stage 3 — DONE.**
  - Site 7 (commit b4e514d): bind_callsites' free-call `arity_ok`
    reads `arity_window` with its [P1] KEEP fallback + a
    FuncDef/FuncDecl guard.
  - Site 6 (commit 3147ca1): lower_call.cpp's ambiguity-recovery
    block is `callable_select::repick_method_by_score` ([P1]
    PARAM_COUNT_UPPER_BOUND, [P10] flag-blind rref peek).
  - Site 1 (commit db499cd, this session): `Lowerer::find_method`
    body moved verbatim to `callable_select::find_method`; the
    Lowerer method is a delegate, so its ~30 call sites are
    untouched. Only rewritten part: the `arity_matches` lambda now
    reads `arity_window` behind the same FuncDef/FuncDecl kind
    guard as sites 6/7 ([P1] KEEP; `call_arg_count < 0` still
    disables the filter). [P2]–[P5] labeled in place. Verified:
    unit 1107/1107; blast dirs + optional/string/string_view
    313/313.
- **Stage 4 (docs + final gate) — DONE** (this session).
  - docs/maps/lowerer.md: file-split line, the find_method
    landmine, the "reimplemented in ≥6 places" landmine (now
    describes callable_select + what stays separate by design:
    bind_callsites' target-resolution heuristics and the
    semantics-phase lvalue classifiers), both picker hotspot
    entries — all with re-verified file:line anchors.
  - callable_select.h [P8]: fixed a dangling "see the CLAUDE.md
    landmine" reference — CLAUDE.md has NO find_method/picker
    landmine anymore (the issue's claim about it is stale; nothing
    to update there).
  - Historical docs (docs/audit-*.md, docs/bugs.md,
    docs/std/vector.md) still name the pickers' old homes —
    deliberately untouched: they are dated records, and the names
    they cite still resolve (delegates kept).
  - Source sweep clean: remaining `pick_constructor`/`find_method`
    references in src/ir are to the live delegates (intended);
    ir.h comments name engine functions that still exist under
    those names.
  - FINAL GATE: unit 1107/1107, FULL std 773/773, zero golden
    changes, working tree committed clean.

## Nothing next — task complete

Left as-is on purpose (do NOT "finish" these):
- `Lowerer::find_method` / `Lowerer::pick_constructor` remain as
  delegates rather than being deleted — ~30/~15 call sites keep
  their signatures; the issue's "delete the dead copies" is
  satisfied because the *implementations* (the seven copies) are
  gone, not the entry points.
- Site 4's deduction/partial-ordering plumbing stays in Lowerer
  (template instantiation, not candidate selection — see the site
  4 note in callable_select.h).
- bind_callsites' exact-RHS filter / primary-shape matcher /
  mangled-suffix scorer were never in the issue's seven-site
  inventory (they resolve which function a NAME means, not which
  overload wins) — out of scope.

## Behavioral differences discovered (gold — do not rediscover)

All in `callable_select.h` [P1]–[P10]. Highlights:
- [P1] three missing-AST arity fallbacks (KEEP /
  params-upper-bound / exact). Sites 1+6+7 got explicit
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
- [P10] site 6's rref peek is AST-only — `is_rvalue_ref_param` is
  deliberately NOT consulted there; delegating to
  `param_is_rvalue_ref` changes ambiguity outcomes for synthesized
  copy/move assignment pairs. Session-1's "four inline copies"
  note was off by one — only the three ctor-side copies were
  unified.
- The old comment on `pick_constructor(types)` claimed an
  empty-args fallback to the arity variant — the CODE never did
  that; stale claim dropped, do not "restore" it.

## Verification gates (from the task prompt) — all met

Unit suite 1107/1107 after every slice; std 773/773 after stages 2
and 4 (both green). Blast-radius std dirs after every ctor/method
stage: memory/ map/ multimap/ vector/ unordered_map/
unordered_set/ expected/ algorithm/ bitset/ ranges/ (+ optional/
string/ string_view for site 1); unit canary:
tests/unit/tree_interp/. ZERO golden changes, no --bless — held.
