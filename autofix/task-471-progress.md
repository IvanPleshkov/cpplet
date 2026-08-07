# Task #471 progress log

Branch: refactor/471-pickers. Read this before doing anything.

## Done

- **Stage 1 (characterization) — DONE.** All seven sites read in
  full; every behavioral difference is recorded as a named policy
  [P1]–[P9] in the header comment of `src/ir/callable_select.h`
  (that comment is the canonical characterization — do not
  duplicate it here). Engine API for the ctor side is declared
  there.

## Next

- **Stage 2**: implement `src/ir/callable_select.cpp` and migrate
  ctor sites 2, 3, 5 (+ site 4's arity gates `inner_arity` /
  `ctor_meta` in lower_class_init.cpp). Plan:
  - move `Lowerer::ctor_param_score` (lower_stmt.cpp:1836) and
    `Lowerer::ctor_trailing_defaults` (lower_class_init.cpp:202)
    into the engine verbatim; delete the Lowerer members + decls
    (lower_internal.h:746, :771);
  - `Lowerer::pick_constructor` (both overloads) become one-line
    delegates (kept: ~15 call sites);
  - lower_collect.cpp: `effective` lambda → `ctor_has_runtime_body`,
    `ctor_param_is_rvalue_ref` (anon ns, 3 uses) →
    `param_is_rvalue_ref`;
  - site 4's deduction/partial-ordering plumbing stays in Lowerer
    (documented in the header's "Site 4 note").
- **Stage 3**: method side — find_method (site 1) into the engine;
  site 6's `candidate_arity_ok` + inline scorer extracted as an
  engine function taking (hits, args_ast, arg_types); site 7's
  `arity_ok` (bind_callsites.cpp:877, operates on Declaration*)
  delegates to `arity_window`.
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
  do not unify.
- [P9] required-arity derivation differs (position-independent vs
  trailing-run) — identical only on legal C++ signatures.
- Site 6's fallback when a candidate has no AST uses an UPPER
  bound only (`argc <= params.size()-1`) — not the [required,
  total] window; find_method keeps the candidate unconditionally.

## Verification gates (from the task prompt)

Unit suite must stay 1107/1107; std 773/773 after stages 2 and 4.
Blast-radius std dirs after any ctor/method-picking stage:
memory/ map/ multimap/ vector/ unordered_map/ unordered_set/
expected/ algorithm/ bitset/ ranges/; unit canary:
tests/unit/tree_interp/. ZERO golden changes, no --bless.
