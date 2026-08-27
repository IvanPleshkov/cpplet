# D5 appendix — every `block_locals_` site in src/ir, with its standard rule

Recon of 2026-08-27 (Opus, read-only) for docs/design/by-value-param-ownership.md §4 D5.

Read of 2026-08-27 against HEAD (0976cef2). Columns: site · construct ·
what the temp is · rule → scope · today vs rule · D4 migration risk · D2?
"D2?" = **yes** marks a by-value class PARAMETER temp.

Two full-expression frames ALREADY exist (#460/#630 `VarDecl` and
`ExprStmt`, #652 `lower_condition`) — D4 generalises them, it does not
invent them. That is why most rows below read "already full-expression".

## §1 — genuine temporaries (the migration candidates)

| site | construct | temp | rule → scope | today | risk | D2? |
|---|---|---|---|---|---|---|
| lower_internal.h:2609 | ANY class prvalue needing an address (`make_materialize`, the funnel for all 17 temp sites) | `__tmp_N` of the prvalue | [class.temporary]/4 → **full-expression**, EXCEPT when reached via `bind_ref` (:2286) for `const T& r = …`, where [class.temporary]/6 → **reference-extended** | block end; its own comment (:2565-2572) admits the deviation and argues the reference case is the only one that matters | **needs reference-extension detection** — one call site cannot tell the two apart; the caller must pass the intent | no |
| lower_class_init.cpp:378 | `f({a,b})` / `T x{…}` element list reaching a ctor | `__ctorinit_N` (or `__ginit_N` at namespace scope) | [class.temporary]/4 → **full-expression** | block end via `is_temp` + the #630 VarDecl frame; at namespace scope goes to `module_->init_temps` and is NEVER destroyed | needs a test first (namespace-scope leg has no frame at all) | no |
| lower_call.cpp:1128 | `T{a,b,c}` prvalue whose class has an `initializer_list` ctor (#853/#860) | `__tmp_N`, ctor'd by `build_il_ctor_call_block` | [class.temporary]/4 → **full-expression** | block end | safe | no |
| lower_call.cpp:1239 | `f(T(41))`, `T(args)` prvalue with a bodied ctor (#630) | `__tmp_N`, `Construct` result object | [class.temporary]/4 → **full-expression**; but `const T& r = T(41);` is [class.temporary]/6 → **reference-extended** | block end; the #630 VarDecl frame shortens it unless `ref_decl` | **needs reference-extension detection** (the `ref_decl` carve-out at lower_stmt.cpp:133-135 is the current mechanism) | no |
| lower_call.cpp:1431 | `T{…}` prvalue after `lower_class_construct` declined — brace-init fallback (#979 site) | `__tmp_N`, named only on commit | [class.temporary]/4 → **full-expression** (same /6 exception) | block end | needs reference-extension detection | no |
| lower_call.cpp:2374 | `return expected(unexpected<E>{…});` — class-name call with a ctor-template match (CB-168) | `__tmp_N`, `Construct` result object | [class.temporary]/4 → **full-expression** | block end | safe | no |
| lower_call.cpp:3761 | `f(a)` / `f(*p)` / `f(v[i])` / `f(std::move(a))` at a by-value class parameter (`copy_construct_by_value_arg`) | `__tmp_N`, copy- or move-ctor'd parameter object | [expr.call]/7 + [class.temporary]/4 → **full-expression** | block end | **safe — this IS the D2 row** | **yes** |
| lower_call.cpp:3976 | builtin/other-class arg at a class parameter, converting ctor (`convert_arg_via_ctor`, #267/#516/#776) | `__tmp_N`, converting-ctor'd object; passed by value OR bound as `const S&` | by value: [expr.call]/7 → **full-expression**. By reference: [class.temporary]/5, a temporary bound to a REFERENCE PARAMETER persists only to the end of the full-expression → **full-expression** | block end; the comment at :3800-3801 claims block scope is *needed* for a `const S&` param — that claim is wrong, the rule is full-expression | needs a test first (the comment's claim must be disproved by a probe before it is deleted) | **yes** (by-value leg) |
| lower_call.cpp:4182 | `f({1,2,3})` — braced argument at a class parameter with an IL ctor (#860) | `__tmp_N`, IL-ctor'd parameter object | [expr.call]/7 + [class.temporary]/4 → **full-expression** | block end | safe | **yes** |
| lower_operators.cpp:330 | `p = r;` where `operator=(const T&)` needs a converting ctor on the RHS (#936) | `__tmp_N`, ctor-template result bound as the operator's `const T&` arg | [class.temporary]/5 → **full-expression** | block end | safe | no (reference param) |

## §2 — DECLARED objects, not temporaries (no migration; block by rule)

All register `v_ptr` (the user's variable) or the structured-binding
hidden object. Rule for every row: [basic.stc.auto]/1 + [stmt.dcl] →
**block by rule**; today's behaviour is correct; risk **n/a**; D2 **no**.
The #630 VarDecl frame deliberately re-registers them upward
(lower_stmt.cpp:139) precisely so they keep block scope.

| site | construct |
|---|---|
| lower_stmt.cpp:2981 | `A a{}` value-init with a user default ctor |
| lower_stmt.cpp:3035 | `S b{a}` same-class brace copy-init |
| lower_stmt.cpp:3058 | `initializer_list<E> il{…}` direct IL storage |
| lower_stmt.cpp:3091 | `V v{1,2,3}` IL-ctor init (#853/#860) |
| lower_stmt.cpp:3111 | `A a{4,5}` matching ctor beats aggregate |
| lower_stmt.cpp:3118 | `A a{4,5}` aggregate brace-init fallback |
| lower_stmt.cpp:3175 | `A a(8, 9)` ParenGroup/ArgList ctor |
| lower_stmt.cpp:3181 | `A a(8, 9)` paren-aggregate (P0960) |
| lower_stmt.cpp:3196 | `A a(7)` single-arg ParenExpr ctor |
| lower_stmt.cpp:3202 | `A a(7)` single-arg paren-aggregate |
| lower_stmt.cpp:3358 | `S a[3] = {S(), S()}` array with per-element ctors |
| lower_stmt.cpp:3388 | `S a[3];` array default-ctor elements (#787/#704) |
| lower_stmt.cpp:3416 | `A a;` implicit default-ctor call (CB-116) |
| lower_stmt.cpp:3477 | `T x = y;` copy-init via same-class ctor |
| lower_stmt.cpp:3553 | `T x = <rvalue>;` copy/move-init via ctor |
| lower_stmt.cpp:3610 | `std::string s = "abc";` literal → converting ctor |
| lower_stmt.cpp:3677 | `T x = <name of fn/var/enumerator>;` converting ctor |
| lower_stmt.cpp:3728 | same, via a resolved target decl |
| lower_stmt.cpp:3753 | `std::function<…> f = [](){…};` lambda → converting ctor |
| lower_stmt.cpp:3811 | `T x = <unrelated class>;` converting ctor (#516 shape) |
| lower_stmt.cpp:3873 | `initializer_list<E> il = {…};` copy-init form |
| lower_stmt.cpp:4062 | generic tail: any class / dtor-needing-array local |
| lower_stmt.cpp:4182 | `auto [a,b] = f();` hidden object ([dcl.struct.bind]/1); the `wants_ref` leg is excluded because a reference owns nothing |

## §3 — frames and consultations (no temp is created here)

| site | what it does | rule it implements |
|---|---|---|
| lower_bodies.cpp:145 | `clear()` per function body | per-function reset |
| lower_stmt.cpp:122/125/139 | VarDecl full-expression frame (#460/#630); `ref_decl` at :133 keeps temps block-scoped | [intro.execution]/5 + **[class.temporary]/6** — D4's reference-extension detector already exists HERE |
| lower_stmt.cpp:191/195 | private frame for `static` / `thread_local` locals (#640) | [basic.stc.static] — must NOT land on the block |
| lower_stmt.cpp:353/363/369 | `lower_block` scope frame, reverse-order cleanup | [stmt.block] / [basic.stc.auto] |
| lower_stmt.cpp:570/573/585/589 | `lower_condition` full-expression frame (#652); `give_back()` returns non-`Construct` temps to the enclosing frame | [intro.execution]/5 — **and the strongest live evidence against blanket migration, see summary** |
| lower_stmt.cpp:699/736/742 | if-init-statement frame | [stmt.select]/2 — scoped to the if |
| lower_stmt.cpp:773/809/815 | `while (T b = e)` condition-declaration frame (#820) | [stmt.while]/2 — **loop scope**, re-run per iteration |
| lower_stmt.cpp:867/930/945 | for-init frame | [stmt.for]/1 — scoped to the for |
| lower_stmt.cpp:1050/1237/1243 | switch's own scope (init-stmt, cond-decl, subject temp, body locals) | [stmt.switch]/2 |
| lower_stmt.cpp:2620/2625/2637 | ExprStmt full-expression frame (#460) | [intro.execution]/5 |
| lower_stmt.cpp:1794 | consultation: is the returned VarRef a block-local? → NRVO stamp | [class.copy.elision]/1 |
| lower_stmt.cpp:1871 | consultation: automatic storage for the #621 implicit-move probe | [class.copy.elision]/3 |
| lower_stmt.cpp:4035 | consultation: unregister slots `elide_prvalue_into` retargeted | [dcl.init]/16.6.1 |
| lower_class_init.cpp:936/950 | throwaway frame around the `select_il_ctor` element PROBE, dropped | correctness of a speculative lowering (#853) |

## §4 — temps created WITHOUT any registration (leaks by construction)

| site | temp | verdict |
|---|---|---|
| lower_stmt.cpp:1965-1978 | `__retcpy_N` (return-value copy ctor, #469) | **deliberate** — ownership is handed to the caller, a dtor here would free the buffers the caller just received. Comment says so. Correct. |
| **lower_bodies.cpp:183 / 232 / 250** | every temp materialised inside `build_ctor_mem_init_prologue` | **BUG.** The prologue is built AFTER `lower_stmt(body)` returns, so `block_locals_` is EMPTY (`clear()` at :145, and `lower_block` popped its own frame). Every `if (!block_locals_.empty())` guard in §1 silently no-ops. So `X() : m_(T(1)) {}` never destroys the `T(1)` temp. D4 lists the mem-initialiser as a full-expression — this row is what that clause has to fix. |
| lower_class_init.cpp:1086 | `__il_arr` backing array for a braced IL (#929) | never registered; if `E` has a non-trivial dtor its elements are never destroyed |
| lower_class_init.cpp:1578 | `__il_obj` hidden `initializer_list` object (#929) | never registered; trivial today, so inert — but only by luck |
| lower_class_init.cpp:380 | `module_->init_temps` (namespace-scope `__ginit_N`) | never destroyed; matches "static-storage temporaries are not destroyed at end of full-expression", but there is no rule making it right either — **unclear** |
| lower_call.cpp:165 / 263 / 707 | `make_materialize` of a POINTER (`new`/placement-`new` sequencing temps) | fine — `make_materialize` only registers `TypeKind::Struct`, and a pointer needs no dtor |

## Summary (15 lines)

Full-expression by rule: **10 of 10** real-temporary sites (§1). §2's 23 rows are DECLARED
objects — block by [basic.stc.auto], not migration candidates; §3 creates no temp.
By-value class PARAMETER temps (D2): **3** — lower_call.cpp:3761, :3976 (by-value leg), :4182.
All three are safe to migrate as written.
Reference-extended by rule: **0 unconditionally**, but 3 sites (lower_internal.h:2609,
lower_call.cpp:1239, :1431) hit [class.temporary]/6 when their prvalue is reference-bound —
a property of the CONSUMER, which is why the `ref_decl` test lives at lower_stmt.cpp:133.
Unclear: **1** — lower_class_init.cpp:380, namespace-scope `__ginit_`, never destroyed.
Riskiest three: (1) **lower_internal.h:2609 `make_materialize`** — funnel for every class
prvalue AND the referent builder `bind_ref` calls at :2286; shortening it blindly breaks
`const T& r = f(T());` everywhere. (2) **lower_stmt.cpp:585-589 `give_back()`** — the #652
frame already refuses to shorten a non-`Construct` temp because its payload may alias what it
was copied from (:480-486); D4 must carry that predicate or leaks become use-after-frees.
(3) **lower_call.cpp:3976** — its comment asserts a block-scope need [class.temporary]/5
denies; load-bearing folklore across ~18 `maybe_convert_arg_via_ctor` call sites.
