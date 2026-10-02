# Family B — the ownership funnel for class values

## Inventory

Enumerated over `src/ir/*.cpp` + `lower_internal.h` with four greps, every hit classified by
hand (window read at each site): `\bto_rvalue(` **109** (10 inside the funnel, 2 in the header →
**97 consumer sites**); `make_node(IrKind::Assign` **27**, `…::Construct` **19**,
`…::Materialize` **5**, `…::{Call,VirtualCall,New}` **57**; `make_unique<Variable>` **41** (only
4 via `mint_temp`); `block_locals_.back().push_back` **39**; funnel entries `pass_arg(` **31**,
`own_aggregate_element(` **8**, `own_conditional_arm(` **2**. Of the 97 `to_rvalue` consumer
sites **24 can receive a class-typed value**: 14 are class-value-into-slot routes (rows below),
10 are address/pointer/bool contexts that cannot own. Funnel = `src/ir/lower_byval.cpp` (641
lines), declared at `lower_internal.h:1964-2103`.

| site (file:line) | consumer kind | contract today | deviation |
|---|---|---|---|
| `lower_byval.cpp:131` `pass_arg` | param (Call/VirtualCall/ctor `Construct`/`New` 3-4) | D2′: ref→`bind_ref`, by-address class→`init_by_value_param` (ADDRESS), else decay | the reference contract |
| `lower_byval.cpp:257` `init_by_value_param` | param | D2 table via `classify_arg` + `copy_or_move_into_slot(reg=true)` | agrees |
| `lower_byval.cpp:441` `own_aggregate_element` | field / element / array element / base subobject | same table, `reg=false`, yields VALUE; `unregister_temp(prvalue_result_slot)` | deliberate: an aggregate `Construct` child is a field value, never an address (#1004) |
| `lower_byval.cpp:530` `own_converted_aggregate_element` | element (5 sites in lower_class_init.cpp) | `maybe_convert_arg_via_ctor` then `own_aggregate_element` — the same order `init_by_value_param` documents | #1042: the five sites ran the conversion AFTER the funnel (or, in the prvalue elision loop, not at all) |
| `lower_byval.cpp:407` `own_conditional_arm` | conditional arm | same table, `reg=true` | agrees |
| `lower_stmt.cpp:2032-2296` return leg | return object | its OWN `lvalue_shape` list + OWN `implicit_move` (#621/#653/#648) + `pick_constructor` + raw `__retcpy_` mint + `bind_ref`; tail `to_rvalue(expr)` at `:2296` | 2nd hand-rolled D2 table: no `classify_arg`, no `AliasImage` row, no `mint_temp`; the tail is a bitwise image (**#1019**) |
| `lower_stmt.cpp:3413`, `:3848`, `:3924`, `:4421`, `:4455` (`lower_var_decl`) | declared object | FOUR AST-shape-keyed copy-init legs (`S b{a}` #469, CB-126 NameRef, CB-188 ref-returning call, CB-187 `NamedCast`), each with its own `pick_constructor` + `build_class_ctor_call_block`; #1000 added `own_aggregate_element` for a glvalue ternary only; tail `to_rvalue(init)` | 3rd hand-rolled table, keyed on AST SHAPE — any shape not in the list falls to the bitwise tail |
| `lower_stmt.cpp:548-663` `elide_prvalue_into` / `elide_conditional_into_slot` / `materialize_call_arms_into` | elision (return + declared object) | 4 prvalue shapes retargeted at one slot, `unregister_temp` on the elided | 4th classifier (`ternary_arms_all_elidable`) with a different shape list from `classify_arg` |
| `lower_internal.h:2781` `make_materialize` | temp identity | #652 `Construct` slot reuse, #1000 conditional elision, #965 alias image refused registration | 5th classifier (`value_aliases_glvalue`); sole home of the alias-safety predicate |
| `lower_internal.h:2332` `bind_ref` | address production | lvalue→`AddrOf`; glvalue ternary distributes; prvalue→`make_materialize`; `expr_block_owns_tail` (#853) | duplicates `classify_arg`'s prvalue/glvalue split as `is_lvalue_kind` |
| `lower_stmt.cpp:3160` `emit_array_assigns` (+ its namespace-scope twin `lower_collect.cpp:2632`) | array element (`T a[2]={x,y}`) | `own_converted_aggregate_element` | **#1046 FIXED**: was `to_rvalue` + `maybe_convert_arg_via_ctor`, no copy ctor; probe `arr2.cpp` cpplet=UAF trap, now 76 = clang |
| `lower_expr.cpp:793`, `:936` (closure `Construct` built at `:685`) | lambda capture | `to_rvalue(VarRef outer)` / `to_rvalue(init_ir)` | **BYPASS**: `[x]` of an owning class is an image; `cap2.cpp` cpplet=UAF trap, clang=73 |
| `lower_call.cpp:837` | element (array-new) | `own_converted_aggregate_element` | **#1047 FIXED**: was `to_rvalue` into a `Subscript` `Assign`; `newarr.cpp` cpplet=UAF trap, now 76 = clang. The `New`'s #426 per-element default ctor now skips the brace-covered prefix (`new_array_init_count`) — it used to construct a second object over each covered element that no destructor matched |
| `lower_stmt.cpp:4598` `lower_structured_binding_decl` | structured binding | `wants_ref ? bind_ref : to_rvalue` | **BYPASS**: by-value `auto [x,y]=s`; `sb.cpp` cpplet traps, clang=42 |
| `lower_class_init.cpp:1108` `emit_il_backing_elem` (+ its namespace twin `build_global_il_object:1355` and `build_global_list_init_element:1490`) | initializer_list backing | `lower_aggregate_element` — the funnel entry — with nothing on top of it | **B3 FIXED**: the outer `to_rvalue` re-imaged the `Materialize` the funnel builds for a dtor-only class's copy, and the #801 converting tail had been dead since #1042; golden `tests/unit/tree_ir/il_backing_elem_funnel_shape`. **#1002** (`__il_arr` never destroyed) still open |
| `lower_class_init.cpp:3331` (statement route) · `:806` (prvalue route) | base subobject (brace elision into base fields) | `own_converted_aggregate_element` / `lower_aggregate_element` | **FIXED** by #1039 + #1013; re-verified at B3 — both halves of the elision route now funnel |
| `lower_class_init.cpp:475` `lower_class_construct` (reached from `build_class_init_prvalue`, and from `lower_stmt.cpp:1740` for `return {a};`) | whole-object prvalue ([dcl.init.list]/3.2) | `own_class_prvalue` — `own_into(.., AggregateElement, FullExpr)` asked for `release` | **B3 FIXED**: `to_rvalue(ir)` handed back an IMAGE of the source; the funnelling consumers copied it, the RETURN leg bound it to `const T&` and trapped "use of uninitialised reference". Test `tree_interp/braced_whole_object_copy_ownership` |
| `lower_bodies.cpp:1219` | mem-init | when `pick_constructor` declines: `to_rvalue(arg_irs[0])` into a bitwise field `Assign` | **BYPASS**: exactly `copy_or_move_into_slot`'s dtor-only row, hand-rolled without the fresh slot |
| `lower_operators.cpp:665` (`=`), `:882/:896/:939` | assignment RHS | `to_rvalue(rhs)` + `maybe_convert_arg_via_ctor` (#823); a user `operator=` routes elsewhere | a class with only an implicit copy-assign gets a bitwise field copy; only `lower_class_init.cpp:3432` (#960) uses `pick_same_class_assign` |
| `lower_call.cpp:492`, `:1031` (`New` 5), `:875` (`New` 2) | new-expr | `to_rvalue(arg_irs[0])` / `to_rvalue(lower_expr)` | reachable when `pick_constructor` declines (dtor-only classes); the verifier's `New` arm checks modes 3/4 only |
| `lower_collect.cpp:2671`, `:3981`, `:3988` | global init / `field_init_ir` NSDMI | `to_rvalue` + convert tail | outside the funnel BY DESIGN — `mint_temp:87` documents that `__ginit_` temps are never destroyed: a named hole |
| `lower_class_init.cpp:2999` `emit_unsupplied_sibling_nsdmi`, `lower_bodies.cpp:964` | field (NSDMI at ctor time) | `:2999` `own_converted_aggregate_element`; `:964` `to_rvalue`, excludes `Struct`/`Array` | **B3**: `:2999` now funnels — it DECLINES today (its own carve-out skips class / array / reference slots, so the IR is byte-identical), which is the point: lifting that carve-out cannot reintroduce a bitwise field image. `lower_bodies.cpp:964` untouched |
| `lower_byval.cpp:73` `mint_temp(reg)` · `:95` `unregister_temp` · `lower_internal.h:2077` `SpeculativeTemps` · `Return::var_ref` · `elide_*` | lifetime | FIVE mechanisms deciding who destroys: a bool at mint, a revoke, an RAII frame, a stamp, a retarget | one policy expressed five ways; 37 of 41 `Variable` mints never see `mint_temp` |
| `lower_byval.cpp:534-638` `ByValVerifier` | measurement | walks `Call`/`VirtualCall`/`Construct`-with-callee/`New` 3-4; asserts "child is Reference-typed or Placeholder" | sees NONE of the 12 bypass rows: aggregate `Construct` (`callee==nullptr`), `Assign`, `Materialize`, `VarDecl` init, `Return`, `New` 2/5 |

## Evidence

Closed, each one site of this family: **#977/#965** (params), **#983** (forwarding pack → bare
`new`), **#1004** (aggregate element), **#1006** (converting ctor at a return), **#1011**
(`return T{…}` temp), **#1012** (probe temps / array-member dtors), **#1013** (brace-elided
array, derived→base), **#1023** (untyped arg → image), **#1000** (conditional arms),
**#960/#958/#959** (move-only aggregate member), **#1007**, **#1046** (local + global class array from lvalues), **#1047** (array-new elements), **#1042** (converting-ctor
element: the tail moved INSIDE the funnel as `own_converted_aggregate_element`, so the
converted prvalue's registration is revoked; the brace-elided PRVALUE loop got the tail it
never had), and #765/#469 — the ancestors of
#1019. Still **OPEN**: **#1039**, **#1035** (three converting-ctor residues incl. a mem-init leak at a by-value param),
**#1033**, **#1028**, **#1019**, **#1009**, **#1005** (coroutine ramp assigns instead of
constructing), **#1003**, **#1002**, **#1001**, **#966**, **#972**. Three bypasses above are
**live and unfiled** — three-way probes in `run/local/consolidation/ownership-probes/` (cpplet
under `CPPLET_HEAP_POISON=1` vs clang): lambda by-value capture (`cap2.cpp`, UAF trap / 73),
by-value structured binding (`sb.cpp`, trap / 42); the local class array from lvalues
(`arr2.cpp`) was the third and is #1046, and array-new elements (`newarr.cpp`) the fourth,
now #1047 — both fixed. This is the recon doc's fifth root-cause
family, "one predicate, N hand-written copies" (docs/design/consolidation.md §1): N = 5 classifiers
and 5 lifetime mechanisms, and every issue listed is one site missing from the copy someone last
edited.

## Target design

One mechanism, `own_into(raw, target, ConsumerKind, SlotPolicy)`, becomes the ONLY producer of a
class value that lands in a slot, handing back a token (`OwnedValue`) the builders cannot
fabricate — the funnel stops being a function you may forget to call. `to_rvalue` splits:
`decay()` for the 83 sites that can never own, and a `to_rvalue` that REFUSES a
`passed_by_address` class outside the funnel (lowering error in debug, Placeholder otherwise),
so a new route cannot regress silently the way #1004 / #1013 / #1042 each did. Ownership becomes
one enum instead of a bool + a revoke + an RAII frame + a stamp; `mint_temp` becomes the single
minter; the five classifiers collapse into `classify_arg`, called once and carried in the token.

```c++
enum class ConsumerKind { Param, Field, Element, ArrayElement, BaseSubobject,
                          ReturnObject, CondArm, AssignRhs, MemInit, NewExpr,
                          IlBacking, CoroFrame, Capture, StructuredBinding };
enum class SlotPolicy { FullExpr,      // registered: caller destroys at the ; (params, cond arms)
                        ConsumerOwns,  // unregistered: the field/aggregate is the one owner
                        ElidedInto,    // retargeted at a caller-named slot (NRVO, T t = T(...))
                        ModuleStatic };// __ginit_: never destroyed, by decision
struct OwnedValue {                    // only lower_byval.cpp can construct one
    IrNodePtr node; Variable* slot; ArgShape shape; SlotPolicy policy;
    IrNodePtr as_address(Lowerer&, const Node&) &&;           // Param
    IrNodePtr as_value(Lowerer&, const Node&) &&;             // Field/Element/Capture
    IrNodePtr into(Lowerer&, Variable* dst, const Node&) &&;  // ReturnObject / declared obj
};
OwnedValue Lowerer::own_into(IrNodePtr raw, TypePtr target, const Node& src,
                             ConsumerKind, SlotPolicy);
IrNodePtr  Lowerer::pass_arg(IrNodePtr, TypePtr, const Node&); // own_into(..,Param).as_address()
IrNodePtr  Lowerer::decay(IrNodePtr);                          // non-class only; asserts
void       Lowerer::verify_owned_slots();                      // CPPLET_DBG_OWNERSHIP=1, all kinds
```

Behaviour that must survive, encoded as parameters instead of copies: (a) an aggregate
`Construct` child is a field VALUE, never an address (#1004) — `ConsumerKind::{Field,Element}` +
`ConsumerOwns`, not a second function; (b) a trivially-copyable class keeps its bitwise copy:
`class_passed_by_address` stays the one gate, asked by the funnel and by the verifier separately
(never the memo, #965 review 1); (c) the deliberate extra copy on a mixed conditional's prvalue
arm ([expr.cond]/4, safe over exact) stays `ArgShape::AliasImage ⇒ force_copy`; (d)
`make_materialize`'s refusal to register an alias image (#965) and `elide_prvalue_into`'s
refusal to shorten a non-`Construct` temp (#652 alias safety) become the two predicates OF
`SlotPolicy`, implemented once; (e) the implicit-move rules at a return ([class.copy.elision]/3,
#621/#653/#648, `param_is_rvalue_ref`) become a `ValueCategory` computed once by
`value_category::` and PASSED IN; (f) `__ginit_` values keep having no destructor —
`ModuleStatic` names that decision. The verifier gains the invariant it cannot state today —
**at most one owning copy between the source glvalue and the slot**: for every class-typed
destination of a by-address class (`Assign` LHS, `Construct` child, `VarDecl` init, `Return`
operand, `New` init, call argument) the value must be an address of a funnel-minted slot, or an
`OwnedValue` registered in exactly one lifetime authority. Today it asks only the argument
question — which is why #1004, #1006, #1013 and #1042 all landed with the census reading 0.

## Migration

1. **Widen the census first**, no behaviour change: `verify_owned_slots` gains
   arms for aggregate `Construct`, `Assign`, `VarDecl` init, `Return`, `New` 2/5,
   `Materialize`, per `ConsumerKind`; land with a recorded non-zero baseline.
   Pins: harness self-test + unit. Goldens: none (env-gated stderr).
2. ~~**Introduce `OwnedValue`/`SlotPolicy`/`own_into`**; re-express the three
   existing entry points on it.~~ **DONE** (#1050 B2, 2026-08-28, base
   27e5b59e). `ConsumerKind` / `SlotPolicy` / `OwnDecision` / `OwnedValue`
   live in lower_internal.h — `ConsumerKind` is now ONE enum shared with
   the B1 census (its four `*Arg` values are the census's refinement of
   the funnel's `ByValueParam`; `AggregateElement`, `AssignRhs`,
   `VarDeclInit`, `ReturnValue`, `NewInit` are the slots B3-B6 will fill
   from the funnel side). `Lowerer::own_into(raw, target, src, kind,
   policy)` is the single classify → elide/copy/move → register body;
   `init_by_value_param`, `own_aggregate_element` and
   `own_conditional_arm` are four-line adapters differing ONLY in their
   `ConsumerKind`, their `SlotPolicy` and which accessor of the token they
   ask for — `as_address` (#1004: a parameter takes `&temp`), `as_value`
   (an element takes the value), `release` (a conditional arm takes the
   object as built). The address-vs-value distinction is therefore an
   accessor, not a fourth code path, exactly as §Target design (a)
   requires. `OwnedValue`'s constructor is private with `Lowerer` its only
   friend, so a consumer cannot fabricate ownership it never went through.
   Two per-consumer bits survive as an `OwnTraits` row rather than a
   merged sequence, because they are the only ORDER the three legs
   genuinely disagreed on and the order is visible in the node a DECLINED
   value passes through: `slice_to_base` (#475/#1013 — a parameter and an
   element narrow a derived source to its base subobject, a conditional
   arm leaves [expr.cond]/6 to its consumer) and `peel_early` (a
   forwarded `&` is peeled before the by-address gate for the two legs
   that decay on decline, after it for the arm that hands its raw node
   back). The peel is LOSSY and the funnel now says so: the reference
   form it removes (`&&` vs `&`) IS the source's value category, while
   the node underneath carries the referred-to VARIABLE's declared type
   — `T&` for a reference parameter. `copy_or_move_into_slot` used to
   read the category off the peeled node and so scored the COPY ctor for
   `T{std::move(a)}` / `return {std::move(a)};` / `f(std::move(a))`
   whenever `a` was itself a reference (B3 round 1's rejected defect;
   the by-value-parameter leg had had it since D2, #1074). `own_into`
   carries the peeled reference type past both peel points and past
   `slice_to_base_subobject` and re-expresses it over the SLOT's type,
   so the category survives and a sliced source still probes the base's
   own constructors. `SlotPolicy::{ElidedInto,ModuleStatic}` are
   declared and unproduced — B4/B5 and the `__ginit_` hole supply them.
   The census gained the arm the target design asks for: `own_into`
   stamps `Variable::owned_by_funnel` on every slot it mints or elides
   into, and `verify_by_value_args` prints a per-kind
   `funnel-issued=N` line beside the existing `checked=`/`bad=` rows
   (which stay byte-identical, so the B1 baseline table above is still
   the comparison). Driving `funnel-issued` up to `checked` for every
   kind IS steps B3-B7; B8's `bad=0` is the same statement from the
   other side. Verified byte-identical: `--dump-tree-ir` over all 15
   `tree_ir` + 1247 `tree_interp` + 116 `tests/std/{memory,vector,string}`
   programs, 0 diffs; `CPPLET_DBG_OWNERSHIP` checked/bad totals unchanged
   over the 79 ownership tests and the 9 probes. Goldens: none.
3. **Element/field bypasses**: DONE. ~~`emit_array_assigns`~~ (#1046, local and
   global array), ~~array-new elements~~ (#1047), ~~closure capture children~~
   (#1045), ~~structured binding~~ (#1048), ~~base brace-elision~~ (#1039 +
   #1013, both halves), ~~`emit_il_backing_elem` and its two namespace-scope
   twins~~, ~~`lower_class_construct`'s whole-object prvalue~~
   (`own_class_prvalue`, the 4th funnel entry point),
   ~~`emit_unsupplied_sibling_nsdmi`~~ (declines today, funnels by contract).
   Goldens: `tree_ir/il_backing_elem_funnel_shape` (new),
   `tree_interp/braced_whole_object_copy_ownership` (new); no existing golden
   moved. **#1002** (`__il_arr` never destroyed) is B7, not B3.
4. **Return object**: DONE (#1050 B4, 2026-08-30, base 56d497e0).
   `lower_return`'s by-value class branch is one call —
   `own_return_object(expr, ret_t, operand, cat)` = `own_into(..,
   ConsumerKind::ReturnValue, SlotPolicy::ElidedInto, cat)` — and a
   four-way switch on the token (Refused → the Placeholder is the
   operand; Elided → `Return::var_ref = slot()`, the #460 stamp; Constructed
   → `as_value()`; Declined → the old `to_rvalue` + #765 tail). The 338
   deleted lines were the #475 slice, the #460 / `Construct` / #1011
   stamps, the #1000 conditional elision and the #469 copy leg with its
   #621 / #653 predicates and raw `__retcpy_` mint. Two return-only
   elisions became `OwnTraits` rows (`nrvo`, `elide_conditional`) — NRVO
   fires only on the BARE name (`!peeled_ref_t`: `return std::move(l)`
   moves, it is not elided), and a prvalue conditional the retargeting
   cannot reach is copied as an alias image instead of handed out raw.
   Clause (e) of the target design is `InitCategory {AsWritten, Rvalue}`:
   [class.copy.elision]/3 is computed once by `return_operand_category`
   (the #621/#653 predicates verbatim) and PASSED IN; the funnel's
   `copy_or_move_into_slot` otherwise reads the operand AST through
   `ctor_pick_arg_type`, which is how #648 (`return static_cast<const
   S&&>(cs)` copies) fell out for free. Entered on the `ClassAnswer::Yes`
   half only, C5 file 3's rule — an untyped conditional keeps its
   arm-level Placeholder and the typed arm keeps running. `ElidedInto`
   now has a producer; the B2 abort guard keeps `ModuleStatic` only.
   Closes #1019 (a class with no callable copy/move ctor is loud) and
   #1123 (`return c ? x : y` over two locals copies from the chosen one).
   Census over the 114-file corpus: `ReturnValue bad 904 → 6, funnel-issued
   0 → 1194`; the 6 are `build_returned_aggregate`'s unregistered temp
   (`return {};`, honest but outside the funnel — B8) and an `auto`
   if-init local of UNKNOWN type (C5's parked half). IR shape moved for
   every `return <glvalue>;` copy (`__retcpy_` + `Call ctor(&tmp, …)` →
   `__tmp_` + `Construct ctor`), for a dtor-only class (a `Materialize`
   slot that IS the return object) and for a prvalue conditional of a
   class NOT passed by address (declined before the conditional arm: two
   arm temps with trivial cleanup instead of one slot — semantics
   identical). Goldens: `tree_ir/return_struct_no_callable_ctor` (the
   #1007 image → Placeholder), `tree_ir/return_object_funnel_shapes` (new,
   one function per arm); tests `return_no_callable_move_ctor_diagnosed`,
   `return_conditional_locals_live_count`, `return_const_rvalue_local_
   copies`. #1035's three residues are NOT this step's (a `return {…}`
   brace route, a mem-init leak, a nested brace element). Three review
   rounds (fresh Fable): round 1 REJECT — a derived object reached
   through a REFERENCE (`B g(D& d) { return d; }`) was declined by the
   slice and read out as an image → `slice_to_base_subobject` looks
   through one `Reference` and accepts a reference-returning call, and
   `own_into` slices again after the late peel; round 2 REJECT — a
   glvalue conditional of two `D&` → the derived ROW is closed instead
   of the slice's shape list extended: a class deriving from the slot's
   is copy/move-constructed through the slot class's own ctor with the
   derived object bound to its base-reference parameter (the probe
   re-expressed over the slot class, a derived image materialised in its
   own layout), a derived prvalue copied, never elided; the shared slice
   fixed the by-value PARAMETER and aggregate-element sites too. Round
   3 ACCEPT-WITH-NITS; producer gaps filed: #1141 (out-of-line
   `= default` copy ctor has no runtime body), #1142 (a class with a
   virtual base gets no synthesized copy ctor — wrong values before,
   loud now), #1143 (comma with a reference operand traps in the bind).
5. **Declared object**: DONE (#1050 B5, 2026-08-30, on top of B4). The
   four AST-shape copy-init legs of `lower_var_decl` — #469 `S b{a}`,
   CB-126 `S q = name;`, CB-188 `S t = ref_call();`, CB-187 `S t =
   static_cast<S&&>(x);` — and the two tail legs (#1000's glvalue
   conditional via `own_aggregate_element`, #662's `elide_prvalue_into`)
   are one `own_declared_object(init, v, operand)` = `own_into(..,
   ConsumerKind::VarDeclInit, SlotPolicy::ElidedInto, AsWritten, into =
   v)`. `ElidedInto` with a NAMED slot RETARGETS: the prvalue's result
   slot (`Construct` / `Materialize` / owning `ExprBlock` / every arm of
   a `Ternary` of those) is pointed at `v` and every registration of the
   elided temps revoked — decided by the SLOT, not by the node's type,
   and BEFORE the by-address gate, exactly where #662 ran (a trivially
   copied `V d = V(13);` elides too; the aggregate and converting-ctor
   routes hand back untyped blocks). A glvalue is copy/move-CONSTRUCTED
   straight into `v` — `VarDecl v (Construct ctor var_ref = v (…))`, the
   node #662's elision already gave `S t = S(1);`, replacing the legs'
   `Block{ VarDecl v; ExprStmt(Call ctor(&v, …)) }` — with the category
   read off the operand AST (`std::move` / `static_cast<S&&>` / a
   `T&&`-returning call move, a name / `T&`-returning call copy). Two
   `OwnTraits` rows for the declared object: `materialize_bitwise =
   false` (the binding copies the bits of a dtor-only class itself) and
   `decline_unconstructible = true` — the CB-126 gate (`ctor &&
   ctor->ast_back`, else bitwise) kept by NAME: no callable copy/move
   ctor → decline, because `C callable = *p;` in `std/thread`'s
   `__thread_entry<C>` copies an INSTANTIATED closure that has no
   synthesized special members (#1127); a DELETED ctor still gets the C8
   report (`report_deleted_ctor_pick`, one body shared with the
   ctor-call route, at the declaration). CB-183.a (a differently-typed
   NAME) now recognises a same-or-derived-class source by its IR type
   and leaves it to the funnel. Entered on the `Yes` half or for a
   prvalue naming a slot; an untyped value that elides nothing declines
   (C5's rule). Behaviour changes: `B b = d;` (derived name) runs `B`'s
   copy ctor on the slice (was a bitwise image whose buffer `b` freed
   under `d`'s feet — `copy_init_slices_derived_through_ctor`, pre-B5
   56 / now 42 = clang); `S b{S(1)}` lowers its operand ONCE (the #469
   probe used to re-lower it and leave a registered temp nothing
   constructed — `copy_init_brace_single_lowers_once`, 51 → 42); `T x =
   arr[i]` and every same-class copy-init now `Construct` into the
   variable (`declared_object_funnel_shapes`, eight shapes). Census over
   the 114-file corpus: `VarDeclInit checked 945 → 1484` (the legs'
   `VarDecl` had no init child to check), `bad 238 → 200`, `funnel-
   issued 0 → 584`; the 200 are 195 `T tmp = x;` in `vector::push_back
   (const T&)` / `insert` instantiated for a move-only `T` (copy deleted,
   the member never called — eager instantiation, the very reason for
   `decline_unconstructible`) and 5 dtor-only-class copies the binding
   stores bitwise by design. The 195 became the loud Placeholder in the
   B8 remainder (step 8 below), leaving the 5. A/B: 15 unit + 19 std files differ, every
   hunk one of: `Block{VarDecl; Call}` → `VarDecl(Construct)`, a
   `Subscript`/`FieldAccess` glvalue → `Construct` copy, the `FieldAccess
   D.B` slice, temp renumbering (one lowering instead of two), a
   ternary retargeted directly at the variable.
6. **New-expr / assignment RHS / mem-init fallback / structured binding /
   coroutine ramp**. PARTIAL (#1050 B6, 2026-08-30). Landed:
   `ConsumerKind::{AssignRhs,NewInit}` gained their `OwnTraits` rows and
   two four-line adapters (`own_new_init`, `own_assign_rhs`); the two
   AGGREGATE `New` 2/5 sites (`new T{…}` and `::new (p) T{…}`) dropped
   the `to_rvalue` over `build_class_init_prvalue`'s funnel output; the
   mem-initializer FALLBACK (lower_bodies.cpp, "no matching ctor")
   routes through the funnel, which peels the forwarded `&&` a
   `: f(static_cast<F&&>(o.f))` lowers to — that address used to be
   stored INTO the field's value slot (16 sites in
   src/semantics/lookup.cpp alone). Census over the B6 corpus (107
   files): `AssignRhs bad 1435 → 1427`, `funnel-issued 58 → 66`, every
   other row unchanged, Placeholder count unchanged on all four
   self-interpretation TUs. Golden: `tree_ir/meminit_fallback_funnel_shape`
   (new). The rows carry one new trait, `materialize_bitwise`: the three
   B2 consumers park a dtor-only class's bitwise copy in a slot of its
   own, while an `Assign` / `New` init copies the bits ITSELF, so those
   two rows decline instead and keep byte-identical IR.
   **CLOSED since #1147:** the two IMPLICIT-COPY `New` 2/5 sites
   (`new C(x)` / `::new (p) C(x)`, CB-190) are on `own_new_init`. The
   blocker was the closure's special members, and #1147 settled them at
   the ONE synthesis ([expr.prim.lambda.closure]/13: a capturing closure's
   default ctor and copy/move `operator=` are DELETED, its copy and move
   CONSTRUCTORS and destructor are present — for the instantiated
   `__lambda_N_M` as much as for the primary). What the move buys is the
   funnel's refusal, not a new construction: a class whose copy cannot run
   (`new W(w)` with `W`'s copy implicitly deleted) is now the loud
   Placeholder clang also rejects, where the site used to store a bitwise
   image of the live object. A dtor-only / trivially copyable class still
   DECLINES to that bitwise store — the `materialize_bitwise = false` row
   below is what says so for a `New` init — so those slots keep their
   non-zero `NewInit bad` by design, and the IR is byte-identical.

   **Still open, and each blocked on a root cause OUTSIDE this step:**
   * the ASSIGNMENT slot proper (lower_operators.cpp's class arm and
     `build_assign_body`'s memberwise field fallback, 1207 + 196 of the
     1427 remaining `bad`). `own_into` can only CONSTRUCT, and an
     assignment must copy-ASSIGN: routing them made `struct C { R r; };
     b = a;` deep-copy `r` where C++ (verified against clang) copies the
     pointer bitwise, and turned 12 unit tests into traps. The `AssignRhs`
     row therefore needs an assignment leg in the funnel (a `SlotPolicy`
     or `ConsumerKind` that calls the field's `operator=`), which is B7
     material, not a bypass to close;
   * the memberwise ctor bodies' whole-object bitwise SEED
     (`build_body`'s `Assign(*this, LToR(other))`, lower_collect.cpp) is
     1207 of the remaining `bad` and is the MECHANISM, not a bypass —
     routing it through the funnel would recurse into the very copy
     constructor being synthesized. B8 has to state it as an exemption or
     replace the seed;
   * the mem-init fallback keeps today's image when the funnel REFUSES
     (`std::pair`'s `: second(y)` over a `unique_ptr` member, 4 sites of
     cps_interp.cpp): the fallback is reached because `pick_constructor`
     found nothing, so the funnel's own pick fails for the same reason.
   Structured binding (#1048) and the converting element (#1042) were
   already done in B3 — verified, not redone.
7. **One lifetime authority**: DONE (#1050 B7, 2026-08-30, on B5).
   `FullExprFrame` (lower_internal.h; implementation in lower_byval.cpp,
   the funnel file) is the one frame: opened on construction, closed one
   way per `FrameKind` — `FullExpr` (`close()` hands back the temporaries
   and re-registers declared objects with the enclosing frame;
   `close_around(stmt)` builds D4's `Block{ stmt; cleanup }` only when a
   temporary has a destructor; `extend` = reference extension, `give_back`
   = #652's alias safety — both the CONSUMER's predicates, so arguments,
   not detection), `Scope` (`close_scope(block)`: every registered object,
   reversed), `Speculative` (dropped unless `commit()`ed — the former
   `SpeculativeTemps`); `drop()` for a Placeholder path, `take()` for the
   static / thread_local promotion; a frame destroyed open splices into
   the enclosing one (never a lost destructor). `SpanFrame` is the same
   frame for statements a builder APPENDS to a block. `mint_temp(t, src,
   SlotPolicy)` replaces the `reg` bool (`FullExpr` registers,
   `ConsumerOwns` / `ElidedInto` leave the slot to its consumer,
   `ModuleStatic` parks it with the module) and `register_with_frame(v)`
   is the one registration — the 37 `block_locals_.back().push_back`
   copies and the ten hand-written frame idioms in lower_stmt.cpp are
   gone, byte-identically (A/B over 225 files, 0 diff). Three frames that
   did not exist: the `return` operand (D4's kind, with the #460 skip
   still eliding the return object — `Block{ Return; cleanup }` where the
   operand made a temporary), every mem-initializer of a constructor
   (**#1001 closed**: `SpanFrame` per delegating / virtual-base / base /
   field item — `X() : a(*T(7).p), b(*T(9).p)` destroys 7 then 9, where
   nothing was destroyed before), and the `__il_arr` backing array
   (**#1002 closed**: registered with the innermost frame, its elements
   destroyed at the end of the full-expression; a DECLARED
   `initializer_list<E> il = {…}` keeps the array as a declared object of
   its scope). A temporary with nothing to destroy earns no wrapper and
   no materialised condition slot. `Return::var_ref` survives for NRVO
   alone; `unregister_temp` stays as the elision's revocation (B8's last
   door). Fallout named: #1144 — `allocator_traits::construct`'s `p->~T()`
   on a cell `allocate` never constructed (the #334 model) was cancelled
   by #1002's leak in `tests/std/vector/converting_elem_ownership`, which
   is `.skip`ped on #1144. Tests: `ctor_meminit_temp_destroyed`,
   `il_backing_array_elements_destroyed`; goldens `coroutine_template_
   promise`, `il_backing_elem_funnel_shape`, `return_object_funnel_shapes`,
   `return_struct_no_callable_ctor` re-blessed (the wrappers). #1003 and
   #966 are now expressible on the frame (a `Construct` temp's ctor
   progress; array members on the unwind ladder) — not this step's.
8. **Close the door**: `to_rvalue` refuses by-address class inputs, `mint_temp`
   becomes the only `Variable` minter, census 0 across all consumer kinds — a new
   bypass is then a lowering error, not a silent image.
   - **Exception object**: DONE (#1149, on B8). B8's census named `lower_throw` as
     the largest single `to_rvalue` site left (12 804 calls over the 114-file
     corpus): `throw s;` handed the runtime a bitwise IMAGE of a live local, so
     NO copy or move constructor ran ([except.throw]/3) and the local's
     destructor freed the image's resources during the unwind. It is now
     `own_into(.., ConsumerKind::ThrowObject, SlotPolicy::ConsumerOwns, cat)`
     with `OwnTraits{ThrowOperand, "exception object of ", slice_to_base=false,
     peel_early=true, materialize_bitwise=false}` — the object's type is the
     operand's own ([except.throw]/3 strips the top-level reference and cv), so
     the row never slices and `throw static_cast<S&&>(s);` stops stamping `S&&`
     on the `Throw` node. `cat` comes from `implicit_move_category`, which is
     `return_operand_category`'s predicate plus [class.copy.elision]/3's
     try-block clause (`try { S s; throw s; }` moves, `S s; try { throw s; }`
     copies) — ONE predicate, two wrappers. `ConsumerOwns` is literal here: the
     RUNTIME owns the object ([except.throw]/4), which needed the interpreter to
     grow the other half — every handler activation gets ONE object record (a
     reference binds to it, so a `catch (S& r)` mutation is what `throw;`
     re-raises), REFCOUNTED between the activation holding it and every live
     `std::exception_ptr` that captured it (std/exception's copy ctor /
     assignment / destructor call `__cpplet_exception_ptr_addref` / `_release`),
     and destroyed exactly once when the last holder lets go. Since #1155/#1156
     that holder count is the ONE lifetime authority, and it is
     [except.throw]/4 in full: a bare `throw;` (like `rethrow_exception(p)`)
     SHARES the record with the new activation instead of handing it the BITS,
     the in-flight unwind is itself a holder (so a handler that exits BY
     rethrowing hands its reference on, and the object survives a
     `rethrow_exception` whose only `exception_ptr` was a temporary), and
     `catch (S& r) { try { throw; } catch (...) {} use(r); }` now destroys at
     the OUTER exit, once. `bits_moved` is gone; the `exception_ptr` handle
     slot lives on the record and is recycled by the release that destroys it,
     whichever holder was last (#1156). Census: `ThrowObject checked=3603 bad=0 funnel-issued=3603`,
     every other row unchanged. The CATCH side is still a bypass — a by-value
     `catch (S s)` copies the object's bits with no constructor and gets no
     destructor of its own — and is a consumer of its own, not this row.
   - **The declared object stops declining**: DONE (#1050 B8 remainder, on
     #1127). B5 gave `ConsumerKind::VarDeclInit` one row the others did not
     have, `decline_unconstructible`: no callable copy/move constructor for a
     class that needs one → the funnel answered null and `lower_var_decl`'s
     own `to_rvalue` tail bound the BITS, silently. It was kept for exactly
     one reason — `C callable = *p;` in std/thread's `__thread_entry<C>`
     copies an INSTANTIATED closure class, which came out of the late
     `collect_classes` route with no synthesized special members at all
     (#1127, fixed dbf5cac6). The trait is gone; what is left of it under the
     name `report_deleted_pick` is the row's OTHER job, the C8 / P2573 report
     for a DELETED pick at the declaration (`deleted_ctor_in_called_instance_
     member`), still a per-row flag because turning it on for a parameter /
     return / element would widen a compile-time rejection. Census over the
     114-file corpus: `VarDeclInit bad 206 → 5`, every other row and every
     `funnel-issued` / `exempt` / `skipped` total byte-identical; the 5 are
     the dtor-only-class copies the `materialize_bitwise = false` arm
     declines by design (`copy_init_from_static_cast_to_base_ref`). The
     silent→loud conversion is +33 Placeholders on cps_interp.cpp, ALL of one
     NEW reason (`initializer of unique_ptr<…>: no callable copy
     constructor`) and all in the three `const T&` overloads of `std::vector`
     — `push_back` (std/vector:465), `insert(pos, x)` (:527), `insert(pos, n,
     x)` (:549) — eagerly instantiated for a move-only element and never
     callable; clang never instantiates those bodies at all. No existing
     reason grew. Goldens: `tree_ir/declared_object_unconstructible_refused`
     (new), `tree_interp/declared_object_closure_copy_runs_ctor` (new, the
     #1127 shape still runs the closure's copy ctor); no existing golden
     moved. **The flip found one real bug** (#1158, fixed in the same step):
     `array_member_calls`, the array arm of the memberwise copy/move body,
     asked `array_fields_lowerable` — the DEFAULT-construction predicate,
     which demands a callable default ctor on the ELEMENT because the
     kind-0 prologue calls one, and answers for the whole class at once.
     [class.copy.ctor]/14 copies an array member ELEMENT-WISE, direct-
     initialising each element from the corresponding source element, so
     no default ctor is involved. `struct W { Inner a[2]; };` with a
     non-default-constructible `Inner` therefore got no per-element call,
     `build_body` returned null for want of any subobject call, and `W`
     came out with NO synthesized copy constructor at all — `W w2 = w;`
     ran ZERO element copy constructors and copied the bits. The gate is
     now split: kind 0 keeps `array_fields_lowerable` (it is also the stamp
     the interpreter's #787 eager fill reads), kind 1/2 ask only the unroll
     bound and a callable copy/move ctor on the element, PER FIELD. The
     mainstream face is `std::array<T, N> b = a;` for a non-default-
     constructible `T`. Goldens: `tree_interp/array_member_copy_ctor_
     elementwise` and `…_stdarray` (both count ctors / copies / dtors and
     agree with clang; both return 70 on the old compiler).
     Two more bugs fell out of the WIDER synthesis, both fixed here:
     **#1160** — the var-decl brace route tried `build_class_ctor_call_
     block` first, and that probe lowers every element with `lower_expr`,
     where a NESTED brace element has no target type and becomes the
     `Placeholder "multi-element brace-init not yet supported"`; the probe
     then accepted it as an untyped argument to the only arity-1
     candidate, the freshly synthesized `W(const W&)`. Per
     [dcl.init.aggr]/1 an IMPLICIT copy/move ctor never makes a class a
     non-aggregate (nor does a user destructor), so the route now consults
     the two predicates that already exist — the stamped
     `Class::aggregate_verdict` (`semantics::classify_aggregate`, which
     reads USER-declared ctors only) and `class_needs_ctor_call` with its
     #466 copy/move carve-out — and hands a braced element back to the
     aggregate route. [dcl.init.list]/3.2's copy leg (`W w{other};`) is
     untouched: a braced-init-list has no type, so requiring one such
     element is the exact discriminator. **#1161** — the array arm
     DECLINED above `kArrayMemberUnrollLimit` (4096), so `struct W { I
     a[5000]; }` got no copy ctor at all and `W w2 = w;` trapped at 4097
     elements while 4096 ran. Above the bound the copy/move body is now a
     counted LOOP (one `for` per dimension, index locals in the function
     being built, one element ctor Call inside), same order and same call
     count as the unrolled form; kind 0 keeps the bound, since the
     interpreter's eager fill mirrors that prologue. Goldens:
     `tree_interp/aggregate_brace_init_implicit_copy_ctor` (57 before) and
     `tree_interp/array_member_copy_over_unroll_limit` (52 before).
   - **The returned aggregate goes through the funnel**: DONE (#1050 B8 (d),
     2026-09-04). `build_returned_aggregate` (lower_stmt.cpp) yields the
     prvalue `ExprBlock{ VarDecl __retagg_N; <element assigns>; VarRef
     __retagg_N }` — the shape `expr_block_owns_tail` + `prvalue_result_slot`
     already recognise (#853) — and `lower_return` FALLS THROUGH to B4's
     `own_into(.., ReturnValue, ElidedInto, cat)` instead of returning a
     hand-built `Block{…; Return}`; the funnel elides it, marks the slot and
     hands back `Return::var_ref`. The slot is `is_temp` under
     `SlotPolicy::ConsumerOwns` (registered with NO frame), which closes the
     #630 hazard the old `is_temp=false` guarded (proved on four shapes: a
     lambda called mid-expression, inside `try`, a range-for body, a ctor
     argument). Round 1 hand-stamped the two marks and the review refused it
     for the right reason: the row went quiet while the site stayed outside
     the funnel. The census verifier learned two TRUE classifications: a
     conditional whose every arm is a funnel-owned slot IS one of those
     objects (a mixed `c ? make(4) : x` stays `bad`), and a dtor-only
     class's bitwise copy is D5 by design (`exempt dtor-only bitwise copy
     (ownership.md D5, by design) = N`; a class with a member whose copy is
     non-trivial is NOT exempt). Census over the 114-file corpus:
     `ReturnValue bad 6 → 2`, `MaterializeInit bad 7 → 4`, every other row
     identical. The residue is NAMED per site: `ReturnValue 2` =
     lower_stmt.cpp `return block;` (a `unique_ptr` named in an
     if-condition — the funnel neither elides nor constructs);
     `MaterializeInit 4` = cps_interp.cpp `Value::payload` variant temps
     whose `Ternary` arms are not owned slots. Found on the way, both
     pre-existing (prefix == patched): #1173 (a DISCARDED class prvalue is
     never destroyed — an RAII guard returned by value and discarded never
     releases; the discarded position is the one consumer the census cannot
     see because nothing reads the value) and #1174 (`return {…}` whose
     element ctor throws leaks the built element, #1163 family).
   - **The discarded value becomes a consumer**: DONE (#1173, 2026-09-05).
     `ConsumerKind::Discarded` + `SlotPolicy::FullExpr`, adapter
     `own_discarded_value` (lower_byval.cpp), called from the three
     syntactic positions that discard a value — the expression statement
     (`lower_expr_stmt`), every comma operand but the last (lower_expr.cpp
     `CommaExpr`) and a for-statement's iteration-expression in both its
     forms (lower_stmt.cpp). [expr.context]/2 + [class.temporary]/4: a
     discarded class PRVALUE materialises a temporary destroyed at the end
     of the full-expression, and `f(1);` had none — the callee built the
     return object, handed it back as a value and nothing named it, so an
     RAII guard returned by value and discarded released nothing. The row
     is the funnel's narrowest: only `ArgShape::Prvalue` enters (a
     discarded glvalue or value image leaves untouched — no lvalue-to-
     rvalue conversion applies to a class, and copying an image would make
     an object nobody asked for), `elide_conditional` is OFF because its
     fallback CONSTRUCTS a copy and a discarded prvalue's result object IS
     the temporary, and an `Assign` is asked for by name because
     `classify_arg`'s `default:` arm calls it a prvalue while [expr.ass]/3
     makes it an lvalue. What the funnel returns is always `Elided`: with a
     result slot (`T(3);`) the registration under `FullExpr` already gives
     the object its `~T` and the IR is byte-identical; with none (a
     by-value `Call`, a `Ternary` of them) the adapter mints one through
     `make_materialize`, which is also where #1000's one-slot retargeting
     of a conditional runs. A class that is not `passed_by_address` keeps
     byte-identical IR. The census row is `MaterializeInit` — `Discarded`
     has no IR position of its own, exactly as B8 (d) noted, because
     nothing reads the value: over the 114-file corpus every row is
     unchanged (no discarded class prvalue in it), and over the new tests
     `MaterializeInit` goes 1 → 11 / 0 → 1, `bad=0`. A/B of
     `--dump-tree-ir` over the whole `tree_ir` + `tree_interp` corpus (1436
     files): two dumps move, both the new tests.

Each step gates alone: `./cpplet-test --suite tests/unit` + full `tests/std` +
`tools/self-interp-rung.sh parser scopes`, plus one ladder run after 4, 5 and 7 (ownership/key
changes have shown whole-program-only regressions — #1040).

9. **The assignment leg and the last value slots** — DESIGN (Fable, 2026-09-08
   night; measured on 9297f7e1 with run/local/B-assign-probe{1,2}.cpp,
   B-agg-probe{5,7}.cpp, B-probe-{P,Q}.cpp against clang; the three holes it
   named landed the same night — #1337 bce84095's chain, #1339 bce84095,
   #1338 with #1337 — and the leg itself is night 2's). What the measurement
   said, against what step 6 assumed:
   - The implicit copy / move ASSIGNMENT is already memberwise: the ONE
     synthesis (`build_assign_body`, lower_collect.cpp) emits a `Call` to
     each class-typed field's own `operator=` and a bitwise `Assign` for the
     rest, and the operator route (`lower_overloaded_bin_op`) binds the RHS
     by reference with a prvalue's temporary destroyed at the `;` — an
     lvalue picks the copy, an xvalue / prvalue the move, nested aggregates
     recurse: probe 1 and probe 2's first six checks are 42 = clang. So the
     leg is NOT "route `b = a` through `own_into`" (that deep-copied what C++
     copies bitwise — step 6's 12 traps); it is three holes and one census
     rule.
   - **`AssignRhs bad 216` is by DESIGN for a trivially-assignable class**: a
     bitwise `Assign` IS C++'s trivial copy assignment ([class.copy.assign]/
     12), so the row measures nothing until it exempts those by PREDICATE
     (`exempt trivial-assign = N`, the way the memberwise seed is exempt).
     After that a `bad` is a real bypass, and there were three:
     1. **#1337** (landed 2026-09-09) — a member whose copy assignment / copy
        constructor / destructor is DELETED (a `unique_ptr` field) deletes
        the class's implicit one ([class.copy.assign]/7, [class.copy.ctor]/
        10, [class.dtor]/7). The synthesis found no member call, DISCARDED
        the function as trivial, and the plain arm imaged: `Q a, b; b = a;`
        ran, exit 42, two owners of one cell; clang rejects. The member is
        now recorded DELETED (`Function::implicitly_deleted`) and a use is
        reported by `report_deleted_ctor_pick` / `refuse_deleted_assign`.
     2. **#1339** (landed 2026-09-09) — an aggregate ELEMENT of a class
        declaring `operator=(C&&)` was filled by CALLING the move-assignment
        on an unconstructed slot (`emit_class_aggregate_assigns` /
        `pick_same_class_assign`, the #1004 image fix written as an
        assignment). C++ constructs the element in place; the census read the
        route as CLEAN because it emitted a `Call`. The route is DELETED;
        every element goes through `own_aggregate_element`.
     3. **#1338** (landed with #1337) — the 12 ladder sites `assignment RHS
        of unique_ptr<…>: no callable copy constructor` in cps_interp.cpp
        were std/utility's HAND-WRITTEN `pair(const pair&)` instantiated for
        `pair<K, unique_ptr<V>>`: with the spec's `= default` the member is
        deleted and there is nothing to lower.
   - The leg itself, ONE entry `own_assign(lhs, rhs_raw, src)` for a class
     LHS at the plain arm (lower_operators.cpp, after #823's converting tail
     has produced the RHS), the compound-assignment class arm, and
     `build_assign_body`'s per-field fallback: the ONE predicate
     `class_assign_op(cls, category)` answers {call F, trivial, deleted} —
     `call F` binds the RHS by reference in the `FullExprFrame` exactly as
     `lower_overloaded_bin_op` does; `trivial` emits the bitwise `Assign`
     stamped for the census exemption (never a `bad`); `deleted` reports.
     The B6 mem-init entry (lower_bodies.cpp:1563, `own_into(.., AssignRhs,
     ConsumerOwns)` followed by an `Assign` into the field) is a
     CONSTRUCTION, not an assignment — it takes the `VarDeclInit` shape
     (construct into the field slot, **#1365**: `Construct` accepting an
     lvalue slot is the mechanism every element / mem-init / new-init route
     needs), and the `AssignRhs` kind is then used only by assignments.
   - `New` 2/5 (`new C(closure)`, CB-190) was **#1147** (landed 2026-09-09):
     the closure's special members per [expr.prim.lambda.closure]/13, then
     the two sites moved onto `own_new_init`; `NewInit bad` does not reach
     0 for a dtor-only closure because `traits_for(NewInit).
     materialize_bitwise == false` makes the funnel decline — a policy row
     for the leg's landing.
   - After: `AssignRhs bad` and `NewInit bad` = 0 by construction; the three
     small rows (`MaterializeInit bad 4` — cps_interp.cpp's `Value::payload`
     variant temporaries; `VarDeclInit bad 5`; `ReturnValue bad 2` — `return
     block;` of a `unique_ptr` named in an if-condition) are closed or written
     as exemptions WITH their predicate in the landing report — never left as
     a number. Gate: unit + FULL std + both rungs (the assignment arm is
     everywhere) + the ladder judged by function; `tree_ir` goldens whose
     class-LHS `Assign` becomes a `Call operator=` are read one by one.
     Size: one Opus night for the leg + #1365 (two review rounds expected).

## Risk

- **Silent images become loud Placeholders**: expect the ladder count to RISE at steps 3-6, as
  #1023 added +5 "argument has no type". Accept only NEW reason strings (`…: no callable copy
  constructor`, `…: argument has no type`) in code a real compiler would reject or never
  instantiate, with no existing reason growing — `tools/placeholder-census.sh` by reason.
- **Double destruction / leaks** from a mis-set `SlotPolicy`: a `CPPLET_HEAP_POISON=1` trap or a
  negative RAII counter in the 86 ownership `tree_interp` tests and
  `tests/std/memory/byval_param_sink_moves`.
- **Elision regressions** at 4-5: extra ctor counts in the 83 three-way probes of
  `run/local/965-trail/`, plus `tree_ir` diffs. **Whole-program-only drift**: only the ladder
  can see it.

Measure before/after each step: `CPPLET_DBG_OWNERSHIP=1` checked/bad **per ConsumerKind**
(baseline: 0 bad over call-shaped nodes, UNKNOWN elsewhere); ladder rc + total + top-8 reason
histogram (baseline 911 / 65 988 functions / 608 with Placeholders at 9200749b); sweep 196/196;
rungs p1-p7 = 42, `parser` = 42, `scopes` at #1041. The failure mode to watch is the one this
family already produced twice: a step that makes the census read 0 while a consumer kind it does
not walk still hands out images.

## Size

| step | LOC | sites | Opus h | who |
|---|---|---|---|---|
| 1 census widening | ~180 (lower_byval.cpp) | 6 walk arms | 2-3 | delegable |
| 2 `OwnedValue`/`SlotPolicy` | ~250 (lower_byval.cpp, lower_internal.h) | 3 rewritten | 3-4 | delegable w/ brief |
| 3 elements/fields | ~200, 4 files | 7 | 4-6 | delegable |
| 4 return object | ~300 (lower_stmt.cpp 2032-2300) | 1 route, 5 predicates deleted | 6-8 | **Fable-only** ([class.copy.elision]/3 + NRVO + the #765 net) |
| 5 declared object | ~350 (lower_stmt.cpp 3370-4470) | 5 legs → 1 | 6-8 | **Fable-only** (four CB-era legs, top golden churn) |
| 6 new-expr/assign/mem-init/SB/coro | ~250, 4 files | 9 | 5-7 | delegable per site |
| 7 one lifetime authority | ~400 (lower_stmt.cpp, lower_internal.h, lower_bodies.cpp) | 39 registrations + 41 mints | 8-12 | **Fable-only** (D4 generalisation; unwind order) |
| 8 close the door | ~150 + fallout | 97 `to_rvalue` sites triaged | 4-6 | delegable after 1-7 |
| **total** | **~2100** | **~70 sites; 5 classifiers → 1, 5 lifetime mechanisms → 1** | **38-54 h** | 3 steps Fable-only |
