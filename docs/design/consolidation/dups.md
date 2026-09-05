# Family D — "one predicate, N hand-written copies" inventory

Method: started from docs/self-interp-recon.md §4's five anchors (#924
#928 #932 #934 #946) and brief-dups.md's night-found list, read each
closed issue and the #1012/#1023/#1024 review files in run/local/, then
grepped src/semantics + src/ir for repeated function names
(`grep -rhoE` over `is_/looks_/peel_/strip_/spell_/_callable/_trivial/
_aggregate` definitions, `sort | uniq -c`) for more. 143 distinct stems
matched; 12 had a same-name definition in >1 file — every one opened
and diffed. Dropped after reading (not duplicates): `class_is_standard_
layout` (decl + def), `strip_wrappers_and_aliases` (two overloads, one
file), `spell_type`/`spell_impl` (different signatures per file).

## Inventory

| cluster (sites) | role | contract today | deviation |
|---|---|---|---|
| `child_at` — object_class.cpp:16, merge_program.cpp:110, validate_{const_correctness:26, member_access:24, pointer_init:26, out_of_line_defs:25, redefinitions:27, subscript_arity:24}.cpp | bounds-checked `n.children[i]` | `return i < n.children.size() ? n.children[i].get() : nullptr;` | **agrees** — all 8 bodies byte-identical. Largest blast radius, zero live risk; pure hoist. **DONE in #1052 D1** — one definition in `src/semantics/ast_helpers.h`, all 8 files carry `using ast_helpers::child_at;`. |
| `is_auto_builtin` — abbreviated_templates.cpp:12, bind_capture_types.cpp:18, resolve_auto.cpp:15 | is a type node the bare `auto` builtin | `n.kind==BuiltinType && n.keyword_id==KeywordId::Auto` | agrees — byte-identical x3. **DONE in #1052 D1.** |
| `peel_parens` — validate_{ambiguous_calls:156, narrowing:117, void_usage:57}.cpp | strip enclosing `(...)` wrappers | while ParenExpr with 1 child, descend | agrees — byte-identical x3. **DONE in #1052 D1.** |
| `peel_cv` — object_class.cpp:20, validate_subscript_arity.cpp:28, validate_ambiguous_calls.cpp:166 | strip `QualifiedType` (cv) wrapper | while QualifiedType, take child 0 | object_class.cpp/validate_subscript_arity.cpp route through the shared `child_at` (identical); validate_ambiguous_calls.cpp inlines `t->children[0].get()` directly with its own `!t->children.empty()` guard instead of calling `child_at`. Same output today, but it is a THIRD hand-copy of the guard logic `child_at` exists to centralize — proves the family compounds (a helper gets re-invented even where its own sibling function already uses the canonical one two lines away in the same file). **DONE in #1052 D2** — one `peel_cv` in `src/semantics/ast_helpers.h`. |
| `is_synthesised_name` — validate_ambiguous_calls.cpp:20, validate_redefinitions.cpp:35 | is a compiler-synthesized (`__`-prefixed) name | `name.size()>=2 && name[0]=='_' && name[1]=='_'` | agrees — byte-identical x2. **DONE in #1052 D1.** |
| `is_lvalue_arg` — deduce.cpp:27, overload.cpp:770 | thin wrapper | both: `return value_category::is_lvalue_expr_shape(e);` | agrees — byte-identical x2, but both are pure pass-throughs to the SAME shared function already — the duplication is the wrapper itself, not divergent logic. **DONE in #1052 D1** — NOT hoisted: a wrapper over a shared predicate has nothing to hoist, so both were deleted and their four call sites now say `value_category::is_lvalue_expr_shape` outright. |
| ctor-callability — `ctor_has_runtime_body` (callable_select.cpp:635, the canonical `[P6] RequireRuntimeBody`), `ctor_callable` lambda (lower_bodies.cpp:395), `spelled_callable` (lower_collect.cpp:3774) | "will this ctor have a body once the pipeline reaches it" (declared-only vs `= default` vs out-of-line #928 `has_pending_definition`) | canonical: early-return on `is_deleted`, then body / pending / CtorDef-not-deleted | functionally equivalent today (verified by hand: the two copies restructure the same 3-fact truth table, output-identical for all 8 boolean combinations) but textually independent — and lower_collect.cpp:3774-3780 computes `spelled_callable` and THEN calls `callable_select::ctor_has_runtime_body(fd)` on the next line (3780), i.e. the canonical predicate is already in scope right next to its own hand-rolled reimplementation. #1012 review named this pair explicitly. **DONE in #1052 D5** — both copies deleted, all five call sites route to `ctor_has_runtime_body`. |
| `own_conditional_arm` (lower_byval.cpp:407) vs `init_by_value_param` (:257) / `own_aggregate_element` (:441) | "is this by-address-class value untyped, and if so refuse it as a Placeholder instead of an unowned image (#1023)" | `init_by_value_param`:274 and `own_aggregate_element`:464 both call `arg_type_unusable(*arg)` and return a `placeholder(...)` before ever reading `->type` further | **PROVEN DISAGREEMENT**: `own_conditional_arm` never calls `arg_type_unusable` at all — it goes straight from `peel_forwarded_addrof` to `TypePtr vt = val->type; ... if (!vt \|\| ...) return val;` (lines 415-420), silently returning the untyped value instead of a Placeholder. The `#1000` conditional-arm path is missing the `#1023` fix its two by-value-funnel siblings both got. **DONE in #1052 D3+D4**: #1044 gave `own_conditional_arm` the guard, B2 (#1050) merged the three funnels into `own_into`, and D4 named the question — `reject_if_untyped_by_address(lo, val, target, TypePos, what, src)` in `src/ir/require_typed.h` — so `own_into` asks it once and a consumer joining the funnel later inherits it by CALLING one function instead of copying three lines and forgetting one (which is exactly what this row recorded). |
| control-keyword walk-back (#1017) — expr_stmt.cpp:199-208, cast_unary_ambig.cpp:83-92, unary_prefix.cpp:96-102 | skip left over `AttributeList`/`constexpr`, test if the preceding `TokenKw` is a condition-taking keyword, so the expression rules defer to the real statement rule | If/For/Switch/While | **PROVEN DISAGREEMENT** (verified by reading, matches the issue): expr_stmt.cpp and cast_unary_ambig.cpp tested all four (`If, For, Switch, While`); unary_prefix.cpp:100-102 tested only `While, If, Switch` — `for` was missing. **DONE in #1052 D6** — one table `is_condition_keyword` + one walk `condition_keyword_before` in `src/parser/rule_helpers.h`; all three copies deleted, `for` and `consteval` added to the shared set. The inventory UNDERCOUNTED: the same predicate had **seven** copies, not three — `postfix_inc_dec.cpp:35`, `unary_logical_sign.cpp:71`, `rule_helpers.h`'s own `left_is_pending_postfix`:862 and `left_is_pending_prefix_unary`:933 each peeked a FIXED slot against `While/If/Switch` with no walk at all. Those four carried a LIVE bug: `if constexpr (c) ++v;` folded `(c)++` as a postfix increment, stranded the `if` and trapped (#1015's shape, one rule family over). All seven now route through the helper. No shape reaches the `for` leg today (a `for` head is a ParenGroup holding `;`, never the ParenExpr/ParenGroup{NameRef} these guards test), so `for` removes a latent asymmetry; the `constexpr` walk removes a real trap. Four `tests/unit/tree_interp/cond_kw_walkback_*` goldens pin it. |
| alias-duplicate detection — merge_program.cpp:247-256 (Opaque bucket, cross-TU merge) vs scope_builder.cpp:2550-2591 (#1024, within-TU scope build) | "is this alias declaration a duplicate of one already registered" | merge_program: exact **textual** spelling equality of the whole decl (`e.key += spell(top)`), fires when the SAME TU-merge entity list is deduped across TUs | scope_builder's #1024 mechanism instead does within-one-TU **structural** `types_equal` on the alias TARGET only (`find_direct` + `decl_visible_in_tu` + non-template + `types_equal(*prev_target, *target)`), independently reached and independently reasoned about (own review file, run/local/1024-review.md, notes #3: "a same-TYPE different-SPELLING redeclaration … still registers two" — a case merge_program's textual check would also miss, for a different reason). Two independently-maintained notions of "duplicate alias", neither aware of the other's edge cases. |
| `arg_type_unusable` dead disjuncts — lower_byval.cpp:282, 419, 473 | "the value's type isn't the by-address class after all" | `if (!arg_t \|\| arg_t->kind!=Struct \|\| arg_t->class_def!=cls)` (282), same pattern with `vt` at 419/473 | The `!arg_t`/`!vt` half of each condition is now unreachable at 282 and 473: `arg_type_unusable(*arg)` already returned a Placeholder one branch earlier for exactly "no type", so `arg_t`/`vt` (re-derived by peeling the SAME `->type`) cannot be null by the time these lines run. Line 419 (`own_conditional_arm`) is the one place `!vt` is still LIVE — precisely because that function skips the `arg_type_unusable` guard (row above). #1023 review named the `282`/`473` copies as now-dead. **DONE in #1052 D4** — and the count shrank on the way: B2 merged the three funnel bodies into `own_into`, so 282 and 473 died with the merge (the post-B2 `copy_or_move_into_slot` no longer derives `arg_t` at all) and only ONE copy of the disjunct was left, at `own_into`'s `TypePtr vt` (line 321-323 of the B2 tree), inherited from the 419 leg. D4 deleted its `!vt` half. PROOF, at that call site only: `reject_if_untyped_by_address` answered null, and it is reached past the `target` Struct/`class_def` early-out and past `class_passed_by_address`, so null can ONLY mean `type_unusable(*raw)` was false — i.e. `raw->type` peeled of one Reference is non-null, which is the very derivation the two lines above repeat, on an unmodified `raw`. Move the guard ahead of the by-address gate and `!vt` becomes live again; `tests/unit/tree_interp/untyped_arm_trivial_class_not_refused.in` is the tripwire for exactly that. |
| `decl_is_function_local`/`decl_is_class_member` (bind_capture_types.cpp:97,152) vs lookup.cpp's own scope-kind tests (lookup.cpp:335,499,580,726,761,981,1009,1026) | "is this declaration reachable from outside its lexical scope" | bind_capture_types: two named predicates walking `owning_scope->kind` chains | lookup.cpp never factors the equivalent tests into a named predicate at all — 8 separate inline `s->kind == ScopeKind::Class` / `Namespace` / `Global` checks scattered through `walk_chain` and friends, each hand-written for its local control flow. Not a body-vs-body disagreement (no probe attempted — the call shapes differ too much to compare directly) but the WEAKEST form of the family: zero shared vocabulary between the one module that named the concept and the one module that needs it eight times. **DONE in #1052 D8** — one `src/semantics/scope_predicates.h` (`is_class`, `is_template_params`, `is_namespace_like`, `is_function_local`, `class_body_of_template_params`); all 8 lookup.cpp sites and both bind_capture_types predicates now read it. The inventory UNDERCOUNTED the shape, not the count: three of the eight sites (lookup.cpp:333, 575, 979) were not a one-line `kind ==` test at all but the same five-line WALK — "the class body parked under a TemplateParams wrapper" (#543) — copied verbatim three times with three different fallbacks (keep the wrapper / keep it and set `primary_scope` / do nothing). That walk is now `class_body_of_template_params`, and it is the only member of this row with any behaviour to get wrong. No disagreement was found: every copy guarded the pointer before reading `kind`, which is why the shared predicates are total on null. Pinned by `tests/unit/tree_interp/scope_predicates_lookup_pin.in`. |
| `rhs_value_category` (bind_callsites.cpp:180) vs `value_category::is_lvalue_expr_shape` (value_category.h:205) | "what value category does this RHS expression have" | `rhs_value_category` returns a 3-way int (0/1/2) and at bind_callsites.cpp:232 computes its own answer by calling `is_lvalue_expr_shape` for ONE of its arms only, hand-rolling the other cases itself | not a literal duplicate (different return shape, deliberately layered) — flagged here as a **cousin** risk: `is_lvalue_expr_shape` is the shared, actively-maintained predicate (13 call sites across 7 files per grep); `rhs_value_category` is a second, adjacent value-category classifier that reimplements part of the same judgement locally instead of building entirely on the shared one. **DONE in #1052 D8, PARTIALLY — this row is a REAL disagreement, not a hoist.** Diffing the two shape-by-shape (table below) found five shapes where they answer differently, so only the agreeing ones were delegated; the divergent ones keep their local answer with a `DIVERGENCE kept` comment naming what would change. Reconciling any of them flips which `operator=` overload a real assignment picks, which is a behaviour change and needs its own issue. Pinned by `tests/unit/tree_interp/rhs_value_category_pin.in`. |
| **Precedent, already fixed** — `is_vexing_param_binop`/`is_vexing_param_paren_expr`/`make_vexing_param_list` (rule_helpers.h:1464-1502) | #713's vexing-declarator silhouette, once copied ad hoc per rule | one named predicate + one decoder, used by func_param_rescue.cpp:278/286/450, var_decl.cpp:154, paren_expr.cpp, spike_rules.cpp | **agrees** — already the target shape for this whole family: one header-level predicate, N callers reading it, extended in place for #947's second silhouette instead of re-copied. Cited as the existence proof the migration below is modeled on. |

### D8 truth table — `rhs_value_category` vs `value_category::is_lvalue_expr_shape`

`rhs_value_category` (src/ir/bind_callsites.cpp) answers 3-way — 1 lvalue,
2 rvalue, 0 "can't tell" — and only the LVALUE leg is a question the shared
2-way predicate can answer. Rows read after the local ParenExpr peel.

| RHS shape | `rhs_value_category` (before) | `is_lvalue_expr_shape` | verdict |
|---|---|---|---|
| `NameRef` / `QualifiedName` / `MemberAccess` / `SubscriptExpr` | 1 | true | agree → **delegated** |
| `TernaryExpr` | already delegated (#1000) | [expr.cond]/4 on both arms | agree → **delegated** |
| `UnaryOp` `*p` | 1 | true | agree → **delegated** |
| `UnaryOp` other (`-`, `!`, `&`, `~`) | 0 | false | agree → **delegated** (false ⇒ 0) |
| literals, `NewExpr` | 2 | false | agree on "not lvalue"; the confident 2-vs-0 is local, kept |
| `UnaryOp` prefix `++`/`--` | 0 | **true** | **DISAGREE** — kept 0; promoting to 1 would turn `s = ++t;` from "no target picked" into the copy-assignment overload |
| `ThisExpr` | 0 (default arm) | **true** | **DISAGREE** — kept 0 (`this` is in fact a prvalue; the shared predicate's `true` is the one that looks wrong, so this is not a shape to reconcile blind) |
| `CommaExpr` | 0 (default arm) | recurses into the right operand ([expr.comma]/1) | **DISAGREE** — kept 0 |
| `CastExpr` (C-style) | 0 (default arm) | `is_lvalue_ref_type(children[0])` | **DISAGREE** — kept 0; only `NamedCast` is classified here |
| `NamedCast` to `T&` | 1, after peeling a leading `QualifiedType` and reading an UNSTAMPED `punct_id` as `&` | `is_lvalue_ref_type`: no peel, unstamped is neither form | **DISAGREE** on two sub-shapes — local walk kept |
| `CallExpr` | off `infer_type` of the expression (0 when absent) | off the callee's `resolved_decl` return slot | different INPUT, not a different rule — kept; the decl pin is not always available at binding time |

The two disagreeing cast sub-shapes are the CLAUDE.md landmine in miniature:
an unstamped `ReferenceType` is undefined, and these two consumers default it
opposite ways — `rhs_value_category` reads it as `&`, `is_lvalue_ref_type` as
neither. Making them agree means stamping the builders (four semantics-side
ones still do not), not editing either reader.

## Evidence

- `#1017` (closed by #1052 D6) — control-keyword walk-back x3, `for`
  missing from unary_prefix.cpp; filed directly off this family, now one
  `is_condition_keyword` table + one `condition_keyword_before` walk in
  rule_helpers.h.
- `#1023` (closed) — introduced `arg_type_unusable` in
  `init_by_value_param`/`own_aggregate_element`; its review
  (run/local/1023-review.md) named the now-dead `!arg_t`/`!vt`
  disjuncts as leftover. `own_conditional_arm` never got the guard —
  open gap, no issue filed yet (found in this research).
- `#1024` (closed) — scope_builder's alias merge; its own review
  (run/local/1024-review.md note 3) flags merge_program.cpp:247's
  older cross-TU dedup has a different blind spot (spelling-only) than
  the new structural one — never reconciled, both still live.
- `#1012` (closed, 2 review rounds) — named `ctor_callable`/
  `spelled_callable` explicitly as the pending-definition truth table
  copied a third time next to its own canonical `ctor_has_runtime_body`.
- `#924 #928 #932 #934 #946` (closed) — the anchors: each is "the fix
  landed in copy K of a rule, copies K±1..N still lack it" (aggregate
  conversion, paren-ctor fallback, nested-brace IL routing, arrow-chain
  re-anchor, canonical-speller split). None is a literal body
  duplicate like the rows above — they are the *pattern*, chased here
  into named functions.
- `#713`→`#1007` — the one family member already consolidated
  end-to-end (rule_helpers.h); the migration below models it.

## Target design

One header per phase gets a small set of NAMED, TESTED predicates every
caller in that phase links against instead of re-typing; no new
abstraction spans parser+semantics+ir (node shapes differ too much to
share one function, and the canonical-speller landmine proves
phase-crossing "unification" can silently break a load-bearing
distinction). Concretely:

```cpp
// src/semantics/ast_helpers.h (NEW; verbatim hoist, all byte-identical)
const Node* child_at(const Node& n, std::size_t i);
const Node* peel_parens(const Node* e);
const Node* peel_cv(const Node* t);                    // uses child_at
bool is_auto_builtin(const Node& n);
bool is_synthesised_name(std::string_view name);
// src/ir/lower_byval.cpp — one entry point all 3 by-value funnels call
// FIRST (deletes the dead !arg_t/!vt disjuncts as a side effect):
// AS LANDED (D4): a free function beside `require_typed`, taking the
// SLOT TYPE so it can restate the by-address precondition itself.
IrNodePtr reject_if_untyped_by_address(Lowerer& lo, const IrNode& val,
                                       TypePtr target, TypePos pos,
                                       std::string_view what,
                                       const Node& src);
// src/parser/rule_helpers.h (extends the #713 precedent)
inline bool is_condition_keyword(KeywordId k);              // 1 table
inline const Node* condition_keyword_before(
    const RuleContext& rc, size_t i, long stop);             // walk
// src/ir/callable_select.h — existing decl, callable_select.cpp stays
// the ONE impl; lower_bodies.cpp's ctor_callable lambda and
// lower_collect.cpp's spelled_callable local both deleted:
bool ctor_has_runtime_body(const Function* f);
```

Behaviour that MUST be preserved, encoded as parameters/types rather
than copies: `peel_cv` must keep the `child_at`-mediated empty-children
guard so a childless QualifiedType never UB-indexes; the
canonical-speller split (`canonical::spell` vs
`overload.cpp::spell_tid_canonical`) is explicitly OUT of this target —
it stays two functions by design (CLAUDE.md landmine); `own_conditional_
arm`'s fix must keep returning `val` unchanged for every shape that is
not the by-address Struct case, exactly as its siblings do — the new
entry point takes the same early-out precondition (`!val || !target ||
target->kind != Struct || !target->class_def`), not a new branch.

## Migration

Each step is a standalone, gate-able commit; run `tests/run-one.sh` on
the cited repro then the listed `tests/unit/<kind>` directory, full std
suite only where noted.

1. **Hoist `child_at`/`peel_parens`/`is_auto_builtin`/`is_synthesised_name`
   verbatim** into `src/semantics/ast_helpers.h`; delete the 8+3+3+2
   local copies. Byte-identical bodies, zero behavior change. Gate:
   `dump_symbols/`+`dump_resolved_ast/`+`tree_interp/` smoke, no golden
   should move. ~45 min Opus, delegable. **DONE (#1052 D1)** — the four
   helpers hoisted verbatim (every copy re-read and confirmed
   byte-identical against main first), 16 local definitions replaced by
   `using ast_helpers::…;`, and the two `is_lvalue_arg` wrappers deleted
   outright rather than hoisted. Proof of zero behaviour change:
   `--dump-symbols` and `--dump-resolved-ast` are byte-identical between
   the pre- and post-binaries over all 1863 unit programs; unit suite
   1873/0/2 (1868 + the five new tests), std utility/type_traits/memory/
   vector 143/0. New goldens: `tests/unit/tree_interp/ast_helpers_{child_at,
   peel_parens,auto_builtin,synthesised_name,lvalue_arg}.in` — one per
   helper, exit 42, and each also verified under `clang++ -std=c++23`.
   Note they CANNOT A/B (a verbatim hoist has no behaviour delta); they
   exist so a future re-divergence is visible, which the Risk section
   below calls out as the point of this step.
2. **Fold `peel_cv`'s inline copy** (validate_ambiguous_calls.cpp:166)
   into the hoisted `child_at`-based one; verify with an empty-children
   probe. Gate: `validate*/`+`tree_interp/` ambiguous-call goldens.
   ~30 min Opus. **DONE (#1052 D2)** — `src/semantics/ast_helpers.h`
   created with `child_at` + `peel_cv` (namespace `ast_helpers`, so it
   cannot collide via ADL with the anon-namespace `child_at` copies step
   1 still has to remove); all three `peel_cv` definitions deleted and
   re-pointed at it. The inline copy's only divergence was handing back
   a CHILDLESS `QualifiedType` where the shared one returns null; both
   of its call sites feed `classify_arith`, which answers false for
   null and for any non-`BuiltinType` kind alike. No golden moved.
3. **Fix `own_conditional_arm`'s missing `#1023` guard** (file a new
   issue first) — real behavior change: untyped by-address arm now
   Placeholders instead of passing through. Land BEFORE step 4. Repro
   from #1000's probes (run/local/1000rv-*). Gate: `tree_interp/`,
   `DBG_OWNERSHIP=1` census bypass → 0. **Fable/Opus-with-review** —
   ownership-funnel judgement, not delegable.
4. **Introduce `reject_if_untyped_by_address`**, route all three
   funnels through it, delete the dead `!arg_t`/`!vt` disjuncts. Gate:
   `tree_interp/` by-value suite + `DBG_OWNERSHIP=1` census unchanged
   vs step 3. ~1 hr Opus + review. **DONE (#1052 D4, base 5e578a23)** —
   with the routing already half-done by B2: the helper lives in
   `src/ir/require_typed.h` beside `require_typed` (its natural home —
   it is the same decision one precondition wider), it takes the SLOT
   TYPE rather than a `Class*` so it can restate both preconditions
   itself (`target` is a class object AND that class is passed by
   address), and `own_into` calls it once. One `!vt` disjunct deleted,
   with the proof recorded in the row above. `Lowerer` gains a second
   friend declaration for it, for the same reason C1 needed the first:
   `class_passed_by_address` is private. Zero behaviour change, proven
   two ways: `--dump-tree-ir` is byte-identical over ALL 1894 unit
   programs, and the `CPPLET_DBG_OWNERSHIP` + `CPPLET_DBG_UNTYPED`
   totals are byte-identical over the 81 ownership `tree_interp` tests
   and the 9 probes. Unit 1892/0/2, unchanged.
5. **Consolidate ctor-callability**: delete `ctor_callable`
   (lower_bodies.cpp) and `spelled_callable` (lower_collect.cpp),
   route both to `callable_select::ctor_has_runtime_body` — proven
   output-identical truth table, no golden should move. Gate:
   `tree_interp/` ctor + `dump_instantiations/`. ~40 min Opus,
   delegable; ship the equivalence proof in the commit message.
   **DONE (#1052 D5)** — both copies deleted; the four
   `build_ctor_mem_init_prologue` uses and `array_fields_lowerable` now
   call `callable_select::ctor_has_runtime_body` directly. Proof:
   `spelled_callable` was ANDed with the shared predicate on the very
   next line, and the copies could only differ from it on "deleted AND
   already has a body" (copy: true, shared: false), so the conjunction
   already WAS the shared predicate; that row is unreachable because
   `= delete` on a ctor parses to a `CtorDecl` (ctor_decl.cpp:44), which
   queues no `pending_bodies_` job (lower_collect.cpp:1761) and matches
   no `fill_*` synthesis (those require `is_defaulted`, the sibling
   branch of the same `if`). Empirically: `--dump-tree-ir` byte-identical
   over 1313 programs (unit tree_ir + tree_interp, std/memory,
   std/utility). Pin test:
   `tests/unit/tree_interp/ctor_runtime_body_shapes.in`.
6. **Fix `#1017`**: hoist `is_condition_keyword`/
   `condition_keyword_before` into rule_helpers.h, point the three
   parser rules at it, add the missing `for` case. Gate: `tree_interp/`
   control-flow goldens (new `for (...) *p = 1;` case) + `--dump-ast`
   on all three shapes. ~45 min Opus.
7. **Reconcile the two alias-dedup mechanisms** (merge_program.cpp:247
   vs scope_builder.cpp:2550) — **DONE in C-5 (2026-09-05)**, as the
   design predicted: merge_program's Opaque bucket learned structural
   equality rather than either side being deleted.
   *Measured first,* with two new `--program` tests. (a) Same type, two
   spellings (`using P = Cell*;` vs `using P = ::Cell *;`,
   tests/unit/program/alias_same_type_two_spellings_two_tu): the textual
   Opaque key made them two entities and BOTH survived the merge;
   scope_builder's #1024 check then coalesced them, so one key
   (`Box<Cell*>`) came out anyway — the textual comparison was doing no
   work the structural one wasn't redoing. (b) Same name, different types
   (`int` vs `long long`, alias_conflicting_types_two_tu): both keep
   their entity under either rule, neither mechanism diagnoses, and the
   ambiguous name reaches the interpreter as
   `Placeholder "sizeof: type unresolved"` — pinned as today's behaviour,
   NOT as the desired one; the ODR diagnostic is **#1194**, not C-5's.
   The alias key carries `head` (the TemplateDecl's parameter list) so an
   alias TEMPLATE cannot dedup across TUs ignoring its parameters —
   `alias_decls_equivalent` compares TARGETS only (round-2 review).
   *The change:* ONE predicate `alias_decls_equivalent(a, b)`
   (deduce.h, `types_equal` on the two targets) used by both sites; the
   shape accessors `alias_target_of` / `alias_name_of` hoisted from
   scope_builder's anonymous namespace into `ast_helpers.h` (the D1
   home); merge_program's aliases and typedefs leave the raw-spelling
   key for scope+NAME plus that predicate, and `EnumDecl` / `ConceptDecl`
   keep the textual key (their decl-vs-def split is what it was for).
   Gate: unit 2098/0/5, program/ 39, multi_input/ 6, build/ 6, driver/ 12,
   and the C-5 A/B captures (1567 unit+probe, 373 std).

## Risk

- Steps 1,2,5,6 are pure/near-pure hoists of proven-identical (or
  -equivalent) logic — risk is a missed call site, not a wrong answer;
  catch with a byte-for-byte `--dump-symbols`/`--dump-resolved-ast`
  diff over the unit corpus before the suites.
- Steps 3/4 change runtime behavior: a program that today silently
  passes an untyped value through a conditional arm starts
  Placeholder-trapping. Measure with `CPPLET_DBG_OWNERSHIP=1
  --dump-tree-ir` census (bypass count → 0) and the self-interp-ladder
  Placeholder count (must not increase — the #1040-regressed-#989
  failure mode).
- Step 7 is the highest-risk item: both mechanisms sit upstream of
  instance-key spelling, the machinery #989/#1024/#1027/#1031 spent
  the 08-28 night on. Measure: `self-interp-rung.sh scopes` must not
  regress past mechanism 4 (#1041); ladder Placeholder count (911 at
  9200749b, docs/self-interp-recon.md) is the tripwire — any rise is
  a hold.
- None of these predicates carry a golden of their own today; step 1
  is the first chance to add one unit test per cluster — skipping that
  leaves future re-duplication as invisible as today's was.

## Size

- ~14 clusters, ~40 sites migrated in steps 1-2/5-6 (mechanical); 2
  funnel functions rewritten in steps 3-4; 2 dedup mechanisms
  reconciled (not merged) in step 7. LOC: hoists ≈150 removed/60 added
  (net negative); step 3 ≈15 lines; step 4 ≈40 lines (new fn + 3
  call-site rewires); step 7 design-bound, likely 80-150 lines.
- Agent-hours (Opus speed): steps 1,2,5,6 ≈0.5-0.75 hr each, fully
  delegable. Step 3 ≈1-1.5 hr, Fable/Opus-with-review. Step 4 ≈1 hr,
  Opus + review. Step 7: Fable-only design call (~1 hr), then
  Opus-delegable landing (~1-2 hr) once written down.
