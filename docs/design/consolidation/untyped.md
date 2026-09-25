# Family C — untyped values flowing silently through lowering

Probes in `run/local/consolidation/untyped-probes/` (4 src/ TUs,
`--dump-tree-ir -I std -I src`, binary at 57424578). Over the 4 dumps: **968
Placeholders, 474 (49%) with an untyped-family reason**, and **1120
`(Reference ?)` + 395 `(Pointer ?)`** half-typed declarations — the SILENT
half is bigger than the loud half (`(Struct ?)`/`(Array ?)`: 0). Silent, not
fatal, because `ir::Value` (src/ir/ir.h:151) is a self-describing `variant`:
untyped scalars still run. The type only decides class-vs-scalar — copy/move,
member lookup, operator selection, destructor scheduling — so an untyped
operand yields a wrong-but-running program exactly there.

## Inventory

**How enumerated.** Producers: all 38 `return nullptr` exits of
src/ir/lower_type.cpp (read individually); all 99 arena-constructor call sites
outside ir.cpp (`pointer_to|reference_to|array_of|struct_of`); 103 `return
nullptr` in deduce.cpp; 22 `return false` in resolve_auto.cpp; plus the
issue-named producers. Consumers: `grep -rn -- '->type\b' src/ir/*.cpp
src/ir/*.h` = **1123 reads, 422 null-tolerant**, of which **51** decide
class-vs-non-class (`TypeKind::Struct` same or next line — lower_stmt 25,
lower_call 8, lower_operators 5, lower_class_init 4, lower_collect 4,
lower_expr 3): the consumer set proper. `grep -rn 'placeholder(' src/ir/*.cpp`
= 107 emission sites, 30 reasons naming a missing type. All 38+51+107 are
classified below, not sampled.

### Producers

| site | role | contract today | deviation |
|---|---|---|---|
| lower_type.cpp:261 `PointerType`, :321 `ReferenceType` | AST type → IR type | `a.pointer_to(lower_type(child))` / `a.reference_to(lower_type(child), …)`, **no null check** | mint `(Pointer ?)` / `(Reference ?)` — the 1515-site majority producer |
| lower_type.cpp:331 `ArrayType`, :269/:277 `FunctionType` | same | `if (!elem) return nullptr;` | propagates the null — **the two above disagree with it** |
| ir.cpp:62/73/99/113 `TypeArena` | interning | accepts a `nullptr` inner type and interns a half-type | no guard; any of the 99 callers can mint one |
| semantics/deduce.cpp:1688 `infer_type` | AST-level inference | 103 `return nullptr` exits; 56 call sites in 20 files | #1000, #1032 — a gap is indistinguishable from "not a type" |
| semantics/resolve_auto.cpp:365/366/373/408 | `auto` deduction | 22 `return false` = leave un-deduced; :404 says *"so downstream lowering surfaces a clean diagnostic"* | **the contract it assumes does not exist** |
| semantics/bind_capture_types.cpp:156 `pin_local_type_names` | capture-field types | re-pins function-local + class-scope names only | #1031, #997 — anything else stays `(Reference ?)` |
| semantics/instantiate.cpp `request_key_is_dependent` | #854 dependent-key rule — asked at the six request ROOTS and ASSERTED at `materialize_one` since #1201 (SCOPE 2 retired) | closed: a dependent key is never filed | `min<T>`, `array<T,…>` bodies still reach IR with `(Reference ?)` params (#991 #992 #1027) |
| ~~ir/lower_collect.cpp:343~~ → semantics/instantiate.cpp `mapping_is_identity` | class/field collection | ~~dependent array extent stays untyped~~ | #1036 CLOSED — the extent was never the producer: the `elems` cluster lived entirely in the **identity** instance `array<T, N>` (mapping `T -> T`, `N -> N`, filed from `to_array`'s `array<remove_cv_t<T>, N> out{}` once the alias reduced to a bare `T`). Its members are dependent by construction, so `(Field elems ?)` and 11 `subscript: base has no type: elems` + 17 `ambiguous or unresolved name: N` were unavoidable downstream. Refusing the no-op mapping in `materialize_one` — the degenerate member of #854's SCOPE 2, which still admits `U -> T` — removes it at the source. |

### Consumers — LOUD today (6)

lower_byval.cpp:274 / :464 (by-value class param, aggregate element — via
`arg_type_unusable` :239 + `untyped_arg_reason` :245, the #1023 prototype);
lower_call.cpp:3218 `member-call on non-class type: (Reference ?).begin` (218
sites / 4 TUs); lower_operators.cpp:1949 `member-access …` (94), :2302
`subscript: base has no type: elems` (75), :794 `compound-assign: child didn't
lower` (64) — **LHS only, `rhs->type` at :797 is unchecked**. The two helpers
are `static` in lower_byval.cpp's anonymous namespace, so the other five
hand-roll their own null test: §4's "one predicate, N copies" again.

### Consumers — SILENT today (the debt)

| site | position | what a null type does |
|---|---|---|
| lower_internal.h:2220 `to_rvalue` (111 call sites) | universal value read | copies the null type onto the `LValueToRValue` wrap → a **bitwise image** (#1018 → #1023) |
| lower_operators.cpp:1120 | binary operator | no `target` ⇒ builtin `BinaryOp`; null `lt`/`rt` read as "not a pointer" ⇒ arithmetic (#1008) |
| lower_operators.cpp:1806 `Lowerer::class_of` | central class predicate | `if (!expr.type) return nullptr` — **conflates "provably not a class" with "unknown"**; 7 callers |
| lower_stmt.cpp:4464, :2744 `emit_local_dtor_call` | scope-exit ownership | untyped local is **not registered for its destructor**, and the dtor call returns `nullptr` |
| lower_stmt.cpp:1797/1817/1963/1978/1999/2032/2097 | return copy/elision | 7 `ret_t && …Struct` guards; null ⇒ scalar return path |
| lower_internal.h:2199 `promote_integral_if_needed` | conversion | `if (!expr->type) return expr;` — no Convert, payload verbatim |
| lower_stmt ×25, lower_call ×8, lower_class_init ×4, lower_collect ×4, lower_expr ×3 | init / ctor / member / aggregate | the `X->type && X->type->kind == TypeKind::Struct` idiom: null ⇒ non-class arm |
| lower_byval.cpp:542 | the DBG_OWNERSHIP census itself | `if (!param->type) return;` — **the census skips untyped params**, which is why #1018 was invisible to it |

## Evidence

Closed, each an instance: **#1023** (the only consumer made loud so far),
**#1031** (capture of a nested-class ref param untyped), **#1024**/**#1027**
(decoy / dependent-key instance ⇒ untyped range-for var ⇒ #1018's freed
children), **#1000** (`infer_type` gap on TernaryExpr), **#854**, **#1004**,
**#977/#965**, **#1036** (the identity instance `array<T, N>`: −64
Placeholders and −216 non-exempt untyped operands on the interp_ops.cpp
probe alone). Open: **#1008** (lower_operators.cpp:1120, builtin `Eq` on
class values), **#1032** (`(Local pos ?)`),
**#997** (`auto&` through a nested alias / dependent base), **#991**,
**#992**; **#877** (`stderr`/varargs) is a false-positive source, not a bug of
this family. Whole-program footprint in the 911-Placeholder ladder at
9200749b: the 55 `(Reference ?).begin/.end`, 31 `compound-assign`, 44 `member
is not a data field` rows.

## Target design

One header, `src/ir/require_typed.h`, owning the predicate AND the reason
spelling, plus one census counting what it lets through. The predicate turns
THREE-valued so "unknown" can no longer fold into "not a class" — that fold is
the entire debt, and a `Class*` return cannot express it. `require_typed`
hands back the Placeholder to emit: a consumer's migration is two lines.

```cpp
namespace ir::detail {
enum class TypePos { ByValueClassParam, AggregateElement, MemberCall,
                     MemberAccess, Subscript, BinaryOperand, AssignOperand,
                     InitCopy, ReturnCopy, Conversion, ScopeExitOwner };
enum class ClassAnswer { No, Yes, Unknown };     // Unknown is the point
struct ClassOf { ClassAnswer a; Class* cls; };
ClassOf class_of_operand(const IrNode&);         // replaces Lowerer::class_of
IrNodePtr require_typed(Lowerer&, const IrNode&, TypePos,
                        std::string_view what, const Node& src);  // null => ok
bool pos_exempt(const IrNode&, TypePos);         // the false-positive list
void Lowerer::verify_typed_operands();           // CPPLET_DBG_UNTYPED=1
}
```

Behaviour preserved, as parameters not copies: *(a)* lower_byval.cpp:281's
"conversion declined" row — a KNOWN type that is simply not `cls` keeps
`to_rvalue`, only a MISSING type is a Placeholder: `ClassAnswer::No` vs
`Unknown`, not a null test. *(b)* the scalar pseudo-destructor exemption at
lower_call.cpp:3209 becomes `pos_exempt(MemberCall)`, not a branch copied into
every caller. *(c)* `peel_lvalue_to_rvalue`'s restamp guard
(lower_internal.h:2275): an `LValueToRValue` whose type deliberately differs
from its operand's is not a defect. *(d)* `promote_integral_if_needed`'s
null-target early-out stays a no-op. *(e)* dependent-key bodies keep lowering,
counted in a separate bucket, never diagnosed.

Legitimate "unknown but harmless" positions `pos_exempt` must encode: **(1)**
uninstantiated primaries and dependent-key instance bodies — **334 of 360**
`?`-declaring functions in driver.ir (93%: `min<T>`, `array<T,…>`,
`basic_fixed_string<CharT,…>`), so without this gate the census is 93% noise;
**(2)** the `va_list` C stubs (#877); **(3)** discarded-value expression
statements and `(void)e`; **(4)** unevaluated operands (`sizeof`, `decltype`,
`noexcept`, `requires`); **(5)** a node already under a Placeholder; **(6)**
an all-literal operand pair — no class reachable, builtin op right regardless. The
census's own buckets since the C6 knob add two sink-derived ones:
`after-error` (the TU's sink already holds an error, c6knob2) and
`deferred-error` (the body's deferred lowering diagnostic is still pending
after the flush — an unreached instance member, [temp.inst]/3; c8 r3 #1735).

## Migration

0. **Census only** — `verify_typed_operands()` beside `verify_by_value_args()`
   (lower_internal.h:332), env-gated `CPPLET_DBG_UNTYPED=1`, no behaviour
   change. Pins: unit unchanged. Baseline: the 4 probe TUs + a ladder.
   **Reading a per-site line** (`[untyped] <fn> @L:C: <pos>: `<expr>` has
   no type|a half type (node kind N)`): `N` is the operand's **`IrKind`**
   (src/ir/ir.h), NOT the AST `NodeKind` — the census walks the lowered
   Tree IR. The values that recur: 6 = `VarRef`, 11 = `Call`, 21 =
   `LValueToRValue`, 22 = `BinaryOp`, 23 = `UnaryOp`, 25 = `Ternary`;
   count from `IntConst` = 0 in the enum for any other (#1476 part 3).
1. **Lift the funnel** — DONE (C1). `arg_type_unusable`/`untyped_arg_reason`
   left lower_byval.cpp's anonymous namespace for `src/ir/require_typed.{h,cpp}`
   as `type_unusable` / `untyped_reason` / `require_typed(lo, operand, pos,
   what, cls, src)` (null return = usable, non-null = the Placeholder to
   return); `init_by_value_param`, `own_aggregate_element` and — as of
   #1044 — `own_conditional_arm` are its three callers. `TypePos` is now
   ONE enum shared with the C0 census, extended with the three funnel
   positions (`ByValueParam`, `AggregateElement`, `ConditionalArm`), and
   `verify_typed_operands` prints a `require_typed refused <pos> = N` row
   so operands a funnel already caught stay visible (a Placeholder is
   skipped by the census walk). `Lowerer::class_of` is GONE, replaced by
   the free `class_of_operand` returning `ClassOf{ClassAnswer, Class*}`;
   its five callers (lower_operators.cpp ×4, lower_call.cpp ×1) spell the
   old fold out loud as `.class_or_null_folding_unknown()`, so grepping
   that name is the exact list step 5 has left. `class_of_operand` also
   answers `Unknown` for a half-type (`(Pointer ?)`) and for a `Struct`
   with no `class_def`, both of which the old member read as "not a
   class". No behaviour change: unit 1868/0/2, tests/std/{memory,vector}
   green, no golden moved, and the `CPPLET_DBG_UNTYPED` /
   `CPPLET_DBG_OWNERSHIP` totals over the 9 probes are byte-identical
   before and after.

   1a. **#1044, the third funnel** (landed with C1). The guard alone was
   NOT enough: `own_conditional_arm`'s target came from the arm's own
   type, so an untyped arm left it null and the funnel returned at its
   first line — the operand it was meant to refuse was never shown to it.
   lower_expr.cpp now takes the composite from the OTHER arm
   ([expr.cond]/4) when this one has no type, which is the reachability
   half of the fix. Tests: `tree_ir/conditional_arm_untyped_value`,
   `tree_interp/conditional_arm_untyped_diagnosed`.
2. **Stop minting half-types** — MEASURED 2026-09-08 and REPLANNED in #1283: returning null from the two arms turns a declared REFERENCE whose pointee did not lower into a by-value COPY (`AddrOf` → `LValueToRValue`), silently — three tree_interp tests regress; the step is now: fix the three type gaps, make the four declaration routes refuse a null-typed reference LOUDLY, then null the arms, then assert in the arena. C2a (84739f3c) landed the per-request census `[untyped] arena half-types minted: pointer=N reference=N array=N`. Original text: lower_type.cpp:261 and :321 return nullptr
   on a null inner, like :331 already does; assert in `TypeArena`. Turns
   ~1500 half-types per TU into honest nulls the 6 loud consumers report.
   Pins: full std + ladder + both rungs. Goldens: `tree_ir` (reason tails
   `(Reference ?)` → `<untyped>`), possibly `tree_interp`. **Fable-only**:
   some sites may rely today on the half-type surviving.
3. **Top 3 producers** — #1036, #997, #1032; they own the named clusters
   (`elems` subscript, 55 `.begin/.end`, `(Local pos ?)`). One issue/commit.
4. **Dependent-key hygiene** — #991 #992, extending #854's gate past
   `materialize_one`, plus a `Function::key_is_dependent` stamp for the
   census bucket. Removes 93% of the noise. **Fable-only** (key changes are
   whole-program regressions — #1040; re-ladder after each).

   The **instrument half landed first** (#1179), because the fix half
   cannot be judged without it. `Instance::key_is_dependent` is decided
   ONCE at `materialize_one` — `mapping_key_is_dependent`, the gate's own
   traversal one notch wider: the gate refuses a mapping only when an
   argument is neither concrete nor a bare renaming, while the stamp asks
   whether the argument is concrete AFTER peeling a class-scope alias of
   the PRIMARY (`array<T, N>`'s `using iterator = T*;`, #991), which the
   gate must NOT do (run/local/b4/c4-notes.md: peeling inside the gate
   costs cb74, search_searcher and move_iterator_spaceship the byproduct
   instances they need). So the stamp is a strict superset of the gate's
   reject and there is no second notion of "dependent".
   `stamp_dependent_key_bodies` (lower_byval.cpp) carries it to every
   `ir::Function` of a stamped instance — by `ast_back` identity, and via
   `owning_class` for a class instance's synthesised members — and
   `--dump-tree-ir` prints it as one ` dependent-key` token on the
   `(Function` header. Measurement only; the IR is byte-identical
   otherwise (A/B over tree_ir + tree_interp + std/{vector,string,
   iterator,memory}: 1566 files, 0 diffs beyond the token).
   **History since #1201 (2026-09-06):** with SCOPE 2 of the #854 gate
   retired, the stamp read 0 over every corpus (0 disagreements with
   the gate's predicate over 2 987 unit + std inputs), so
   `Instance::key_is_dependent`, `Function::key_is_dependent`,
   `stamp_dependent_key_bodies`, `mapping_key_is_dependent` and the
   ` dependent-key` token were DELETED; the paragraph above describes
   what they measured while they existed. The census's exemption is
   now the uninstantiated-primary body scan alone
   (`Exempt::PrimaryBody`, lower_byval.cpp), and `dependent` in the
   #1179 pair reads 0 by construction — a dependent key reaching
   `materialize_one` is an internal invariant violation.

   Every instrument now reports `placeholders=N concrete=A dependent=B`
   from ONE code path (`placeholder-census.sh --counts`, called by
   `self-interp-ladder.sh` and `self-interp-tu.sh`): `concrete` is the
   debt and must not get worse, `dependent` is the decoy noise and may
   only fall. The census's own exemption reads the stamp instead of the
   `tree_has_dependent_name_ref` proxy — the hole this file records at
   step C5 above. The proxy is KEPT alongside it, ORed, because a
   template PRIMARY has no key at all and only the body scan can see it.
5. **Make the 51 consumers loud** — one commit per file: lower_byval (done) →
   lower_call (done) → lower_operators (done) → lower_stmt →
   lower_class_init / lower_collect (done).
   Gate per commit: unit + that kind + full std + `parser` /
   `scopes` rungs + ladder delta. lower_stmt (25 sites) is the big one.

   **lower_call.cpp — 3 of its 8+ sites armed.** The survey (site table in
   run/local/1051-c5-call-appendix.md) split the file's `X->type && …Struct`
   idioms three ways. Most are *type-side* — `pointee` / `elem` / `param_t`
   from `lower_type` or a declaration, already null-checked one line up, and
   an operand funnel has nothing to say about them. Most of the rest are the
   **callable-object dispatch ladder** (:1933 :2001 :2072 :3578 :3746 and the
   `find_method` legs around them): an untyped receiver only means "this
   reading does not apply", and every one of them bottoms out at
   `placeholder(n, "call callee shape not yet lowered")` — already loud, no
   fold to split. Three sites did decide WRONGLY on a missing type and are
   now `require_typed` exits:
   - the `is_dtor_call` no-op (`lower_call_expr`, member-call leg): the
     [expr.call]/5 pseudo-destructor answer requires a KNOWN scalar receiver;
     an untyped one silently destroyed nothing. `TypePos::MemberBase`.
     (This is the `pos_exempt(MemberCall)` the "Target design" section
     names — spelled as "`require_typed` answers null for a known type",
     which needs no second predicate.)
   - the builtin functional cast's two type-MINTING legs (`int(e)`): the
     reference leg's `LValueToRValue` stamp and the final restamp both hand
     the destination type to an operand that never had one, which is how a
     class value became an `int`-stamped struct payload the interpreter
     flattens to 0 — the failure #1069's comment describes.
     `TypePos::ConvertOperand`.
   - the CPO leg (callee `NameRef` pinned to some `Cls::operator()`): with
     the receiver variable in scope but untyped, the fall-through emitted a
     `Call` with NO `this` child and `lower_call_args` then filled the
     receiver slot with the first user argument. `TypePos::MemberBase`.
     Armed on inspection; no corpus shape reaches it (the repros tried
     bottom out earlier at "call target unresolved").

   Measured: the `--dump-tree-ir` of the 9 `tools/self-interp/probes` and of
   the 4 census TUs is **byte-identical** before and after, so no producer
   debt in cpplet's own source reaches these three, the ladder cannot move,
   and both census tables (`CPPLET_DBG_UNTYPED`, `CPPLET_DBG_OWNERSHIP`) are
   unchanged. The arms are pinned by constructed repros instead:
   `tree_interp/pseudo_dtor_untyped_receiver_diagnosed`,
   `tree_interp/functional_cast_untyped_operand_diagnosed` (both returned a
   silently WRONG value before), and `tree_ir/pseudo_dtor_untyped_receiver`,
   which also pins that a genuine `q->~I()` on an `int*` keeps its no-op.

   **lower_operators (file 2)** — the site table is
   run/local/1051-c5-ops-appendix.md. Three sites armed on the `Unknown`
   half (`require_typed_operand` → `TypePos::MemberBase`): the receiver of
   a member `operator@` and of both `operator[]` paths, where an
   unclassifiable receiver silently skipped `mark_virtual_operator_call`
   and static-dispatched a virtual operator. They fire **zero** times over
   the 13-TU probe corpus — a resolved `target` / `method` implies a typed
   receiver today — so they are a guard, not a reduction, and the
   `CPPLET_DBG_UNTYPED` totals are byte-identical before and after.

   The two sites that DO carry the debt could not be armed on `Unknown`,
   and this is the step's main finding: the debt is upstream, in the
   producers. Arming lower_operators.cpp:1120 (the built-in binary
   operator) at `TypePos::BinaryOperand` turns **16** unit tests that run
   CORRECTLY today into traps, and arming the compound-assignment RHS
   turns one more (`tree_interp/template_for_tuple`, whose `template for
   (auto x : p)` loop variable has no type). Every one is a call whose
   return type never resolved or a variable whose own type did not — the
   #997 / #1032 cluster. Those two sites are armed on the **`ClassAnswer::
   Yes`** half instead — and that arm is PARKED (`kArmBuiltinOpOnClassOperand = false`, #1120): the full std gate and the reviewer showed it trapping four VALID chrono / typeinfo programs that ran right by luck, each a producer that never found the user operator, and the compound-assign half fires BEFORE #619's conversion attempt (a class with `operator int()` has a built-in `+=` candidate); it flips on when #1120's list is fixed, which is #1008 in full: past #619's conversion
   attempt a class operand has no built-in candidate at all, and both
   operators were lowering to a payload-wise `BinaryOp` over struct
   Values. That arm cost `tree_interp/iostream_cout_basic` (its golden was
   pinning a LOST `std::cout << std::endl`) and
   `tree_interp/cb152_decltype_call_expr_in_template` (`invoke_result<Fi>
   ::type` folds to `Fi`, so the test passed by comparing struct
   payloads) — both verified wrong against clang and skipped with the
   mechanism written out. So `Unknown` on this file's remaining sites is
   gated on step 3, not on step 5.

   **lower_stmt.cpp — 1 of its 57 `TypeKind::Struct` reads armed** (a second was prototyped and is deliberately NOT landed, below). The
   full site table is in `run/local/1051-c5-stmt-appendix.md`; the
   inventory's "25 sites" turned out to be two DECISIONS with many legs
   each, so arming the legs individually would have reported one object
   up to seventeen times.
   - `lower_return`'s by-value leg: the seven `ret_t && …Struct` guards
     (#475 slice, #460 NRVO stamp, `Construct` stamp, #1011 ExprBlock
     stamp, #1000 conditional elision, #469 copy-ctor) are ONE decision
     — a null `ret_t` fails all seven at once and the operand falls to
     `to_rvalue`, handing the caller a bitwise image of a class object
     whose source still runs its scope-exit dtor. `TypePos::ReturnValue`,
     armed on `ClassAnswer::Yes`.
   - `lower_var_decl`'s generic-init tail: the seventeen `v_ptr->type &&
     …Struct` ctor/aggregate/conversion legs are a LADDER with one exit,
     and the scope-exit dtor registration twenty lines below reads the
     same `v_ptr->type`. So a declaration whose own type never lowered
     gets no constructor AND no destructor for a known class object.
     Prototyped at `TypePos::InitValue` on `ClassAnswer::Yes` plus
     `class_passed_by_address` and **NOT LANDED**: it traps the `parser`
     rung, which was green. `src/parser/driver.cpp:365` declares
     `auto local_windows = std::move(ctx.dirty_windows[ri]);` — a
     `pair<uint32_t,uint32_t>` vector element whose local never got a
     type. The bitwise image is CORRECT there (two scalars, nothing
     owned), so the debt is the producer, not this consumer. It stays
     folded until step 3 (#997/#1032) types those declarations.
   - NOT armed, and why it matters: `emit_local_dtor_call`'s
     `!local->type` early-out (the inventory's :2744/:4464) is
     **unreachable for a class** — every one of the 36 `block_locals_`
     registration sites is itself gated on `v_ptr->type` being `Struct`
     or `Array`, so an untyped local never enters the list. The missing
     dtor is decided at the registration, which is the second arm above.
   - Two gates a future attempt at that site needs, both learned here.
     The **dependent-key exemption has a hole**: the census's proxy
     `tree_has_dependent_name_ref(*fn->ast_back)` does not fire inside
     `subrange<<expr>, <expr>, …>::next`, because the injected-class-name
     `subrange` in `subrange r = *this;` is not a dependent `NameRef`.
     Step 4's `Function::key_is_dependent` stamp is the real gate, and it
     landed with #1179 — but as a MEASUREMENT bit only (and was retired
     again by #1201 once it read 0 everywhere), stamped after all
     bodies are lowered (`stamp_dependent_key_bodies`), so a lowering-time
     site still cannot read it and a C5 site that can see a dependent
     instance body still needs a second, independent condition. The second gate is the PRODUCER
     itself — `auto` deduced from a `unique_ptr`-returning call or from
     `std::move(subscript)` stays untyped in cpplet's own src/ (#1122),
     and only the `parser` rung saw it: neither suite nor census did, so a
     future attempt runs the rungs BEFORE claiming the site.

   Measured: unit 1969/0/2 against a 1967/0/2 baseline (+2 new tests, no
   verdict changed); `CPPLET_DBG_UNTYPED` over the 9 probes and the 4
   census TUs is byte-identical, and the `lower_stmt.cpp` TU keeps its
   158 Placeholders — the armed site does not occur in cpplet's own
   source, so this closes a gap rather than paying down a measured
   count, exactly as files 1 and 2 did. Tests:
   `tree_interp/return_untyped_ret_type_class_diagnosed` (prefix RAN it
   and answered 51 — the copy ctor never ran — clang rejects) and
   `tree_ir/return_untyped_ret_type_class`, which also pins that a known
   scalar return type keeps its #790 user conversion.

   **lower_class_init / lower_collect (file 4)** — site table in
   run/local/1051-c5-init-appendix.md. The inventory's "lower_class_init 4,
   lower_collect 4" does not survive re-verification: of the 37
   `X->type && …Struct` idioms in the two files, **33 are TYPE-side** (a
   declared field / base / parameter / global type, or a `lower_type`
   result the line above already null-checked) and lower_collect's
   collection passes hold NO operand-typed class decision at all — its
   `gv->type` / `cls->fields[i].type` / `f.type` reads are the
   DECLARATION, so a null there is producer debt one phase upstream, not
   a fold this consumer can split.

   Three sites armed, every one on the **`ClassAnswer::Yes`** half — the
   SLOT's class is known and it is the operand that has no type, which is
   the same shape the ownership funnel already refuses and NOT the
   `Unknown` arm file 2 had to park:
   - the two **base-subobject aggregate probes** — the prvalue route
     (`lower_class_construct_with_bases`) and the statement route
     (`emit_class_aggregate_assigns`). Both gate on `probe->type`, and a
     Placeholder has none, so the ownership funnel's OWN refusal was
     dropped on the floor and the value fell through to brace elision
     ([dcl.init.aggr]/15) — which lands it in the base's first MEMBER and
     shifts every later element by one subobject. The prvalue route's
     drop is total (`return nullptr` for a non-flat base hands the whole
     aggregate to the legacy own-members mapping). Armed at
     `TypePos::AggregateElement`: an existing Placeholder is PROPAGATED
     (no second census tally, one reason spelling) and an untyped value
     at a bitwise-copied base — where the funnel declines and had nothing
     to say — is refused. A typed non-class element is untouched, so the
     real elision shape `X{5}` still elides.
   - the **NSDMI generic fallback** (`lower_member_initializers`). Its
     four class-typed routes are selected on the slot's `field_cls`;
     when all four decline, `to_rvalue(lower_expr(...))` stored whatever
     came back into a Struct-shaped slot — the wrong-shape trap #680 and
     #1092 each closed for one initialiser FORM, reopened by a missing
     type instead of a missing route. `TypePos::InitValue`, and the
     Placeholder must be **HARD** (#1106): the `field_init_ir` store ten
     lines down deliberately drops a soft one and zero-fills (#466), so a
     soft refusal here would be the same silence in a new spelling.

   Measured: the `--dump-tree-ir` of the 9 probes and the 4 census TUs is
   **byte-identical** before and after, so both census tables and the
   ladder are unchanged — guards, not a reduction, exactly like file 1's
   three sites. Pin: `tree_interp/aggregate_base_slot_untyped_refused`,
   where the refusal now names `Base` (the slot that made the class
   decision) instead of `function<std::string()>` (the elided member it
   used to leak into).

   One pre-existing bug found and deliberately NOT fixed here: a
   base-slot element whose type is a REFERENCE to the base
   (`Guard{std::move(bb), 7}`) fails the same hand-rolled
   `->type->kind == Struct` test, elides into the base's first member and
   drops the last element — clang 42, cpplet 50 on both binaries. That is
   the `class_of_operand` fold (which peels the reference) rather than the
   untyped one, and belongs to its own commit.
6. **Promote the census to a check** — once the non-exempt count is 0, run it
   before `lower_to_ir` (src/compiler.cpp:1177). The 13 `validate_*` passes
   all run in the PRE segment, BEFORE `resolve_auto`, so none can host it.
   The precondition is 0 on cpplet's own src/ AND on the test corpus (unit
   tree_interp + std, `run/local/cw/census-corpus.sh <binary> <out> <dirs…>`):
   a check refuses every program with a site, and on 2026-09-11 the corpus
   still had them (#1496) when own-src was at 12 (docs/design/consolidation.md
   §5). Three reading rules learned that day: an untyped range-for `__it_N` /
   `__end_N` says only "the RANGE has no type" — read the cluster HEAD
   (`__range`, or the variable it reads), never the iterator (family J's brief
   blamed #1453 for two unrelated roots); a MISSING input file prints an empty
   census — confirm a 0 with a non-empty dump (#1486); and `std/` is guest
   source read at run time, so a census of a chain binary must run with the
   chain's `std/` (`-I` the worktree's own), never main's.

## Risk

Direction, not breakage: every step turns a program that RAN (wrongly, or by
luck) into one that emits a Placeholder and traps. Intended, but it can
regress a rung. Instruments by sensitivity: `./cpplet-test` liveness verdicts
(a test that silently stopped running is what goldens cannot see); the
`p1–p7` (42) and `parser` (42) rungs; the `scopes` rung (rc=1 at #1041 — must
not regress to an earlier mechanism); then the ladder. Measure before/after
each step: ladder rc + total (**911**, 65 988 fns / **608** with Placeholders
at 9200749b) and these reason counts over the 4 probe TUs — `member-call on
non-class type` 218, `member-access` 94, `subscript: base has no type` 75,
`compound-assign` 64, `array new: elem didn't lower` 14 — plus the new
`CPPLET_DBG_UNTYPED` total split exempt/non-exempt, and
`CPPLET_DBG_OWNERSHIP`, which must stay at 0 bypasses — expect it to go
non-zero the moment lower_byval.cpp:542's `!param->type` skip is removed (a
disclosure, not a regression; measure it before step 5). Step 2 can move the
ladder the wrong way (a `(Pointer ?)` today carrying working pointer
arithmetic becomes a null); if the total rises, the delta is attributable
per-reason from the histogram.

## Size

New code ≈ 270 LOC (`require_typed.h/.cpp` ~180, census ~90), modelled line
for line on `verify_by_value_args`. Sites migrated: **51** class-decision
consumers + **6** loud consumers re-pointed at the shared helper + **2**
producer wrappers + **4** arena guards + 1 census skip = **64**, ~350 lines
touched, nearly all one- or two-line substitutions. Opus-speed hours: step 0
≈ 2, 1 ≈ 3, 2 ≈ 4 + a ladder, 3 ≈ 4 × 3 issues, 4 ≈ 8, 5 ≈ 3 × 5 files, 6 ≈ 2
— **≈ 46 agent-hours**. Steps **2 and 4 are Fable-only** (which half-types are
load-bearing; registry-key changes #1040 proved are whole-program
regressions); 0, 1, 3, 5, 6 delegate to Opus fix-agents via
`tools/agent-brief.sh`, one commit each with the reviewer gate.
