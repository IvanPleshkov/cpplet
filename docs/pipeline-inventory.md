# compiler.cpp pipeline inventory (pre-refactor evidence)

Captured 2026-07-07 from `src/compiler.cpp` at commit 6ba76ea, before the
`run_pipeline` unification (issues #289/#445/#446). This is the side-by-side
of the six mode methods that each embedded a full copy of the ~40-pass
pipeline. `execute()` is the canonical order; every other column is diffed
against it.

Legend: ✓ = pass present at the canonical position · ✗ = absent ·
`(early)` = present but at a non-canonical (earlier) position.

## Segments

The pipeline factors into ordered segments. Each mode selects a subset.

| Segment | Passes (in canonical `execute()` order) |
|---|---|
| **LEX** | read source · Preprocessor · LiteralEscapeResolver · StringLiteralConcatenator · TokenLexer |
| **PRE** | parse_tokens_spike · parser_rescue · validate_requires_placement · unconstrain_declared_placeholders · replace_predefined_function_names · lower_lambdas · derive_comparison_ops · abbreviate_function_templates · fold_noexcept_operator · desugar_range_for_loops · desugar_static_assert_messages · expand_template_for · synth_coroutine_frames · build_scopes · bind_capture_types · **expand_structured_binding_packs** · desugar_tuple_like_bindings · **carry_out_of_line_default_args** · validate_designated_inits · validate_void_usage · validate_undeclared_names · validate_narrowing · validate_member_access · validate_const_correctness · validate_ambiguous_calls · validate_redefinitions · validate_out_of_line_defs · validate_subscript_arity · validate_fallthrough · validate_aggregate_init · validate_class_completeness · validate_unparsed (only if no error was said before) |
| **PRELUDE** | resolve_ambiguous · validate_resolved_call_arity · mark_dependent_names · name_anonymous_unions · settle_operators_of_enumerations · fold_reflection_operator · fold_splicer · mark_dependent_names · (complete_aggregates → mark_dependent_names) |
| **INST** | convert_objects_to_constants · fold_concept_id_args · reduce_member_alias_args · validate_template_arguments · fold_variable_templates · fold_intrinsics · expand_template_for · expand_template_for_tuple_like · mark_dependent_names · apply_ctad · fold_intrinsics · fold_template_arg_constants · instantiate_all · mark_dependent_names_with_instances · fold_intrinsics · evaluate_if_constexpr |
| **CHAIN** | resolve_auto_types_with_instances · [resolve_overloads / sync_closure_init_resolutions / resolve_auto]× to fixpoint (`--max-overload-hops`, default 32; hitting it = error) |
| **CB200** | (apply_ctad in the tree and in all instances · instantiate_all · mark_dependent_names_with_instances · fold_intrinsics · resolve_overloads · resolve_auto)× to fixpoint (`--max-resolve-rounds`, default 8; hitting it = error) |
| **CORO** | resolve_coroutine_promise_types · lower_coroutines · resolve_auto_types_with_instances |
| **FINAL** | mark_dependent_names · fold_declared_sizes (array bounds, widths and enumerators that call a function: the functions are selected now) · fold_intrinsics · evaluate_if_constexpr (#876 — the INST-segment run cannot see instances the picker materialises during CHAIN/CB200, so a deduced-arg function template's `if constexpr` is folded only here) · validate_array_initializers · validate_member_types · validate_enumerators · validate_placeholders · validate_deduced_const_mutations |
| **LOWER** | lower_to_ir · load_module · second-wave (fold_template_arg_constants_with_backend · enforce_consteval_calls · validate_constants_of_declarations · fold_enum_constants_with_backend · re-instantiate/lower/compile if folded) · validate_scalar_conversions (last of the checks, so that the lowering, which says more, reports first) · evaluate_static_asserts · check_constant_expressions |
| **RUN** | ProgramRunner::run |

### Error gates between segments (#299)

`run_pipeline` stops at a segment boundary once the shared `Diagnostics`
sink holds an error, instead of walking an ill-formed tree through every
remaining pass:

| After | Gate | Reached by |
|---|---|---|
| parse (per TU) | `has_fatal()` — #298 depth / #316 non-convergence | every mode |
| **PRE** | `has_errors()` — its `validate_*` passes | PRELUDE and below |
| **CORO** | `has_errors()` — resolve / instantiate / coroutine lowering | FINAL + LOWER (`--dump-tree-ir`, `--execute`) |

The gates sit *after* the mode's own early-stop, so `--dump-ast` and
`--dump-symbols` still print their snapshot of the broken tree — that is
what those flags are for. Consequence for goldens: a diagnostic raised in
segment N suppresses everything a later segment would have said (a failing
`static_assert` is evaluated in LOWER, so it never reports on a TU the
validators already rejected — see
`tests/unit/tree_interp/front_end_error_gate.in`). Same-segment
diagnostics are unaffected: all twelve validators run before the PRE gate.

## Mode → segment selection

| Mode | LEX | PRE | PRELUDE | INST | CHAIN | CB200 | CORO | FINAL | LOWER | output |
|---|---|---|---|---|---|---|---|---|---|---|
| dump_symbols       | ✓ | ✓ | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ | `st.dump` |
| dump_resolved_ast  | ✓ | ✓ | ✓ | **reduced** | ✓ | ✗ | ✓ | ✗ | ✗ | `print_ast` |
| dump_instantiations| ✓ | ✓ | ✓ | **variant** | ✓ | ✗ | ✓ | ✗ | ✗ | `print_ast`+`print_instances` |
| dump_instance_symbols | ✓ | ✓ | ✓ | **variant** | ✓ | ✗ | ✓ | ✗ | ✗ | `st.dump` |
| dump_tree_ir       | ✓ | **-1** | ✓ | **+2** | **-sync** | ✓ | ✓ | ✓ | ✓ | `dump_module` |
| execute            | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓+RUN | run program |

## Divergences, classified

### Intentional early-stops (preserve; goldens must stay byte-identical)

1. **dump_symbols** stops after PRE and runs an extra
   `resolve_coroutine_promise_types` (the CORO head) *early*, before dumping
   the symbol table. It never runs PRELUDE/INST/CHAIN. — INTENTIONAL
   (symbol-table snapshot after scope build). Encoded as a Symbols-stage
   finalizer.

2. **dump_resolved_ast** runs a *reduced* INST: only the single
   `fold_intrinsics`, omitting the `fold_variable_templates` +
   `rebind_constraint_exprs` (since deleted: `Declaration::constraint_expr()` reads the clause live) before it and the entire
   expand_template_for#2 … instantiate_all … evaluate_if_constexpr block
   after it. It then runs CHAIN + CORO and prints. — INTENTIONAL, documented
   at the in-source comment ("dump-resolved-ast historically left explicit
   TemplateIds raw"). Encoded as `reduced_inst` for the ResolvedAst stage.

3. **dump_instantiations / dump_instance_symbols** run INST but a *variant*:
   after `instantiate_all` they go straight to `evaluate_if_constexpr`,
   omitting the `mark_dependent_names_with_instances` + `fold_intrinsics`
   that execute runs there. They also skip CB200 and FINAL entirely,
   stopping after CORO. — Classified **INTENTIONAL? (verify)**: these are
   dump-only snapshots whose goldens must not move; the post-instantiate
   mark/fold and the residual loop only matter for lowering/execution, not
   for showing the instantiated AST / instance symbols. Encoded by gating
   CB200+FINAL behind `stop >= TreeIr` and gating the post-instantiate
   mark/fold behind `stop >= TreeIr`. Verified: unit goldens stay
   byte-identical (see report).

### Accidental drift in dump_tree_ir (issue #445; fixing changes tree_ir goldens)

4. **dump_tree_ir PRE is missing `expand_structured_binding_packs`** — present
   in execute PRE. KNOWN DRIFT #1. Unification restores it → tree_ir goldens
   may change.

5. **dump_tree_ir CHAIN never calls `sync_closure_init_resolutions`** — it used
   an equivalent 3-iteration `for` loop but dropped the `sync` call that
   execute runs after the first successful `resolve_overloads`. KNOWN DRIFT #2.
   Unification restores it → tree_ir goldens may change.

6. **dump_tree_ir INST has two EXTRA post-instantiate passes** —
   `fold_variable_templates` + `rebind_constraint_exprs` between
   `mark_dependent_names_with_instances` and `fold_intrinsics` (labelled
   `#post-instantiate`). execute does NOT have these. NEW DRIFT found beyond
   the two known ones. Investigated per the gate rule: these passes are
   **load-bearing, not redundant** — dropping them (aligning tree_ir down to
   execute) regressed `coroutine_template_promise` from 1822 lines / 0
   Placeholders to 183 lines / 6 `"member-call on non-class type"`
   Placeholders (CB-197: substituted instance bodies reveal fresh `Var<T>`
   TemplateIds that must be re-folded for the picker to resolve coroutine
   promise member-calls). Classified **DRIFT → unify UP**: the two passes are
   added to the canonical full pipeline so BOTH `--dump-tree-ir` and
   `--execute` run them. This keeps tree_ir byte-identical to its old golden
   and makes `--execute` strictly more resolved (it previously under-resolved
   these calls silently). Verified: unit 997/0 and the vector/thread/algorithm
   std smoke set 181/0 stay green.

### Cap diagnostics (issue #446 — CLOSED)

7. The CHAIN and CB200 caps used to proceed silently into lowering when hit
   without convergence; the only signal was a warning gated behind
   `CPPLET_DBG_CHAIN=1`. Both are now real fixpoints with a runaway backstop
   (`--max-overload-hops=N`, default 32 / `--max-resolve-rounds=N`, default
   24) and reaching a backstop with work still outstanding is a hard
   `Diagnostics` error — `run_pipeline` stops there rather than handing an
   unresolved AST to lowering.

   The CHAIN default moved from 3 to 32 because the old 3 was a budget, not a
   backstop: measured across all 1969 test inputs, exactly one
   (tests/std/ranges/cpo_rbegin_rend) exhausted it with residual progress and
   only ran correctly because the CB200 loop downstream mopped up. It now
   converges inside CHAIN. The CB200 8-round cap is hit by zero inputs and
   keeps its default. `CPPLET_DBG_CHAIN=1` still prints the per-round
   `round=N inst_created=M` trace; only the cap warnings moved out from
   behind it.

   Most rounds do not walk everything (wave d24). With
   `ResolveScope::Unsettled`, `resolve_overloads` passes over each function
   that its last walk left with no open site and that nobody has changed
   since. An answer found while an instance was missing may still become
   another one, so only a walk over `Everything` ends a fixpoint: the first
   round of CHAIN and every CB200 round that may be the last. A new pass
   that changes the body of a function between the rounds changes its
   fingerprint, and the next round walks it again.

## Notes

- LEX is identical across all six (all use `Preprocessor` → resolver →
  concatenator → `TokenLexer`). The five token-dump modes are shorter
  prefixes of LEX; `dump_pp_tokens` alone uses a different phase-1–3 path
  (`tokenize_through_phase_3`) and is not part of LEX.
- `CPPLET_PHASE_TIMING` per-pass timing existed only in dump_tree_ir/execute;
  after unification it wraps every pass in every mode.
- `CPPLET_DBG_CHAIN` round tracing lived in dump_tree_ir's CB200 loop only;
  preserved in the unified CB200.
</content>
</invoke>
