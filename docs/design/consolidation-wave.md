# Consolidation wave — one speller, one ownership funnel, loud untyped

Milestone: https://github.com/IvanPleshkov/cpplet/milestone/1 (2026-08-28).
Research reports (read-only inventories with file:line evidence, one per
family): [spellers](consolidation/spellers.md) ·
[ownership](consolidation/ownership.md) · [untyped](consolidation/untyped.md)
· [duplicated predicates](consolidation/dups.md).

## 1. Why a wave, not another bug night

Two night runs (08-27, 08-28) closed 21 issues and filed 43. Of the 28 filed
on 08-28, three were regressions we introduced (#1040, #1033-1, #1042); the
rest were pre-existing bugs the adversarial reviews *found*. So the count
is not decay — but the SHAPE is: every fix of the night sat on one of three
shared contracts, and each fix touched one more copy / one more route of
the same contract:

| family | contract | 08-27/28 fixes on it | still open on it |
|---|---|---|---|
| A — instance-key spellers | "spell a type into the registry key" exists 4× (engine, overload walk, deduce, five IR heads) + 6 frame copies + 4 fill / 3 strip impls | #989 (3 rounds) #1040 #1043 #1024 #1027 | #1021 #1025 #1026 #1029 #1030 #1037 |
| B — ownership funnel | "put a class value into a slot" — the funnel exists (`pass_arg`/`own_*`) but 12 of 24 routes bypass it; 5 classifiers, 5 lifetime mechanisms | #1004 #1006 #1011 #1012 #1013 #1000 #1023 | #1042 #1039 #1035 #1033 #1028 #1019 #1005 #1003 #1002 #1001 #966 + **4 unfiled bypasses found by the research: #1045–#1048** |
| C — untyped operands | semantics leaves `(Reference ?)`/null types; the lowerer's 51 class-deciding consumers fold "unknown" into "not a class" and fall through silently; the ownership census skips untyped params | #1018 (= #1024 + #1027) #1031 #1023 | #1008 #1032 #1036 #997 #991 #992 #1041 #1044 |
| D — duplicated predicates | 14 clusters (8× `child_at` … ) incl. 2 proven disagreements | #1007 (the precedent) | ~~#1017~~ (done, D6) #1044 |

Measured footprint (whole-program ladder at 9200749b: 911 Placeholders /
65 988 functions / 608 with Placeholders; 4-TU probe: 968 Placeholders, 49 %
untyped-family, plus 1 515 silent half-types): the three families are most
of what is left between the compiler and running itself. Fixing them
route-by-route is what the last two nights did; the wave removes the copies.

## 2. Target designs (one paragraph each; details in the reports)

**A.** One recursion, contracts as data: `canonical::spell(node, Contract,
out, Pos)`. `Pos ∈ {Head, Arg, PathFirst, PathRest, Wrapper}` is threaded by
the recursion, so "a leg that drops the qualification flag" (#1040, #1043)
is unrepresentable. `Contract` presets encode the contracts that exist for a
reason — `scope_walk_path()` = `Alias::PeelNamespaceScope` (cb105: class-
scope aliases stay bare), `as_registered()` = `Alias::PeelNone` (#405),
`registry_key()` = `PeelAny` + CB-212 hook. The `bare head + args` frame
becomes ONE `spell_template_id`. Structural keys are NOT this step (the
string is the symbol-table bucket, `ir::Class::name` and `type_info::name`);
a `KeyId` intern + `CPPLET_DBG_KEYS=1` miss-explainer is the cheap middle.

**B.** `own_into(raw, target, ConsumerKind, SlotPolicy) → OwnedValue` — the
only producer of a class value in a slot; `OwnedValue` cannot be fabricated
outside lower_byval.cpp; `to_rvalue` splits into `decay()` (non-class) and a
class-refusing `to_rvalue`; one `SlotPolicy ∈ {FullExpr, ConsumerOwns,
ElidedInto, ModuleStatic}` replaces the bool-at-mint + revoke + RAII frame +
`Return::var_ref` stamp + retarget; `classify_arg` becomes the one
classifier. The census gains the invariant it cannot state today: *at most
one owning copy between the source glvalue and the slot*, over every
consumer kind (today it walks call arguments only — which is why #1004,
#1006, #1013 and #1042 all landed with the census reading 0).

**C.** `ClassAnswer ∈ {No, Yes, Unknown}` replaces the `Class*` predicate
that folds Unknown into No; `require_typed(node, TypePos, what, src)` at
every type-deciding consumer returns the #979-spelled Placeholder to emit;
`pos_exempt` encodes the legitimate unknowns (dependent-key bodies — 93 % of
the noise —, `va_list` stubs, discarded values, unevaluated operands, nodes
already under a Placeholder, all-literal operands); `CPPLET_DBG_UNTYPED=1`
counts what gets through, exempt vs not. Producers: stop minting half-types
(`lower_type.cpp:261/:321` return null like `:331`), then the top three
producers (#1036, #997, #1032), then dependent-key hygiene (#991, #992).

**D.** One header per phase for the named predicates (`ast_helpers.h`,
`rule_helpers.h` extension, `callable_select::ctor_has_runtime_body` as the
one ctor-callability impl, one `reject_if_untyped_by_address` for the three
funnels); the alias-dedup pair (merge_program vs scope_builder) reconciled,
not merged.

## 3. Order and dependencies

Cross-family ordering (each step is a commit gated by unit + full std +
ladder/rungs where the report says so; Fable-only steps run in the day
sessions, delegable steps in the night runs):

1. **Instruments first, no behaviour change** — B1 census widening, C0
   `CPPLET_DBG_UNTYPED` census, ~~A7 `KeyId` + `CPPLET_DBG_KEYS`
   miss-explainer~~ **(done)**. They give every later step a before/after
   number. Delegable. A7 landed as `src/semantics/key_id.{h,cpp}`: the
   registry interns every key it files (`Instance::key`, `KeyInterner::
   same_head` — the head bucket no map offered before), and
   `CPPLET_DBG_KEYS=1` explains a lookup ladder that ends without an
   instance by re-spelling the node under all four contracts and marking
   the one that would have hit. Verified by reverting e1de0c1b in a
   scratch build: the explainer prints `scope-walk ns=0/1:
   allocator<const Variable*> miss` beside `engine spell: allocator<const
   ir::Variable*> HIT` — #1043 named, not bisected. `[key-stat]` reports
   the 449-distinct-key measure directly.

   **B1 + C0 landed** (base 8ca77ba8) (unit 1867/0/2 unchanged, `--dump-tree-ir`
   byte-identical without the env vars). Recorded baselines — three corpora:
   **T** = the 79 ownership `tree_interp` tests (`byval*`, `aggregate*`,
   `copy*`, `dtor*`, `il_ctor*`, `move*`, `temp*`), **P** = the 9
   `tools/self-interp/probes/*.cpp`, **U** = 4 self-interp TUs
   (`parser/skeleton.cpp`, `semantics/lookup.cpp`, `ir/lower_stmt.cpp`,
   `backends/cps_interp/cps_interp.cpp`). Each number is the SUM over the
   files of the corpus, so the shared `std/` prelude is counted once per file.

   `CPPLET_DBG_OWNERSHIP=1`, checked/bad per `ConsumerKind`:

   | ConsumerKind | T | P | U |
   |---|---|---|---|
   | Call / VirtualCall / Construct / New (params) | 67/0 | 56/0 | 422/0 |
   | AggregateElement | 3/1 | 0/0 | 6/0 |
   | AssignRhs | 237/**207** | 311/**311** | 369/**360** |
   | VarDeclInit | 33/**14** | 27/**17** | 429/**84** |
   | ReturnValue | 168/**52** | 207/**79** | 620/**354** |
   | MaterializeInit | 160/3 | 7/0 | 534/3 |
   | NewInit (`New` 2/5) | 0/0 | 0/0 | 0/0 |
   | skipped untyped params | 304 | 304 | 215 |

   The parameter arm is 0 bad on all three, unchanged from before B1. The
   value slots are the twelve bypass rows of `consolidation/ownership.md`
   made countable: `AssignRhs` is dominated by the memberwise field copies
   of synthesised copy/move constructors (#960/#1042 family) and
   `ReturnValue` by the `to_rvalue` tail at `lower_stmt.cpp:2296` (#1019).
   B3/B4/B5/B6 each drive one row down; B8's exit condition is 0 everywhere.

   `CPPLET_DBG_UNTYPED=1`, null/half/NON-exempt per position:

   | position | T | P | U |
   |---|---|---|---|
   | value-read | 6051/376/**1315** | 5414/365/**1267** | 3160/577/**1172** |
   | binary-operand | 3960/127/**1303** | 3598/129/**1270** | 2059/226/**899** |
   | unary-operand | 2738/494/**1018** | 2549/516/**1071** | 1554/493/**921** |
   | return | 1076/470/**1083** | 1013/441/**997** | 600/369/**706** |
   | assign-operand | 1165/413/**439** | 1077/385/**456** | 728/398/**574** |
   | call-arg | 303/688/**807** | 292/666/**713** | 204/567/**631** |
   | init | 659/59/**183** | 597/54/**179** | 349/71/**156** |
   | subscript-base | 0/10/**1** | 0/11/**2** | 0/85/**81** |
   | condition | 48/0/0 | 42/0/0 | 25/16/**17** |
   | discarded (also exempt) | 1548/200/0 | 1463/188/0 | 960/221/0 |
   | exempt: dependent-key body | 12488 | 11194 | 6324 |
   | exempt: discarded value | 1748 | 1651 | 1181 |

   Caveats the numbers carry: the dependent-key bucket is a PROXY —
   `tree_has_dependent_name_ref(fn->ast_back)`, i.e. "the body still names
   a template parameter" — so it catches uninstantiated primaries but NOT
   the dependent-KEY instances of #991/#992, which is why the exempt share
   here is ~70-75 % rather than the 93 % `consolidation/untyped.md` measured
   on driver.ir. Step C4's `Function::key_is_dependent` stamp is what makes
   the split exact; re-baseline then. Unevaluated operands (`sizeof`,
   `decltype`, `noexcept`, `requires`) are not a separate bucket because
   they do not survive into Tree IR, and the `va_list` (#877) and
   all-literal exemptions are not encoded yet.
2. **Hoists that cannot change output** — ~~D1~~, ~~D2~~, ~~D4~~, ~~D5~~
   (`ctor_has_runtime_body`), ~~D8~~,
   ~~A1~~ **(done)**, ~~C1~~ **(done)** (lift `arg_type_unusable` / `class_of_operand`). Delegable; a moved
   golden is a bug. **D1, D2 and D5 are DONE** (#1052, 2026-08-28):
   `src/semantics/ast_helpers.h` now holds the ONE `child_at`, `peel_cv`,
   `peel_parens`, `is_auto_builtin` and `is_synthesised_name`; the 8+3+3+2
   anonymous-namespace copies are `using ast_helpers::…;` lines, the two
   `is_lvalue_arg` wrappers are gone (their four callers read
   `value_category::is_lvalue_expr_shape` directly), and ctor-callability
   is one predicate (`ctor_callable` and `spelled_callable` deleted). No
   golden moved; for D1 `--dump-symbols` AND `--dump-resolved-ast` are
   byte-identical over all 1863 unit programs, and five
   `tests/unit/tree_interp/ast_helpers_*.in` pin one helper each — the
   first goldens this family has ever had. The `ast_helpers` NAMESPACE is
   load-bearing and stays: a global `child_at` would be found by ADL on
   `Node` beside any future local copy and make the unqualified call
   ambiguous.
   **A1 is DONE** (2026-08-28):
   `canonical::{Pos, Contract}` + the `registry_key()` /
   `scope_walk_path()` / `as_registered()` presets are in
   canonical_name.h, and the engine's recursion is
   `spell_impl(node, out, Contract, Pos)` — the two ad-hoc
   `allow_*_prefix` bools are gone, position answers both
   qualification questions, and declarator wrappers and the alias peel
   are TRANSPARENT (they spell their child at their own `Pos`), so the
   #1040 / #1043 "a leg dropped the flag" shape is unrepresentable
   rather than merely fixed. One deviation from §2 A: there is no
   `Pos::Wrapper` — transparency is the stronger form of "forwards",
   and a value no leg can name is a value no leg can get wrong.
   `scope_walk_path()` and `as_registered()` are declared and
   implemented but NOT wired *as of A1* (A2 and A3 flipped the call
   sites; both are DONE below); the engine still refused
   `Defaults::{Fill,Strip}` at that point (A3 landed `Strip`, `Fill`
   is A4), which is what made `as_registered()` fail loudly instead of
   silently spelling defaults as written. Byte-identical: 6518 `[inst-add]` /
   `[key-stat]` lines over tests/unit/{instantiations,instance_symbols,
   symbols,tree_ir} and 10 probes diff clean, `keys.in` still mints
   449 distinct keys, `1024-key3.cpp` still ONE `vector<…>` key, the
   Tree IR of four self-interp TUs is byte-identical, and the unit
   suite is unchanged (1873/0/2 on the tree it landed on).
   **D8 is DONE** (#1052, 2026-08-28): `src/semantics/scope_predicates.h`
   names the scope-kind vocabulary (`is_class`, `is_template_params`,
   `is_namespace_like`, `is_function_local`,
   `class_body_of_template_params`); lookup.cpp's eight inline
   `s->kind == ScopeKind::…` tests and bind_capture_types'
   `decl_is_function_local` / `decl_is_class_member` now read it. Three of
   those eight were not one-liners but the same five-line "descend from a
   TemplateParams wrapper into its Class child" walk (#543) copied
   verbatim with three different fallbacks; that walk is the only member
   of the cluster with behaviour to get wrong, and it is now written once.
   `rhs_value_category` is the OTHER half and is only PARTIALLY hoisted on
   purpose: diffing it against `value_category::is_lvalue_expr_shape`
   shape-by-shape (truth table in `consolidation/dups.md`) found FIVE real
   disagreements — prefix `++`/`--`, `ThisExpr`, `CommaExpr`, a C-style
   `CastExpr`, and a `NamedCast` whose target is `QualifiedType`-wrapped
   or carries an UNSTAMPED `punct_id`. The agreeing shapes now delegate;
   each divergent one keeps its local answer under a `DIVERGENCE kept`
   comment naming what would flip, because reconciling any of them changes
   which `operator=` overload a real assignment picks. The cast row is the
   `punct_id` landmine in miniature: the two readers default an unstamped
   `ReferenceType` opposite ways, so the fix is to stamp the four
   semantics-side builders, not to edit either reader. Zero behaviour
   change: unit 1892/0/2, `--dump-tree-ir` byte-identical over all 1892
   unit programs, no golden moved; `tests/unit/tree_interp/
   {rhs_value_category_pin,scope_predicates_lookup_pin}.in` pin the rows.
   **C1 is DONE** (#1051, 2026-08-28):
   `src/ir/require_typed.{h,cpp}` now owns `type_unusable` /
   `untyped_reason` / `require_typed` and the three-valued
   `class_of_operand` (`ClassAnswer{No,Yes,Unknown}`);
   `Lowerer::class_of` is deleted and its five callers spell the old
   "unknown means not a class" fold out loud as
   `.class_or_null_folding_unknown()` — grep that name for exactly what
   C5 has left. `TypePos` is one enum shared with the C0 census, and
   `verify_typed_operands` prints a `require_typed refused <pos> = N`
   row. Zero behaviour change: unit 1868/0/2, tests/std/{memory,vector}
   green, no golden moved, `CPPLET_DBG_UNTYPED`/`_OWNERSHIP` totals over
   the 9 probes byte-identical before/after (`run/local/1051-P-{pre,post}.txt`).
   **D4 is DONE** (#1052, 2026-08-29, base 5e578a23): the funnels' entry
   guard is now a NAMED question — `reject_if_untyped_by_address(lo, val,
   target, TypePos, what, src)` in `src/ir/require_typed.h`, one
   precondition wider than `require_typed` (the slot is a class object,
   AND that class is passed by address), which is why it takes the slot
   TYPE and not a `Class*`. B2 had already merged the three copies into
   `own_into`, so D4's routing work was one call site; what it adds is
   that a consumer joining the funnel later inherits the guard by CALLING
   one function rather than by copying three lines — the failure mode
   `own_conditional_arm` demonstrated (#1044). The dead `!vt` disjunct is
   gone with a proof at the site: past the class-object early-out and past
   `class_passed_by_address`, a null answer from the guard can only mean
   the peeled type is non-null, which is the derivation the deleted half
   repeated; B2 had already taken the other two copies (282/473) with it.
   Zero behaviour change, proven two ways: `--dump-tree-ir` byte-identical
   over ALL 1894 unit programs, and `CPPLET_DBG_OWNERSHIP` +
   `CPPLET_DBG_UNTYPED` totals byte-identical over the 81 ownership tests
   and the 9 probes. Unit 1892/0/2, unchanged; no golden moved.
   `tests/unit/tree_interp/untyped_arm_trivial_class_not_refused.in` pins
   the precondition the guard now owns (a trivially-copied class must be
   DECLINED, not refused) and is the tripwire if a later step hoists the
   guard ahead of the by-address gate.
3. **The known bypass/gap fixes as ordinary issues** — ~~#1044~~, #1045,
   ~~#1046~~, #1047, #1048, ~~#1017 (D6)~~, ~~#1042~~. Delegable with review; they are also the tests
   the later steps must keep green. **D6 is DONE** (#1052, 2026-08-28):
   `is_condition_keyword` (the table) + `condition_keyword_before` (the
   AttributeList / `constexpr` / `consteval` walk) in
   `src/parser/rule_helpers.h`; expr_stmt.cpp, cast_unary_ambig.cpp and
   unary_prefix.cpp deleted their copies, and unary_prefix's missing
   `for` is gone with them. The inventory undercounted the cluster:
   the same predicate had SEVEN copies — `postfix_inc_dec.cpp`,
   `unary_logical_sign.cpp` and rule_helpers.h's own
   `left_is_pending_postfix` / `left_is_pending_prefix_unary` each
   peeked a fixed slot with no walk, and that carried a LIVE bug
   (`if constexpr (c) ++v;` folded `(c)++` as a postfix increment,
   stranded the `if` and trapped — #1015's shape one rule family over).
   All seven route through the helper now. No golden moved; four
   `tests/unit/tree_interp/cond_kw_walkback_*` goldens pin the sites.
   **#1044 is DONE**
   (2026-08-28, on top of C1): `own_conditional_arm` now calls the shared
   `require_typed` at `TypePos::ConditionalArm`, and — the half that made
   the guard reachable — lower_expr.cpp takes the arm's target from the
   OTHER arm ([expr.cond]/4) when the arm has no type of its own.
   Previously an untyped arm left the target null, the funnel returned at
   its first line, and `to_rvalue` produced an image: `run/local/1051-t3.cpp`
   returns **50** on the pre-fix binary (a write through the conditional's
   result was visible through the source object) and **42** under clang.
   New tests `tree_ir/conditional_arm_untyped_value` (the arm was
   `(LValueToRValue (VarRef r))`, now a Placeholder) and
   `tree_interp/conditional_arm_untyped_diagnosed` (silently 42 before,
   a loud trap now). Unit 1870/0/2, tests/std/{memory,vector} green,
   `tools/affected-tests.py --run` 2439/0/0, and the `CPPLET_DBG_UNTYPED`
   / `CPPLET_DBG_OWNERSHIP` totals over the 79 ownership tests and the 9
   probes are unchanged — the funnel fires on no existing corpus, so this
   is a gap closed, not a behaviour swap.
   **C5 file 1 of 4 (lower_call.cpp) is DONE** (2026-08-29, base f14786ef):
   of the file's `X->type && …Struct` idioms, three decided WRONGLY on a
   missing type and now take a `require_typed` exit — the `is_dtor_call`
   [expr.call]/5 no-op (an untyped receiver "destroyed" an object whose
   destructor never ran; `MemberBase`), the builtin functional cast's two
   type-MINTING legs (`int(e)` stamped the destination type onto an operand
   that never had one, so a class payload was flattened to 0 — the failure
   #1069's own comment names; `ConvertOperand`), and the CPO leg, whose
   fall-through emitted a `Call` with no `this` child so `lower_call_args`
   filled the receiver slot with the first user argument (`MemberBase`,
   armed on inspection, no corpus shape reaches it). The rest are either
   type-side (a `pointee` / `param_t` already null-checked one line up) or
   the callable-object dispatch ladder, where an untyped receiver only means
   "this reading does not apply" and every leg already ends at the loud
   "call callee shape not yet lowered" — per-site table in
   run/local/1051-c5-call-appendix.md, migration detail in
   docs/design/consolidation/untyped.md step 5. Unit 1966/0/2 (baseline
   1963/0/2 + the 3 new tests), tests/std/{vector,string,functional,memory}
   131/0/0, and the `--dump-tree-ir` of the 9 probes and the 4 census TUs is
   **byte-identical** before and after, so both census tables are unchanged,
   `CPPLET_DBG_OWNERSHIP`'s parameter kinds stay bad=0, and the ladder cannot
   move. Tests: `tree_interp/pseudo_dtor_untyped_receiver_diagnosed` and
   `tree_interp/functional_cast_untyped_operand_diagnosed` (both returned a
   silently wrong value on the pre-fix binary — rc 50 — and are rejected
   now), plus `tree_ir/pseudo_dtor_untyped_receiver`, which also pins that a
   real `q->~I()` on an `int*` keeps its no-op.

   **C5 file 2, lower_operators.cpp, is DONE** (2026-08-30). Five sites
   decided (table: run/local/1051-c5-ops-appendix.md). The three receiver
   sites — a member `operator@`'s object and both `operator[]` paths — are
   armed on `Unknown` via `require_typed_operand` at `TypePos::MemberBase`,
   where an unclassifiable receiver used to skip
   `mark_virtual_operator_call` and static-dispatch a virtual operator;
   they fire zero times over the 13-TU corpus, so `CPPLET_DBG_UNTYPED` and
   `CPPLET_DBG_OWNERSHIP` are byte-identical before and after. The two
   sites that carry the debt, lower_operators.cpp:1120 and the
   compound-assignment arm, could NOT be armed on `Unknown`: doing so
   turns 16 + 1 unit tests that run correctly today into traps, every one
   a producer defect (an unresolved call return type, an `auto` loop
   variable) belonging to step 3. They were armed on `ClassAnswer::Yes`
   — #1008 in full: past #619 a class operand has no built-in candidate,
   and both were lowering to a payload-wise `BinaryOp` over struct Values
   that answered `true` for two different objects — and that arm is
   PARKED at landing (`kArmBuiltinOpOnClassOperand = false`, **#1120**):
   the full std gate and the reviewer both showed it trapping four VALID
   chrono / typeinfo programs that ran right by luck (a defaulted `friend
   operator==`, `duration==` across a defaults-filled spelling,
   `time_point + duration`, `type_info::operator==` on a `typeid`
   prvalue), and the compound-assign half fires BEFORE #619's conversion
   attempt (a class with `operator int()` has a built-in `+=`). Every one
   is a producer that never found the user operator; #1120 lists them,
   the three arm pins (`builtin_binop_class_operand_diagnosed`,
   `builtin_compound_assign_class_operand_diagnosed`,
   `tree_ir/builtin_op_class_operand_placeholder`) `.skip` on it, and the
   constant flips when the list is fixed. The arm also exposed two unit
   tests passing for the wrong reason — a LOST `std::cout << std::endl`
   (#1118) and `invoke_result<Fi>::type` folding to `Fi` (#1119) — filed,
   not skipped, since the parked arm no longer reaches them. What lands is
   the three `Unknown` guards, byte-identical on the whole corpus (they
   fire nowhere today); the +5 Placeholders the armed build showed on
   lower_stmt.cpp / cps_interp.cpp (`__deque_iterator` / `string_view`
   `operator==` unresolved in cpplet's own src/) are the same family and
   are on #1120's list.

   **C5 file 3 of 4 (lower_stmt.cpp) is DONE** (2026-08-30, base
   92273ed1): the inventory's "25 sites" are really TWO decisions with
   many legs each, and arming the legs one by one would have reported
   one object up to seventeen times. `lower_return`'s by-value leg — the
   seven `ret_t && …Struct` guards (#475 slice, #460 NRVO stamp,
   `Construct` stamp, #1011 ExprBlock stamp, #1000 conditional elision,
   #469 copy-ctor) — fails ALL SEVEN at once on a null `ret_t`, so the
   operand fell to `to_rvalue` and the caller got a bitwise image of a
   class object whose source still ran its scope-exit destructor;
   armed on the `ClassAnswer::Yes` half only, per files 1 and 2.
   The SECOND decision — `lower_var_decl`'s seventeen `v_ptr->type &&
   …Struct` legs, a ladder with one exit whose dtor registration twenty
   lines below reads the same `v_ptr->type`, so an untyped declaration
   gets neither a constructor nor a destructor — was prototyped the same
   way and **deliberately not landed**: it traps the `parser` rung on
   `auto local_windows = std::move(ctx.dirty_windows[ri]);`
   (src/parser/driver.cpp:365), a `pair<uint32_t,uint32_t>` whose
   bitwise image is CORRECT because nothing is owned. That is the rule
   working: the debt there is the producer (#997/#1032), not the
   consumer. `emit_local_dtor_call`'s `!local->type` early-out (the
   inventory's :2744/:4464) needs no arming either — it is unreachable
   for a class, because all 36 `block_locals_` registration sites are
   themselves gated on `v_ptr->type` being `Struct`/`Array`. Unit
   1969/0/2 against a 1967/0/2 baseline, std vector 55/0 + string 23/0,
   `CPPLET_DBG_UNTYPED` byte-identical over the 9 probes and 4 census
   TUs, rung `parser` still 42. Per-site table (all 57 `TypeKind::Struct`
   reads), census tables, two measurement traps and four producer
   findings in run/local/1051-c5-stmt-appendix.md.

   **C5 file 4, lower_class_init.cpp + lower_collect.cpp, is DONE**
   (2026-08-30). The two files' `X->type && …Struct` idioms surveyed — 41 rows in the appendix table, 34 by a plain `kind == TypeKind::Struct` grep (table:
   run/local/1051-c5-init-appendix.md) and the inventory's "×4 + ×4"
   count does not survive the re-verification: 33 of them are TYPE-side
   — a declared field / base / parameter / global type, an
   `lower_type` result already null-checked one line up — where a null
   means "this reading does not apply" and an operand funnel has
   nothing to say. lower_collect.cpp has NO operand-typed class
   decision at all in its collection passes. Three sites were armed,
   all on the `ClassAnswer::Yes` half (the SLOT's class is known): the
   two base-subobject aggregate probes (lower_class_init.cpp, the
   prvalue route `lower_class_construct_with_bases` and the statement
   route `emit_class_aggregate_assigns`), which gate on `probe->type`
   and therefore DROPPED the ownership funnel's own Placeholder —
   letting a refused value fall through to brace elision
   ([dcl.init.aggr]/15), where it lands in the base's first MEMBER and
   shifts every later element by one subobject; and the NSDMI generic
   fallback (lower_collect.cpp `lower_member_initializers`), whose four
   class-typed routes are chosen on the slot's class and whose
   `to_rvalue(lower_expr(...))` tail stored an untyped payload into a
   Struct-shaped slot — the wrong-shape trap #680 and #1092 each closed
   for one initialiser FORM, reopened by a missing type. That last
   refusal is HARD (#1106): the `field_init_ir` store deliberately
   drops a soft Placeholder and zero-fills. Measured: the 13-TU
   `--dump-tree-ir` and both census tables are BYTE-IDENTICAL before
   and after, so these are guards, not a reduction, and the ladder
   cannot move. Pin: `tree_interp/aggregate_base_slot_untyped_refused`
   (the refusal now names `Base`, the slot that made the class
   decision, instead of `function<std::string()>`, the elided member it
   used to leak into). One pre-existing bug found and NOT fixed: a
   base-slot element of type `Base&&` (`Guard{std::move(bb), 7}`) fails
   the same hand-rolled `->type->kind == Struct` test because the type
   is a Reference, elides into `Base`'s first member and drops the last
   element — clang 42, cpplet 50; `class_of_operand`, which peels the
   reference, is the fix and the repro is in the report.
4. **A2** (overload's walk → engine with `scope_walk_path()`; the a09d620
   shape) — **Fable-only**; then A3 (deduce → `as_registered()`, output
   moves: read every golden), A4 (fill/strip), A6 (IR heads,
   #1037). Re-ladder after each.
   **A2 is DONE** (2026-08-29): `spell_tid_canonical` is a six-line
   wrapper — its two flags map onto `Pos` (ns → Arg, owner-only →
   Head, neither → PathRest; no caller asks for ns-without-owner) and
   it calls `canonical::spell(n, scope_walk_path(), out, pos)`. The
   cb105 gate is the preset's `Alias::PeelNamespaceScope` in
   `peel_under`, now the thing under test; a09d620's regression was
   the `PeelAny` contract, which this preset does not use. −262 LOC.
   Leg-by-leg the engine differs only by spelling MORE (QualifiedName
   leaf peel of a namespace-scope alias, `decltype(var)`, NTTP
   folding), i.e. a scope-walk miss can only turn into a hit.
   Byte-identical (stdout+stderr under `CPPLET_DBG_CHAIN=1
   CPPLET_DBG_KEYS=all --dump-tree-ir`, prefix e339c28b): 118/118 dump
   kinds + `keys.in` (403 keys) + `1024-key3` + 25 `989rv` probes +
   cb105; 1288/1289 tree_interp — the one diff is
   `ctad_from_auto_variable`, where the engine spells the `decltype(l)`
   arg the old speller refused, so the member-call receiver's scope
   walk HITS (three `[key-miss]` lines gone, `pins` 12 → 13) and the
   IR of one field access simplifies; the test passes on both; a std
   sample (vector string memory map functional chrono regex) and nine
   self-interp TUs identical, +0 −0 Placeholders. Reviewer's four
   probe families (cb105 chains, class-body aliases, `vector<ns::X>`
   walks, NTTP/decltype) identical. Unit 1932/0/5 on e339c28b, gate
   std 868/0/1. Five stale "hand-rolled" mentions rewritten
   (overload.cpp keydbg, canonical_name.h ×3, CLAUDE.md landmine,
   docs/maps/resolve.md, spellers.md step 2).
   **A3 is DONE** (2026-08-30, night): `deduce.cpp`'s `spell_instance_key`,
   the last hand-rolled copy of the recursion, is six lines —
   `canonical::spell(n, as_registered(path, strip), out, Pos::Head)` —
   and its ten call sites name the preset. Two knobs had no home in
   `Contract` and are now FIELDS (not globals): `Contract::Path`
   (`Full`/`LeafHead`/`Leaf`) for the old `full_head`/`full_args` pair,
   because `Pos::PathFirst`/`PathRest` only order components inside a
   full expansion and cannot say "truncate to the leaf"; and
   `Contract::prefix_real_class_only` for the #946 narrowing, which only
   `as_registered()` may set — under `Alias::PeelNone` every alias
   reaches the prefix leg, while the peeling contracts prefix any
   `DeclKind::Type` and A1 pinned that byte-for-byte.
   `strip_defaults` became `Defaults::Strip`, implemented in the engine
   at every TemplateId depth (the Strip half of A4; `Fill` still
   refused). One recursion change: a TemplateId's head spells at
   `pos == Pos::Head ? Pos::Head : Pos::PathFirst`, so `Pos::Head` names
   the head of THE key while a nested head stays a path component —
   behaviourally a no-op under both peeling contracts, and what keeps
   `Holder<std::vector<int>>` whole inside. −108 LOC net in `src/`.
   Output MOVED, as designed, and the move is ONE shape: the
   `basic_string<CharT>::{append,insert,replace,assign}` delegating
   overloads for `wchar_t`/`char8_t`/`char16_t`/`char32_t` — exactly the
   four character types deduce's 8-case BuiltinType switch could not
   spell, so the receiver key bailed, `infer_type` answered null, and
   the picked candidate was `(const basic_string&, pos, n)` with the
   `const CharT*` implicitly converted and `pos = size` (an append that
   copies nothing, and on the prefix binary HANGS). `std::string` was
   never affected because `char` was in the switch. New pin
   `tree_interp/wstring_append_whole_string_overload` (42 fixed / TIMEOUT
   on the prefix binary / 42 clang). Evidence: 1405 unit dump+behavioural
   tests A/B'd under `CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all
   --dump-tree-ir`; 1329 byte-identical, the 76 differing all carrying
   only that shape (stdout re-captured stream-separated and every hunk
   attributed to a `basic_string<…>` member); `[key-miss]` 4121 → 4121,
   distinct-key sum 27592 → 27592, `keys.in` 403 → 403, no exit code
   moved; unit 1964/0/2, std vector+map+string+functional+chrono 143/0;
   `self-interp-tu.sh` on `parser/driver.cpp`, `semantics/lookup.cpp`,
   `ir/lower_type.cpp` +0 −0 Placeholders. No golden re-blessed.
   Details: `run/local/1049-a3-appendix.md`.
   **A4 is DONE** (2026-08-30): `Defaults::Fill` landed in the engine's
   TemplateId leg beside `Strip`, and all SIX fill/strip copies are
   three-line wrappers on `canonical::spell` under four new presets
   (`scope_walk_fill()`, `scope_walk_strip()`, `lookup_fill()`,
   `ir_fill(hook)`, `ir_strip()`). The finding is that the copies did
   NOT agree — on where the policy acts, on what an incompletable
   parameter list does, on how the primary behind a head is found, on
   whether the head is spelled or emitted verbatim, on `Strip`'s
   predicate, and on whether a QualifiedName is peeled as a whole or
   walked component by component. Every one of those is now an explicit
   `Contract` datum (`DefaultsAt`, `FillGap`, `Fallback`, `FillHead`,
   `head_verbatim` + `Path::LeafHeads`, `strip_filled_set`,
   `fill_strips_nested`, `qualified_name_per_component`), documented at
   the field and deliberately NOT reconciled: fill/strip decide which
   registry key is PROBED, so a reconciled key is a moved lookup. The
   claim is byte-identity and it is measured — 1412 A/B captures under
   `CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`
   (stdout+stderr+exit) over
   `tests/unit/{instantiations,instance_symbols,symbols,tree_ir}`, ALL
   `tree_interp`, both spellers probes and `1024-key3.cpp`: **0 diffs**,
   no golden re-blessed, unit unchanged (1967/0/2). Round 2 (review REJECT)
   fixed one moved key — the STRIP wrapper entered the engine at
   `Pos::Head` where its copy's non-TemplateId leg used `Pos::Arg`,
   dropping the #989 namespace prefix — and added two more data,
   `Contract::Reach` (the policy must NOT ride through declarator
   wrappers or the alias peel, where every copy bailed to the plain
   speller: 7630 measured divergent spellings over 25 corpus files) and
   `Contract::TruncatedLeaf` (verbatim per #405 vs re-spelled through the
   NameRef leg per overload's fill). All six wrappers' entry positions
   are audited against their originals.
   `template_decl_of_head` is deleted. LOC is a WASH — 317 non-comment
   lines added, 317 removed, +243 of comment — because the seven
   disagreements had to be paid for as engine legs and field
   documentation; the net −900 the wave projected does not come from
   this step, and expecting it from A6/A8 should be re-costed. Details:
   `run/local/1049-a4-appendix.md`.
   **Follow-up (A9, from the A4 review):** nine data is past where
   "one recursion with data" describes it — one recursion plus a policy
   space no test covers, six of whose axes preserve a spelling nothing
   demonstrably needs. The next step DELETES data, not adds them, starting
   with `Reach` (latent BY MEASUREMENT: 7 630 divergent spellings over 25
   corpus files, 0 output diffs either way): flip it to `Everywhere`,
   re-run the 1412-capture A/B and the ladder, and retire the axis on
   evidence; then `qualified_name_per_component` + `fill_strips_nested`
   (one copy's habit, `chrono::seconds` spelled two ways). Each retirement
   is a key-policy change — ladder-gated, Fable/owner call.
   **A5 is DONE** (2026-08-29), out of order — it is a pure hoist that
   depends on neither A2 nor A4. `canonical::spell_template_id` +
   `template_id_head_leaf` + `spell_head_verbatim` (canonical_name.h)
   replace the five hand-rolled `bare head + '<' + args + '>'` frames at
   `lookup.cpp:307`/`:363`, `resolver.cpp:465`, `overload.cpp:531`/
   `:4895`. The helper takes its head and arg spellers as function
   pointers rather than a `Contract`, deliberately: three of the frames
   are on the registry-key contract and two on the scope-walk one, and
   merging those is A2's job — so each frame's contract is now VISIBLE
   in what it passes instead of inherited from a default argument. That
   includes the `overload.cpp:521` asymmetry (its args spell with
   `allow_ns_prefix=false` while its own sibling ten lines up uses
   `true`): preserved byte-for-byte, now explicit and commented as the
   latent #1040 shape for A2 to decide. Also fixed: the four sites the
   A7 report found discarding `spell_tid_canonical`'s bool and probing
   the registry with the truncated text a failed spell leaves behind
   (`overload.cpp:5288 :5312 :5539 :5578`) — a truncated key can only
   MISS, so this deletes a wasted probe and a bogus `[key-miss] asked=`,
   never a hit.
5. ~~**B2** (`OwnedValue`/`SlotPolicy`, byte-identical)~~ **(done)**, ~~**B3**
   (element/field bypasses)~~ **(done)**, **B6** (new-expr / mem-init
   fallback) **PARTIAL**, ~~**B4** (return object)~~ **(done)**, ~~**B5**
   (declared object)~~ **(done)**, ~~**B7** (one lifetime authority)~~
   **(done)**, then B8 (close the door).
   **B7 is DONE** (2026-08-30, Fable, on B5): `FullExprFrame` /
   `SpanFrame` are the one lifetime authority (five mechanisms → one
   frame with `FrameKind` + `SlotPolicy`); `mint_temp` takes the policy,
   `register_with_frame` is the one registration; the `return` operand,
   every mem-initializer (#1001) and the `__il_arr` backing array (#1002)
   have frames they never had. Byte-identical for the migration, three
   behaviour fixes after it; #1144 filed for the std allocator model the
   #1002 fix exposed. Detail in `consolidation/ownership.md` step 7.
   **B5 is DONE** (2026-08-30, Fable, on B4): `own_declared_object` =
   `own_into(.., VarDeclInit, ElidedInto, into = v)`; the four copy-init
   legs (#469 / CB-126 / CB-188 / CB-187) and the #1000 + #662 tail legs
   of `lower_var_decl` are gone; a retargeted prvalue and a
   copy-constructed glvalue are ONE IR form (`VarDecl v (Construct …)`).
   Two traits name what the legs did silently: `materialize_bitwise =
   false` and `decline_unconstructible = true` (#1127's closure, B8 flips
   it). Census `VarDeclInit bad 238 → 200, funnel-issued 0 → 584`; two
   behaviour fixes (`B b = d;` copies through the ctor; `S b{S(1)}`
   lowers once). Detail in `consolidation/ownership.md` step 5.
   **B4 is DONE** (2026-08-30, base 56d497e0, Fable): the return object is
   `own_into(.., ConsumerKind::ReturnValue, SlotPolicy::ElidedInto, cat)`;
   `lower_return`'s 338-line table (the #475 / #460 / #1011 / #1000 / #469
   legs) is gone, NRVO and the conditional elision are two `OwnTraits`
   rows, and [class.copy.elision]/3 is the design's clause (e) —
   `InitCategory`, computed once by `return_operand_category` and passed
   in. Census `ReturnValue bad 904 → 6, funnel-issued 0 → 1194` over the
   114-file corpus; closes #1019 and #1123, and fixes #648 at a return
   (`return std::move(const_local)` copied by reading the operand AST);
   entered on the `Yes` half only (C5's rule). Detail in
   `consolidation/ownership.md` step 4 and run/local/1050-b4-appendix.md.

   **B6 is PARTIAL** (2026-08-30): the `AssignRhs` / `NewInit` `OwnTraits`
   rows + the `own_new_init` / `own_assign_rhs` adapters exist, the two
   AGGREGATE `New` 2/5 sites and the mem-initializer FALLBACK are on the
   funnel (`AssignRhs bad 1435 → 1427`, `funnel-issued 58 → 66` over the
   107-file B6 corpus; every other row flat; Placeholder count flat on all
   four self-interp TUs). The three slots that did NOT move each have a
   root cause outside B6 and are written up in ownership.md §Migration 6:
   an INSTANTIATED closure class gets no synthesized copy/move ctor and no
   dtor at all (blocks the implicit-copy `New` sites — `std::thread`'s
   `new decltype(closure)(closure)`); the ASSIGNMENT slot needs the funnel
   to be able to copy-ASSIGN, not only construct (routing it deep-copied a
   field C++ copies bitwise — clang-verified — and trapped 12 unit tests),
   which is B7; and 1207 of the 1427 remaining `AssignRhs bad` are the
   memberwise ctor bodies' whole-object bitwise SEED, a mechanism B8 must
   exempt or replace, not a bypass to close.

   **B3 is DONE** (2026-08-29, 5ac461dd, round 2): the last element/field
   bypasses are on the funnel — `own_class_prvalue` (4th entry, the
   [dcl.init.list]/3.2 whole-object copy), `emit_il_backing_elem` + its
   namespace twin, `build_global_il_object`, `build_global_list_init_
   element`, `emit_unsupplied_sibling_nsdmi` — and the funnel keeps the
   value category across `peel_forwarded_addrof` (round 1 lost the `&&`:
   `T{std::move(lref)}` copied; the fix also closed #1074's by-value-param
   copy). The night's bypass issues landed the same way, one commit each:
   #1042 (`own_converted_aggregate_element`), #1046 (array variables),
   #1047 (array-new + `new_array_init_count`), #1045 (closure captures),
   #1048 (structured binding), #1039 (base slot from scalars), #1057
   (class→class converting element), #1054 (array MEMBER mem-init arm),
   #1053 (out-of-line `= default` bodies). Census after B3 over the 81
   ownership tests: `Call`/`AggregateElement`/`NewInit` 0 bad,
   `ReturnValue bad 52 → 48` (B4's table), `VarDeclInit`/`AssignRhs` = B5/B6.
   Selector side (#1062 #1071 #1069 #1086 #1091): `ConvInit{Copy,Direct}`
   threaded through `convert_arg_via_ctor`, `build_class_ctor_call_block`,
   `apply_user_conversion`; the #1062 explicit-ctor REPORT from the
   argument route was withdrawn for a day (#1089, #1095: cpplet's own src/
   was refused) — both refusals were the report telling the truth about a
   wrong pick UPSTREAM (the callsite-binding pass memoising a blind
   `operator+=` pick; a declared-only cross-TU ctor sending a var-decl into
   the aggregate route, whose positional field assignment reached the
   report with the wrong target class). Both fixed on 2026-08-29
   (a4d09141, 48433187); the report is re-armed by #1107 with the fully
   armed self-interp sweep 198/198 under it.

   **B2 is DONE** (2026-08-28, base 27e5b59e): `ConsumerKind` /
   `SlotPolicy` / `OwnDecision` / `OwnedValue` are in lower_internal.h and
   `Lowerer::own_into` is the one classify → elide/copy/move → register
   body. `init_by_value_param`, `own_aggregate_element` and
   `own_conditional_arm` are four-line adapters that differ only in their
   `ConsumerKind`, their `SlotPolicy` and which accessor they ask for —
   `as_address` / `as_value` / `release`, so #1004's address-vs-value split
   is an accessor rather than a fourth code path. `ConsumerKind` is ONE
   enum shared with the B1 census, which is why B3-B6 will name the census
   rows they close (`AggregateElement`, `AssignRhs`, `VarDeclInit`,
   `ReturnValue`, `NewInit`) from the funnel side. Only two per-consumer
   bits survived as data (`OwnTraits`): the derived→base narrowing
   (#475/#1013) and whether a forwarded `&` is peeled before or after the
   by-address gate — the two places the three legs really did disagree on
   order, visible in the node a DECLINED value passes through. Byte-
   identical: `--dump-tree-ir` over all 15 `tree_ir` + 1247 `tree_interp` +
   116 `tests/std/{memory,vector,string}` programs, 0 diffs; unit
   1887/0/2, unchanged; no golden moved. The census gained the arm §2 B
   asks for — `own_into` stamps `Variable::owned_by_funnel` and
   `verify_by_value_args` prints `funnel-issued=N` per kind BESIDE the
   `checked=`/`bad=` rows (which stay byte-identical, so the B1 table
   above remains the baseline). "funnel-issued == checked for every kind"
   is what B3-B7 buy; B8's "bad = 0" is the same claim from the other
   side.
6. **C2** (stop minting half-types — Fable-only), ~~C3 (top producers)~~ **(done: #997 7b0c2f9b, #1036 19b0c2ad — the identity-mapping gate, −130 ladder Placeholders, #1032 50618593; the remaining `.begin/.end` cluster is #1066 = C4, the `current` cluster #1067)**, **C4**
   (dependent-key hygiene — Fable-only), C5 (the 51 consumers, per file),
   C6 (promote the census to a check before `lower_to_ir`).
7. D7 (alias dedup reconciliation — Fable-only), ~~A8 policy one-liners
   (#1025 #1026 #1021 #1029 #1030)~~ **(done, night 2026-08-29/30)**: #1029
   a1b3d581 (two alias-peel gaps in the engine), #1030 b0104236 (not an
   alias leg — the instantiator's default-arg fill vs a short pattern;
   residual #1131), #1021 de53f74c (already closed by #989's landed commit,
   pinned), #1025 5be756ee (the `std` limit by scope IDENTITY — #1029 had
   doubled the name test), #1026 d25c53e4 (TU-local classes carry `$tu<N>::`
   under `--program`, five stacked mechanisms; residuals #1136 #1137).
   What A remains: A6 (Fable-only, owner call on #1037) and **A9** (delete
   the A4 data, `Reach` first — see the A4 paragraph).

Dependencies: B1 and C0 both touch `ByValVerifier` (lower_byval.cpp) — one
agent or sequential; A2 before A3 before A4 (each changes what the next's
byte-identity check compares against); C5's lower_byval part is B's funnel
— land C1 first; B8 after B1–B7; C6 after C2–C5.

## 4. Gates and measures (before / after every step)

- `./cpplet-test --suite tests/unit` (baseline 1867/0/2 at e1de0c1b) and the
  FULL std (862/0/1) on the server gate — the full std caught what picked
  tests missed twice this week.
- `tools/self-interp-ladder.sh` after every key-spelling or ownership step:
  rc, total, `placeholder-census.sh` by reason (baseline 911 / 65 988 / 608;
  watch `member is not a data field`, `allocator_traits<…>::construct`,
  `(Reference ?).begin/.end`, `subscript: base has no type`, `compound-
  assign`, `argument has no type`). A rise in an EXISTING reason is a hold;
  a rise only in the loud reasons (`argument has no type`, `no callable
  copy`) is the intended silent→loud conversion.
- Rungs: p1–p7 = 42, `parser` = 42, `scopes` at mechanism 4 (#1041) — must
  not regress to an earlier mechanism.
- `CPPLET_DBG_OWNERSHIP=1` per ConsumerKind (expect it to go non-zero the
  moment C removes the `!param->type` skip — a disclosure, measured before);
  `CPPLET_DBG_UNTYPED=1` exempt/non-exempt; `[inst-add]` distinct keys on
  `run/local/consolidation/spellers-probes/keys.in` (449 today) and ONE
  `vector<…>` key on `run/local/1024-key3.cpp`.
- Goldens: 57 dump goldens contain a `<`; A3/A6/B4/B5/B7 will move some —
  bless per step and read every diff (house rule).

## 5. Size

A ≈ 37–41 agent-hours (≈ 16 Fable-only), net ≈ −900 LOC. B ≈ 38–54 (3 steps
Fable-only), ≈ 2 100 LOC touched, ~70 sites. C ≈ 46 (2 steps Fable-only),
≈ 270 new + 350 touched, 64 sites. D ≈ 6–8, net negative. Total ≈ 130–150
agent-hours: roughly four night runs of delegable steps plus four day
sessions for the Fable-only ones, if the gates stay green.
