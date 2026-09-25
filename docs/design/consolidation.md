# Consolidation — the milestone record

Milestone #1 (https://github.com/IvanPleshkov/cpplet/milestone/1, opened
2026-08-28; last steps landed in the 2026-09-08/09 night): four shared contracts
that existed as N hand-written copies were each reduced to ONE implementation —
**#1049** one canonical speller, **#1050** one ownership funnel, **#1051** loud
untyped operands, **#1052** one predicate per named question. This is the
permanent record — what it was (§1, §2), the landing rules it left behind (§3),
the baselines it closed on (§4), what is still open (§5) — not a status page,
and no journal.

Where the rest lives: per-run narrative — `docs/self-interp-recon.md` §4 and the
run memories; per-step landing evidence —
[landing-log.md](consolidation/landing-log.md); the read-only family inventories
(file:line evidence, migration tables) —
[spellers.md](consolidation/spellers.md) ·
[ownership.md](consolidation/ownership.md) ·
[untyped.md](consolidation/untyped.md) · [dups.md](consolidation/dups.md) ·
[instance-aliases.md](consolidation/instance-aliases.md); the tracker this file
replaces, with its §0 journal and §3 step table (every step's commit, verdict,
ladder delta) — `git show c970e31b:docs/design/consolidation-wave.md`.

## 1. Why a wave, not another bug night

Two night runs (2026-08-27, 08-28) closed 21 issues and filed 43 — three of them
regressions we had introduced, the rest pre-existing bugs the adversarial
reviews *found*. The count was not decay; the SHAPE was: every fix sat on one of
a few shared contracts and touched one more copy of it.

The four contracts as they were on 2026-08-28: **A** (#1049) "spell a type into
the registry key" existed 4× (engine, overload's scope walk, deduce, five IR
heads) + 6 inline `head + args` frames + 4 fill / 3 strip implementations; **B**
(#1050) "put a class value into a slot" — the funnel existed but 12 of 24 routes
bypassed it, with 5 classifiers and 5 lifetime mechanisms; **C** (#1051)
semantics leaves `(Reference ?)` / null types and 51 class-deciding consumers
folded "unknown" into "not a class"; **D** (#1052) 14 duplicated-predicate
clusters, two of them provably DISAGREEING.

Footprint when the wave opened (ladder at 9200749b): 911 Placeholders / 65 988
IR functions / 608 functions with Placeholders.

## 2. The four target designs, as landed

**A — one speller.** One recursion, contracts as data: `canonical::spell(node,
Contract, out, Pos)` in `src/semantics/canonical_name.cpp`, `Pos ∈ {Head, Arg,
PathFirst, PathRest}` threaded by the recursion so "a leg that drops the
qualification flag" (#1040, #1043) is unrepresentable. The three contracts that
exist for a reason are presets, not code paths — `registry_key()` (type
identity), `scope_walk_path()` (path components; cb105's class-scope alias
literal rule), `as_registered()` (instance keys as filed); fill/strip are
`Defaults::{Fill,Strip}`; the `bare head + args` frame is ONE
`spell_template_id`. Where the six fill/strip copies did NOT agree, A4 recorded
the disagreement as `Contract` data instead of reconciling it and A9 deleted
those data on evidence; `src/semantics/key_id.{h,cpp}` interns keys and
`CPPLET_DBG_KEYS=1` explains a miss by re-spelling under every other contract.
Landed: A7 e8e05d5d · A1 43114f2c · A5 47d7c17f · A2 e3dc180e · A3 92273ed1 · A4
057fa46a · A8 a1b3d581 b0104236 de53f74c 5be756ee d25c53e4 · A6 74fac384 (IR
class names fully qualified, #1037) · A9 fd63b69e e7f5c41d, A9e 303581f0; later
on the one engine: #1241p1 f7ccecd0 · #1306+#1307 47ae4195 · #1313 79a5cc7f ·
#1227 6ac6b855 (`T&`/`T&&` keyed apart) · #1235 a0bc7d77 / #1238 9cc80686 ·
#1350 / #1346 / #1347 (7f247f20).

**B — one ownership funnel.** `own_into(raw, target, src, ConsumerKind,
SlotPolicy, InitCategory, into) → OwnedValue` in `src/ir/lower_byval.cpp` is the
only producer of a class value in a slot, and `OwnedValue` cannot be fabricated
outside that file; per-consumer behaviour is an `OwnTraits` row (slice, peel
order, bitwise materialise, NRVO, conditional elision), never a code path;
`InitCategory` is [class.copy.elision]/3 computed ONCE at the consumer;
`SlotPolicy` + `FullExprFrame` / `SpanFrame` replaced five lifetime mechanisms
with one authority. `CPPLET_DBG_OWNERSHIP=1` states the invariant the code could
not: *at most one owning copy between the source glvalue and the slot*, per
consumer kind. Landed: B1 9fcb9917 (census) · B2 5e578a23 · B3 5ac461dd · B4
1fedd245 (`ReturnValue bad 904 → 6`) · B5 d361c58a · B7 3b131f4a · B6 86e6a4ed +
dbf5cac6 609d2789 6c189303 · B8 4df7cc34 and its remainder a77a9883 5a17608a
(the door closed: `decay` refuses at 9 positions, `decline_unconstructible`
retired) · B8 (d), #1173, #1184 · #1339 bce84095 · the deleted-special-member
family #1337 #1338 #1147 #1370 #1384 (7f247f20).

**C — loud untyped.** `ClassAnswer ∈ {No, Yes, Unknown}` replaces the `Class*`
predicate that folded Unknown into No; `require_typed(node, TypePos, what, src)`
in `src/ir/require_typed.h` is the one funnel at every type-deciding consumer
and returns the #979-spelled Placeholder to emit; `pos_exempt` encodes the
legitimate unknowns; `CPPLET_DBG_UNTYPED=1` counts what still gets through,
exempt vs not. **The rule C5 paid for:** arm a consumer on the `Yes` half only —
arming on `Unknown` turns producer debt into traps on valid programs, so such an
arm is parked behind a named constant citing an issue (#1120). Landed: C0
9fcb9917 · C1 44015e03 · C3 7b0c2f9b 19b0c2ad 50618593 · C5 ×4 16a6ff9a 32f621da
bb1e4c27 88ac8318 · C2a census 84739f3c with the C2 type gaps ba612358 7530c0f3
3594d894 aa048f52 · C4 = the dependent-declarations chain of
`instance-aliases.md` (C-1a, C-2, C-1b, C-3b, C-3, C-4, C-5, C-5a 4e1df37e, C-5b
4d7c248d, #991/#992 33e3467d 797d70b8,
#1228 ffe84749), whose two ends are **#1192** f3379b91 (an unresolved name in
a key is refused) and **#1201** f2ca3ff6 (SCOPE 2 of the #854 gate deleted, the
gate ARMED as an internal-invariant assertion, `dependent` 0 by construction).

**D — one predicate per question.** One header per phase for the named
predicates (`ast_helpers.h`, `scope_predicates.h`, `rule_helpers.h`,
`callable_select::ctor_has_runtime_body` as the one ctor-callability
implementation, one `reject_if_untyped_by_address` for the funnel). Where two
copies provably DISAGREED (`rhs_value_category` ×5 rows) the divergence is KEPT
under a `DIVERGENCE kept` comment: reconciling it changes which `operator=` a
real assignment picks — the fix is the `punct_id` landmine (stamp every
`ReferenceType` builder, #1227), not either reader. Landed: D1 D2 D5 0fdfc632
28860ad5 · D4 3c8201cb · D6 f46eea66 (7 copies, live bug #1017) · D8 de369f60 ·
D7 55f4d255 (one `alias_decls_equivalent`, in C-5).

## 3. The rules the wave left behind

They govern every landing now, not just consolidation steps.

1. **The per-function judge is the landing rule.** `tools/ladder-judge.py
   BASE/ir.out NEW/ir.out` over the two whole-program ladders decides a key /
   lookup / IR change: **no pre-existing function may GAIN a concrete
   Placeholder**; closures are judged by their reason multiset (`__lambda_N`
   renumbers when a decoy vanishes); every gain left is the patch's OWN code at
   a NAMED pre-existing gap, written into the commit message. Origin: #1192's
   first ladder fell by 52 with ten real regressions inside it — the total lies
   in both directions, never land on it.
2. **Two BINARIES on ONE corpus, and diff SITES, not counts** — a patch changes
   the compiler *and* the corpus, so a count across two trees attributes nothing
   (`docs/self-interp-recon.md` §3.3).
3. **Silence is not validity.** Every `validate_*` pass is deliberately
   one-sided and fires only on provably-pinned shapes, so the ABSENCE of a
   diagnostic proves nothing about a program.
4. **A widening change needs the sweep and the FULL std in its gate.** Unit and
   full std both passed #1062; the full std caught what picked tests missed
   three times in the wave. A sweep TIMEOUT is not a clean TU — re-run it alone
   with `tools/self-interp-tu.sh`.
5. **Both rungs run on every gate.** `tools/self-interp-rung.sh parser` and
   `scopes` stay at 42 and never regress to an earlier mechanism; they caught
   what suites, census and reviewers could not (#1381).
6. **No crutches: a one-sided validator is not a fix.** #1394's round 1 was a
   491-line validator pass, rejected without review; the root was one pin site
   keeping the ordinary-lookup pin after the ranker had refused every candidate.
   Fix the mechanism, at the contract.
7. **A measurement bucket must read a FACT, not an absence.** #1398 (A)'s
   `[temp.inst]/3-dead` bucket (`tools/placeholder-census.sh`,
   `tools/ladder-judge.py`) separates REACHABLE debt from the never-called copy
   members of move-only instances (bodies [temp.inst]/3 says C++ never
   instantiates and cpplet builds eagerly) off the ` deleted` token dump.cpp
   emits, with two vetoes for a class cpplet merely MIS-PICKS the copy for
   (#1400). The ladder's headline from here on is `concrete`.
8. **Read a delta by reason.** A rise in an EXISTING reason is a hold; a rise
   only in the loud reasons (`argument has no type`, `no callable copy`) is the
   intended silent→loud conversion.
9. **Review + rungs, not the suites, is the gate** — every step's adversarial
   review found a real gap the suites and the census could not see.

## 4. Baselines at the milestone's close

Two frozen measurements. The LIVE numbers are in `docs/self-interp-recon.md` §2.

**At c7091e4c (2026-09-10, server jobs 950 / 960)** — the day the tracker closed:
unit **2362/0/4**; FULL std **895/0/2** (skips: one pre-existing +
`tests/std/vector/converting_elem_ownership.skip` = #1144); sweep **198/198**;
ladder **292 = 179 concrete + 113 dead**, judged by function (0 pre-existing
non-lambda functions gaining); rungs p1–p7 / `parser` / `scopes` = **42**;
`[key-stat]` **280 / 280** on `run/local/consolidation/spellers-probes/keys.in`.
The wave opened at 911 and passed 788 (09-03) → 725 (09-06) → 610 (09-07) → 324
(09-08) → 254 (09-09) → 292 (09-10, the dead bucket first read).

**At 7fc1c79f (2026-09-11, the night that closed C2 — server jobs 970 / 980 / 990 / 1020)**: unit **2419/0/4**; FULL std **896/0/2**; sweep **198/198**; ladder
**105 = 102 concrete + 3 dead** judged by function against job 990's 156 = 153 + 3 (5 functions gaining, every one C2 stage (b)'s designed refusal `reference to a type that did not lower: <BuiltinType>&` at a former half-typed `(Reference ?)`: `ArrayTypeRule::apply`, `ArrayPointerDeclRule::apply`, `ArrayPointerParamRule::apply`, `move<auto&>`, `probe_construct` — 0 regressions; closures 69 → 15 with no reason rising);
`parser` **42**, `scopes` **42**; `[key-stat]` **280 / 280**. The dead bucket
went 113 → 3 when #1398 (B) stopped lowering the never-called copy members
(`Module::dropped_functions`), and the reachable count 179 → 153 → 102
as C2 gaps 4a–4i closed; C2 stages (b)(c)(d) then made the last half-typed
references LOUD — five refusals on cpplet's own src/ in the whole program (the
five functions named above; only `probe_construct`'s was visible to the
thirteen single-TU judges of the (b)(c)(d) review).

**At 22e923ad (2026-09-11, the day chain landed — server job 1050)**: unit **2481/0/4**;
FULL std **901/0/2**; sweep **198/198**; `parser` **42** (354 s), `scopes` **42** (889 s);
ladder **77 = 74 concrete + 3 dead** judged by function against 7fc1c79f's 105 = 102 + 3:
ONE pre-existing non-lambda function gains — `DefaultRuntimeHost::fs_dir_open`, `std::move(it)`
on an `it` that is `(Local it ?)` on BOTH ladders (typed single-TU: a cross-TU gap, #1498),
bound silently before and refused loudly now — the same silent → loud conversion as C2 (b)'s
five; closures 15 → 14 with no reason rising; 53 sites gone, 25 new, none in a function whose
reason multiset grew. `[key-stat]` **277 / 277** (family A removed three decoys from keys.in).

**At 8126052d (2026-09-12, the evening chains of 09-11 landed — server jobs 1060 / 1080 /
1100 / 1110)**: unit **2498/0/4**; FULL std **906/0/2**; sweep **198/198** (every load
TIMEOUT re-run alone); `parser` **42**, `scopes` **42**; ladder **57 = 54 concrete + 3
dead** judged by function against 22e923ad's 77: ONE pre-existing non-lambda function
gains — `DefaultRuntimeHost::fs_dir_open`'s own single-TU Placeholder (`aggregate route …
'directory_iterator'`, #1502) made reachable by #1498 — and five closure reasons rise, all
#1158's own `emit_array_assign` lambdas calling the closure locals `array_elem_lvalue` /
`slot_lvalue` / `find_own_assign` at the pre-existing closure-local call gap (#1487's
family, the same shape job 1050 listed for `pick_effective` / `call_stmt`); 21 sites gone.
The chains: #1467-half #1355 #1136 #1498 #1171 the C6′ ratchet #1059 #1158 #1008 #1098-pin
#1500 #984 #1506. `tools/untyped-ratchet.sh` **12 = 12 OK** on the landed tree.

**At 36c0d9cc (2026-09-23, the 09-16 no-server wave landed — server job 1120)**: unit
**2512/0/4**; FULL std **908/0/2**; sweep **198/198** (no TIMEOUT); `parser` **42** (262 s),
`scopes` **42** (634 s); ladder **47 = 44 concrete + 3 dead** judged by function against
8126052d's 57: 0 pre-existing non-lambda functions gaining, 15 sites gone (#1516: the
`emit_array_assign` / `one` closures of lower_collect.cpp read their captures — the `Node`
half of #1467's job-1070 gains), closures' reason multiset 19 → 9; the ONE gain is #1516's
own `std::sort` comparator `return keys[a] < keys[b];` (bind_capture_types.cpp:1211, five
`unsupported statement kind` sites) at the pre-existing parser gap **#1528** (a bare-name
subscript after the token `<` folds as an ArrayType declarator — reproduces on main in a
plain function), named in its commit. The chain (6 commits above 986b78eb, every fix an
Opus fixer + adversarial reviewer on LOCAL gates first): #1319-pin #1505-pin #1124 (a
non-template function's trailing requires-clause never stored) #1405 (an overloaded
operator's call category) #1325 (`peel_alias_target`'s bare-class terminal + the
`resolve_member_call` LookupRequest `.tu` — a key-spelling change) #1516.
`tools/untyped-ratchet.sh` **11 = 11 OK** (lower_collect.cpp re-pinned 3 → 2 by #1516).
#1513 (the `move<value_type>` decoy key) was REJECTED by the ratchet after two accepted
review rounds (94 untyped reads in compiler.cpp's `timed` instances — invisible to the
Placeholder judge) and parked; #1523 parked.

## 5. Open residue

- **Night 2026-09-23/24 — the closeout wave (owner: «поручаем opus 5.5 … закрыть консолидацию»; no server; branch `night-0923-chain`, LANDED on main 2026-09-24 as 7fc6e660 after server job 1130 on `git diff d375714f 7fc6e660`: unit 2556/0/4, FULL std 916/0/2, sweep 198/198 (lower_collect.cpp hit the 45 s wall under load and is clean alone), parser 42, scopes 42, ladder **47 → 31 = 28 + 3** judged by function vs the 09-16 ladder: 0 pre-existing functions gaining, 21 sites gone, closures 9 → 3, and the judge's five "new sites" are the SAME reason in the SAME function at a shifted line (the chain added 63–325 lines to lower_collect.cpp / bind_callsites.cpp / fold_variable_templates.cpp / overload.cpp — outside the judge's line-shift window) — nothing to attribute).** Every fix an Opus 5.5 fixer + an adversarial reviewer with shape-targeted probes; 9 REJECTs, every one fixed at the root or parked. Landed on the chain: **D** — one alias-reduce walker `reduce_inferred_alias_ids` (instantiate.{h,cpp}; the intrinsics copy lacked the #1428 arm; `resolve_func_def` now reduces deduced return slots) and the three `DIVERGENCE kept` rows of bind_callsites.cpp retired — they hid two bugs in the SHARED predicate (`ThisExpr` was an lvalue; the cast arm did not peel the `const` substitution leaves on a reference target); one `template_param_{name_node,name,default}` (ast_helpers.h) for ~12 hand-indexed copies, with two bugs the hoist reached (an unnamed defaulted position read the DEFAULT over a written argument; `template<class T, int = 3>` never folded) and the `__nttpN` placeholder table (i and i+8 shared a name). **A** — the conversion-function NAME has one speller (`spell_conversion_target`; `conversion_op_name` and the two flat-field twins deleted; the parser declared `operator W<3>()` as a CALL and put the declarator's `&` / `*` on the return type only; `operator auto` / `decltype(auto)` now spelled; conversion-template instances named by target) with the pre-resolve exemption recorded in spellers.md, and the IR class arm accepts reference-returning conversions through the ownership funnel (a new reference-destination arm binds `W& r = s;` directly). **B** — the `AssignRhs` consumer kind through ONE authority `class_assign_op` → Call / Trivial / Deleted with the RHS's cv (`AssignRhsCategory`; the same cv bug ×3 in bind_callsites.cpp; `is_const_qualified_type` peels cv over a reference, [dcl.ref]/1); AssignRhs bad 21 → 0 on every TU and the tree_interp corpus; two REAL misses in lower_collect.cpp (a vector move-assign and a unique_ptr move skipped — two owners of one buffer); the widened Deleted refusal exposed that std/list, std/forward_list and std/deque REQUIRED Cpp17CopyAssignable elements (default-construct + assign) — they now construct in place (std/deque on std/vector's cell model); std/map still assigns (#1377). **C** — own-src NON-EXEMPT untyped **11 → 0** (`tools/untyped-baseline.txt` is EMPTY: array_type / func_pointer via #1476 (`resolve_qname_member` had no fill-defaults retry; `param_default_of` did not read an UNNAMED `class = void`), lower_collect via #1487 (`R(Name)` in a template argument arrives as a CallExpr — the resolver rebuilds it as a FunctionType when every operand is a type; the speller's FunctionType arm reduces aliases and spells `(void)` as `()`), compiler.cpp via #1493 (`decltype(param)` carried no dependency flag at three sites; `scan_for_requests` picked a class template by BARE LEAF NAME — two same-named templates in different namespaces, a body-less primary + partial specs, the first-declared won — std/tuple + std/variant broke `std::visit` in every TU including `<tuple>`), preprocessor.cpp via #1488 (three direct-init routes never asked the SOURCE's conversion function; ONE `convert_via_source_conversion_fn`; ONE cv viability filter `viable_on_object` on every candidate set of `apply_user_conversion`)); the corpus family 2 (format/print, 168 per test) root found — the injected-class-name of a PRIMARY read as a concrete argument (a decoy chain lowered with unbound `CharT`) — its patch REJECTED for a closure hoisted once from the primary (`lower_lambdas` before `instantiate_all`: a lambda in a class-template member naming `Arg<Ctx>` ran by luck on the decoy) and PARKED behind that root (run/local/c6f2.patch); family 1 (regex, 1205 per test, LANDED after a round 2 that re-rooted the middle-path-component walk at the first component's pin) three roots (an alias head in `instance_member_alias_target`; `scan_for_requests` treating a pinned ALIAS TEMPLATE `pmr::basic_string<char>` as a request for the class — `pmr::string` was silently `std::string`'s instance, keys.in 278 → 338 = the 60 correct pmr instances; an unpinned middle path component) — 1205 → 43, the last 43 a PARSER root (`class C = typename X<B>::value_type` in a parameter default never parses as a template head; its patch is blocked by std/chrono's cross-duration `throw 0` stubs); **the C6 knob** `CPPLET_UNTYPED_STRICT=1` (an opt-in hard error through the census's own classifier and the one Diagnostics sink; off by default; strict ↔ census 0 disagreements over 79 std + 1735 unit + 30 sampled) — arm it on the server once the corpus is at 0 (the dead-body and uninstantiated-template-lambda semantics are recorded at the knob). Also **#1528** (a bare-name subscript after `<` folded as an ArrayType — `anon_slot_is_template_arg`: both ends of the argument must fit the grammar; the AST of every std header byte-identical) and the D1052 regression the round-1 review missed (the hoisted walker reduced a DEPENDENT alias-template id in a primary's return slot: `ref_view<vector<int>&>` filed, std/ranges trapped — `args_are_concrete` guard; the reviewer's std dirs had not included ranges). Issues: #1529–#1578 filed (50) + 28 comments. LESSONS: a run_in_background Bash is SIGTERMed at ~10 min and a truncated ratchet prints OK over a partial list (nohup only); one agent's `pkill -f 'xargs.*one'` killed five other agents' ratchets — kill by PID only; a shared value-category predicate change needs std ranges / algorithm / functional in its gate; a key-spelling correction that ADDS instances (pmr) is landable on the per-function judge when every added key is verified and none removed, the ladder still owed.
- **Day 2026-09-24 — the C6 corpus wave (owner: «сервер твой — добиваем консолидацию», then 23:36 «вливаем в main и начинаем ночной прогон … сервер доступен не будет»; branch `day-0924-chain`, 11 reviewed commits 272e86a9 → 18f4296a, LANDED as main 18f4296a on LOCAL gates only — unit 2617/0/4, 25 std dirs, keys.in 338/338, `[unstamped-ref]` 0, ratchet 0 = 0; the server job (FULL std + sweep + parser / scopes rungs + ladder judged vs 31 = 28 + 3) is OWED and runs at the next server session — `run/local/b4/day-0924/job-1140-d0924.job` on `git diff 3e8f279b 18f4296a`).** The corpus census (std + unit tree_interp + parser, NON-EXEMPT sites / tests) **3523 / 70 → 36 / 19**, own-src stays 0: c6f3 (#1496 family 3 — scope_builder's friend arm on a FORWARD-declared class template registered hidden friends in the forward's TemplateParams scope, so std/ranges' `range_adaptor_closure` friend `operator|` bound the user's global `R`; a declared friend of a pattern retired from `by_name` per [temp.friend]/1), chr (#1361, the closure-hoist root — three rounds: the dependence detector on the primary LambdaExpr, `clone_body_scopes` with a whole-`Declaration` copy (`OwnedNode`, `remap_*_links` = the #472 copy contract for Declaration / Scope), the per-instance closure scope's `lambda_enclosing` edge and ONE crossing rule `LambdaEdgeWalk` shared by `walk_chain` and lower_type), c6f2 (an injected-class-name primary as a concrete argument — format 168 → 0 ×15), c6f4 / c6f4b (a CPO call through a class-type callee typed by `infer_type` — ONE collector hoisted from `resolve_callee`; `collapse_function_redeclarations`; #1619 `kArgReductionBackstop` 16 for the partial-spec matcher's reduction — take_drop 53 → 2, pipe 30 → 0), the c6f1p stack (#1079: the parser default `class C = typename X<B>::type`, `head_names_class` + `reduce_member_in_class_body`, `fill_defaulted_args`, `fold_instance_template_args_with_backend`, [temp.class.order] with nested defaults and packs — `SpecMatch::ambiguous` computed not diagnosed (#1598); std/chrono cross-duration arithmetic real), c6f5 (superseded primary closures and their transitively-closed decoys not lowered), c6knob2 (the census after `flush_deferred_deleted_diags`, an `Exempt::AfterError` bucket per TU), c6f6 (#1606 — a generic per-instance `operator()` as a member template through ONE `wrap_call_operator_template`; the ENUM root: the parser marks the base, ONE `enum_decl_parts` reader, ONE `semantics::enum_underlying_type` — `align_val_t : size_t` is 8 bytes), c6f7 (eight small roots; the built-in `<=>`-as-int arm REJECTED → #1635). 12 review REJECTs, every one fixed at the root. Residue (36 sites): #1635, filter_view's unqualified CPO in an alias template (#1601 / #1620), crtp_base (#657), the lambda leftovers, two deliberate loud pins. Filed #1579–#1635.
- **Night 2026-09-24/25 — the bug-fix night (owner 23:36: «вливаем в main и начинаем ночной прогон багофиксов — 6 часов. сервер доступен не будет»; branch `night-0924-chain`, LANDED as main 83265bda at 04:55 on LOCAL gates (unit 2645/0/4, keys.in 338/338, `[unstamped-ref]` 0, the 198-TU ratchet NON-EXEMPT 0 = 0 OK), then SERVER-GATED on the morning of 09-25 (owner: «сервер освободился») together with the day chain: job 1150 on `git diff 3e8f279b 768a8097` — unit 2645/0/4, FULL std 926/0/2, sweep 198/198 (compiler.cpp + lower_collect.cpp hit the 45-s wall under load, clean alone at 36 / 40 s), parser 42, scopes 42, ladder **31 → 32 = concrete 28 → 27 + dead 3 → 5**, judged by function: four line-shift sites and ONE gain = a DECOY `basic_string_view(__umap_iterator<string_view, Declaration*>&)` seeded by c6f7's R9 from c6f5's `dead.emplace(it->first, …)` — no caller, #1714, attributed; then n7 (#870's this-capture half, three review rounds) as main b40e17f4, job 1160 on `git diff 768a8097 b40e17f4`: unit 2647/0/4, FULL std 926/0/2, sweep 198/198, rungs 42, ladder 32 = 27 + 5 with 0 functions gaining; hub pushed).** Seven Opus 5.5 fixes, each through an adversarial reviewer with shape-targeted probes; 15 review rounds, 8 REJECTs, every one a narrow silent-wrong shape fixed at the root by a FRESH fixer with the verdict as its brief: n2 229aacf8 (the lambda-family residue — the resolve hop loop's closure-init sync before the hop-0 break, `alias_target_scope_hop` #1649, `instance_nested_class_decl`, `decltype(x)` of an `auto`-declared name refused as dependent, an explicit `decltype` template argument bound as the type it denotes); n3 c8284397 (#1624 #1601 — an alias's target re-looked-up BY SPELLING at the use site in five walkers, one mechanism; round 2: ONE `lookup_visible_at` — a point-of-declaration rule across scopes, one-sided like #682 — shared by the bind walker, `resolve_callee` and the re-lookup); n4 95c1f792 (#1635 — the built-in `<=>` yields the std/compare CLASS in `infer_type` and in the IR through ONE `std_comparison_category_type`; without `<compare>` loud, never int; the CB-216 int wrap deleted; +26 % on a `<=>`-heavy sort accepted — the IR fold of `(a <=> b) < 0` is the follow-up); n5 bae6b0bc (#1625 the self-base SEGFAULT, #1612 reference-to-array decay in `to_rvalue`, #1613 `decltype_names_lvalue_ref` + a third `MemberProof::ObjectLValue` in the one predicate family, #1617 the untyped-tie first-overload guess replaced by a loud backstop, #1633 the std `common_type` SFINAE form + the parser's `in_base_clause_targs`); n1 b4e4388e (#1607 — the registration-time enumerator fold DELETED for ONE `semantics::enumerator_value` (std `endian::native` / `chars_format` were wrong too), four rounds: qualified siblings, forward pins refused, an entries memo for incomplete lists, `eval_char_literal`, and `is_template_arg_literal` — a literal template argument is never rewritten); n6 83265bda (#1618 — a DEFERRED request door: inference records, the CB200 loop drains through `instantiate_on_demand`; the decoy guard completes a transient binding by [temp.arg]/9; the deref arm's alias fixpoint merged with n3's by hand). The C6 corpus residue rows: 36 → 20 sites (filter_view 4 — the qualified `std::declval` pin lost across the template boundary; crtp 3 = #657; five deliberate loud pins / diagnosed; `[this]` 3 → 0 by n7 (#870 — the per-instance `__this` field at its capture position, the ONE rewriter with the site-scope names and a per-reference source-order walk of the body; three review rounds); #1648 1; #1657 1). Filed #1636–#1659 by the night's filing agent; the reviews' other-bugs lists to file. Lessons: six Opus agents at once fit the 24 GB Mac (load 20–25); a combined chain gate (unit + keys) after every 2–3 commits; the ratchet is the long pole and the CHAIN's final ratchet is the authority; resume a finished REVIEWER for round N, never a fixer.
- **Day 2026-09-25 — the C6 CLOSEOUT wave (owner: «как я понимаю — консолидацию мы не закрыли =)» → «давай — пока локально без сервера, поручаем модели opus всё что можно»; branch `c6close-chain`, LANDED as main e138773e on LOCAL gates: unit 2677/0/4, FULL std 928/0/2, keys.in 338/338, `[unstamped-ref]` 0, sweep 198/198 (compiler.cpp / lower_collect.cpp / lower_operators.cpp hit the 45-s wall on the Mac, clean alone), the 198-TU ratchet NON-EXEMPT 0 = 0; the server job — FULL gate + parser / scopes rungs + the whole-program ladder judged vs 32 = 27 + 5 — is OWED on `git diff cf90d0f8 e138773e` and is MANDATORY: c3 adds +45 real keys, c1 a speller arm, c5 the enum names, c7 a lookup change).** The C6 corpus residue (NON-EXEMPT sites over std + unit tree_interp + parser, the 19 rows left by the night) **20 → 0** and own-src stays 0, each row to its ROOT: c1 6833766c (#1620 filter_view — a qualified callee bound at the alias's DEFINITION; the speller's `DecltypeExpr` arm through `reduce_arg`; the deref arm reduces children first), c3 fa2b253a + c3b 07dc0091 (#657's crtp residue — a class-scope-starting lookup drops the class's OWN constructor entries ([class.ctor.general]/1: a constructor has no name), so every std view gets its `view_interface` base and `^^X` spells `info(id)`; +45 real keys; the FULL std gate then caught the std/atomic regression it UNMASKED: `using Base<T>::p_` was registered with the PRIMARY's member and met the instantiated base's under two identities — ONE `append_denoted_entries` for walk_chain's direct union and `collect_from_bases`, data members only, three rounds), c2 8456c5e7 (#782 — `operator,` dispatched through the same `resolve_operator` as BinaryOp, ONE `is_overloaded_comma` predicate for every consumer; a `void` argument fails deduction ([temp.deduct.general]/11); `resolve_operator` filters by point of declaration with a `NoneVisible` policy; std/chrono's `year` / `years` operators forward-declared — the header was ill-formed), c6 762cb17f (#1657 — `allocator_traits::rebind_alloc` per [allocator.traits.types]/12 through a void_t detector + a `Tmpl<U, Args...>` fallback; under it the template-template-parameter arm of `deduce_pattern` FIXED ONCE for both callers: `TtpParamListScope`, the [temp.arg.template]/3 fit check, deduction against the [temp.arg]/9-completed list, alias-template heads expanded — three rounds), c4 41b5cd15 (the ill-formed C6 pin programs REFUSED by the one sink instead of counted: undeclared signature / base types, `implicit instantiation of undefined template` for a member of a body-less template at a declared-type slot, `address of overloaded function is ambiguous`; std/chrono's missing `<stdexcept>` / `<string_view>` / `<string>` includes — a `namespace std` exemption REJECTED as a crutch; 9 goldens re-blessed), c5 a9798259 (#1648 — an unnamed enum-specifier is named `__enum_<first enumerator>` ONCE in the parser, [dcl.enum]/11; `enum : u64 { K }` no longer types K as `u64`), c9 64342cd7 (#1680 — a built-in `<=>` without `<compare>` is a lowering diagnostic, not a run-time trap), c7 317124c6 (#1716 — unqualified lookup through a using-directive per [namespace.udir]/2–4/6: transitive, attached at the nearest enclosing namespace; c4's decline guard removed; two ill-formed tests rewritten to valid discriminating shapes), c8 e138773e (#1735 — c4's undefined-template diagnostic at every declared-type slot, SEVEN review rounds: ONE owner walk from a closure / local class to the eagerly materialised instance member that instantiates it (r2); the census's fifth exempt bucket `deferred-error` — a body whose deferred diagnostic is still PENDING after the flush is a diagnosed body [temp.inst]/3 never instantiated, "only a diagnosed body is exempt" extended to deferred diagnoses, the flush erasing what it emits (r3); ONE `detail::ReachWalker` for the flush AND `drop_unreferenced_instance_bodies`, over children + cleanup, with the invariant "over-approximates what runs" (r4); virtual overriders through the LIVE classes' vtables, never by name (r5); liveness only at an object's CREATION — Construct / Materialize / VarDecl / New / Throw / a reached constructor / locals / globals — never from a node's type (r6) nor from a reached function's by-value signature (r7, by hand); each REJECT a reviewer probe one step further along the new mechanism's reach; ill-formed programs the prefix ran silently — a destructor reached only through cleanup, a nested or discarded-statement uninvoked lambda in non-template code — are now diagnosed at compile time). 27 review rounds, 14 REJECTs, every one fixed at the root. **C6 ARMED (f6b59793, effective at the merge on 2026-09-26): `CPPLET_UNTYPED_STRICT=1` in the gates' environment** — CI's unit and nightly std steps (both runners) and the server gate's two suite lines; the arming trial on the tip: `CPPLET_UNTYPED_STRICT=1 ./cpplet-test --suite tests/unit` 2677/0/4 and `tests/std` 928/0/2 (the first trial's five holdouts were #1716 / #1735 / #1680 — c7 / c8 / c9). What "closed" means: a VALID program in the two corpora and in cpplet's own src/ has no untyped operand reaching a type-deciding consumer, and a NEW one is a gate FAILURE with its line:col, not a census row; the census (`CPPLET_DBG_UNTYPED`) and the ratchet stay as the diagnostic instruments. Filed 09-25: #1714–#1756 + #1757–#1772 (+5 comments).
- **C2 — closed as a design** (2026-09-11): the four declaration routes refuse an
  unlowered reference through one helper (`refuse_unlowered_reference`,
  require_typed.{h,cpp}), `lower_type`'s Pointer / Reference arms return null,
  the arena asserts; gaps 1–4i all landed (#1259, #1058+#1315, the ADL probe,
  4a `tuple_element<…>::type&`, 4b const alias of a fundamental, 4c range-for
  through an alias pointer, 4d inherited-member owner mapping, 4h `Alloc&` in a
  member-template instance, 4g `auto` locals captured by reference, 4i an
  alias-spelled base). What the refusal now makes LOUD is filed, not hidden:
  #1451 (six reference-declaration shapes — an init-capture of a class-template
  object, `decltype(x)&`, `T (&r)[2]` in the declarator, an NSDMI `int& r`, a
  `const typename …&` parameter, a reference to a function), #1444 (three
  `substitute_member_ret` residues), #1431 / #1432 (captures inside instances;
  `decltype(captured)`), #1441 (`auto**` under a capture). A POINTER local whose
  pointee did not lower is still silently untyped at the deref (a census gap,
  not correctness — a pointer has an honest by-value image).
- **C6 — ARMED 2026-09-26 (the C6-closeout wave, above): `CPPLET_UNTYPED_STRICT=1` is set in CI's unit and nightly std steps (both runners, f6b59793) and is owed on the server gate's two suite lines at the next server session; on the arming tip e138773e the unit suite reads 2677/0/4 and the FULL std suite 928/0/2 under the knob, own-src NON-EXEMPT 0 (the ratchet), the corpus's last 19 residue rows all 0. What is closed: a VALID program in the two corpora and in cpplet's own src/ has no untyped operand reaching a type-deciding consumer, and a NEW one is a gate FAILURE with its line:col. What stays one-sided, filed: a closure of a SFINAE'd-away decoy body (#1770) and a member alias of an OUT-OF-LINE-defined class template (#1769) are lowered untyped with no diagnostic, so STRICT refuses those two valid shapes (outside the corpora); the exempt buckets are five — primary body / under a Placeholder / discarded value / after-error / deferred-error (#1735: a body whose deferred [temp.inst]/3 diagnostic is still pending after the flush) — and the census with the ratchet stay the diagnostic instruments. History of the precondition (2026-09-11 day, no server):** The
  untyped census as a pre-`lower_to_ir` check was said to need NON-EXEMPT = 0
  on cpplet's own src/. The day chain `day-0911-chain` (23 reviewed commits
  above 02526d88, unlanded — the next server session's one job) drove own-src
  from **8033** (7fc1c79f) to **12** (5 of 198 TUs; the census run from
  INSIDE the chain — its std/ and its src/ — `run/local/cw/census-one-chain.sh`)
  through nine family fixes, each an Opus fixer + an adversarial reviewer, each
  at the root: A (`view_interface<value_type>` filed as a decoy — 92 % of the
  count), B (void for a returnless `auto` body), C+D (deduction guides with
  template-id defaults), F+H (std/string `#include "cstdint"` — the whole
  `char_traits` `int_type` family of the corpus; a `BuiltinType auto` anchor),
  G (ternary composite pointer / alias-template arm), E (every nested `return`
  read, the first TOP-LEVEL one the reference, agreement modulo the canonical
  key — three review rounds), I (a call through a reference receiver / a
  function-pointer object), J (`initializer_list<auto*>` refused; `const auto*`
  matches cv), L+M (an immediately-invoked lambda pinned; a decl+decl twin
  collapsed), R (a bound-less array global no longer dropped), K (a body-local alias
  NAME stamped into a deduced return slot — four review rounds), #1495 (an
  enum conditional's identity modulo spelling); plus #1472 (the `(T)-1` cast
  parse, two rounds), #1494 (its `*` / `&` sibling, two rounds) and #1481 (a
  `decltype` template argument reduced at the instance mapping as the key
  already was — an lvalue forwarded through `auto&&` picked the rvalue
  overload). The 12 sites left, every one with an issue: #1476 (`auto& bg = *p.children[*it]` through a `reverse_iterator`, 6),
  #1487 (an alias inside a function-type template argument, 3), #1493
  (`std::visit`'s `decltype` operand, 2), #1488 (a functional cast ignoring the
  source class's conversion function, 1). **What the day changed about the
  precondition:** the census over the TEST CORPUS with the same binary
  (`run/local/cw/census-corpus.sh`) reads **33 of 903 std tests** (regex 1205
  sites each — a `basic_string<…const_iterator::value_type…>` decoy instance;
  format / print 168 — `string_view` arguments inside string members; memory /
  ranges — `elements_view::iterator`, `take_view::size`) and **27 of 1673** unit
  tree_interp tests (#1496, one root per family) — a hard check would refuse
  those programs, so C6 needs the corpus at 0 as well, behind the FULL std
  gate on the server; own-src 0 alone is not it. Arm it from there. Two
  measurement traps of the day, both filed: a census run with the chain's
  BINARY but main's `std/` reads main's headers (std/ is guest source) — run it
  from inside the chain; a MISSING input file prints an empty census (#1486).
  Until then **C6′, the ratchet** (2026-09-11 evening): `tools/untyped-ratchet.sh
  [-j N] [binary]` runs the census over every src/ TU and FAILS when a TU's
  NON-EXEMPT count rises above its pin in `tools/untyped-baseline.txt` (12 sites
  in 5 TUs at the pin's birth; a TU absent from the file is pinned at 0), printing
  the new sites — a landing gate that needs no corpus precondition; lowering a
  pin is the fix wave's job, raising one is never done by the script.
  **The arming knob (2026-09-24, c6knob): `CPPLET_UNTYPED_STRICT=1`**, OFF by
  default. When set, `verify_typed_operands` (lower_byval.cpp) runs the census
  walk even without `CPPLET_DBG_UNTYPED`, and every NON-EXEMPT site its `check`
  finds is ALSO a `Diagnostics::error` at the operand's line:col — recorded on
  `Module::strict_untyped_sites` and reported by compiler.cpp from the FINAL
  module, because a fold wave may re-lower (`lower_to_ir#2`) and only the module
  that runs decides — spelled as the census site line (`untyped operand (CPPLET_UNTYPED_STRICT) in <fn>: <pos>:
  `<what>` has no type (node kind N)`); the lowering's segment gate then exits 1
  and the program never runs (not even `main`'s first call). ONE classifier: the
  exempt reasons (primary body / under a Placeholder / discarded value) are the
  census's own `Exempt` argument, never a second predicate. It is an ENV knob,
  not an argv flag — the #901 rule: the driver carries no switch that changes
  whether a program runs. It sits where the census sits, INSIDE `lower()` and
  therefore BEFORE `drop_unreferenced_instance_bodies`, so it refuses exactly the
  set the census counts, dropped bodies included. Arming C6 = setting it in the
  gate's environment once own-src AND the corpus read 0; until then it is how a
  gate asks "is this program untyped-clean" as an exit status. No test pins it:
  neither `.args` nor any runner carries an environment, and a runner knob for
  one test is the switch #901 forbids — the ratchet stays the gate.
  **A TU that already ends in an error (c6knob2): its sites are `after-error`,
  exempt.** The C6 rule is "a VALID program has no untyped operand"; a program
  the one Diagnostics sink has already rejected legitimately has them, and the
  first error is the real one — so when the sink holds an Error/Fatal at census
  time, a site that no other reason exempts lands in the fourth bucket
  `exempt (after-error)` (printed like the others; the census still prints, the
  counts stay visible) and the knob never stacks a second error on it. Only a
  LOWERING-time error — or, on the fold-wave path to `lower_to_ir#2`, one from `enforce_consteval_calls` / `instantiate_all#2` / `resolve_overloads#2` — can be pending there (GATE 2 stops an earlier one before
  `lower_to_ir`), so the census call moved to the very end of `lower()`, after
  `flush_deferred_deleted_diags` — the #666 pack-length error of an instance
  body is deferred and flushed there, and the old position saw an empty sink
  (tests/unit/tree_interp/pack_length_mismatch_diagnosed: 16 NON-EXEMPT →
  `after-error` 16; STRICT prints its two real errors instead of 2 + 16). The
  knob's OWN sites are not in the sink at census time (they live on the
  Module), so a TU whose only error would be the knob's is unchanged. The sink
  is PER PROGRAM under `--program` (one merged Root, one pipeline), so the
  question is asked per TU: `DiagnosticLocation::tu_index` (stamped by the
  lowerer's `diag_loc` from `NodePayload::tu_index`) names the TU of a
  lowering error, and a site is `after-error` only when an error of ITS
  `IrNode::tu_index` is pending — an error in TU 1 never exempts TU 2; an error
  with no TU (single-TU runs, emitters that build a location by hand, the fold
  wave's consteval errors) exempts every site. A trap at RUN time is not an
  error pending at census time: the three `*_diagnosed` tests that reject by a
  Placeholder trap (`addr_of_two_using_decls_ambiguous_diagnosed`,
  `conditional_arm_untyped_diagnosed`, `return_untyped_ret_type_class_diagnosed`,
  1 site each) stay NON-EXEMPT, and STRICT turns each into ONE compile-time error
  — the first error, the knob doing its job, not a second one.
  **A body whose own deferred diagnostic is still PENDING (c8 r3, #1735): its
  sites are `exempt (deferred-error)`, the fifth bucket** — `report_lowering_error`
  filed the report under the eagerly materialised instance member that owns the
  body (`eager_instance_owner`, closures and local classes included), the flush
  found that owner unreached and erased only the entries it emitted, so what is
  left is exactly the set [temp.inst]/3 says was never instantiated (a diagnosed
  body that does not exist; tried after `after-error`; a dead body with NO
  pending diagnostic stays NON-EXEMPT — tests/unit/tree_interp/
  undefined_template_member_slots_controls: 11 NON-EXEMPT → `deferred-error` 11).
  The bucket is only as sound as "unreached", so c8 r4 made the flush and
  `drop_unreferenced_instance_bodies` share ONE walker, `detail::ReachWalker`
  (lower_internal.h), whose invariant is that it OVER-approximates what runs:
  `children` AND `cleanup`, every `callee`, and a live class makes its
  destructors, vtable, NSDMIs and base / member classes live. A class is live
  only where an object of it is CREATED — a reached constructor, a
  `Construct` / `Materialize` / `VarDecl` of it, a `new` of it, a thrown
  object of it, a reached function's local (not its by-value parameter /
  return types — a virtual reached only through a live vtable creates neither;
  the call site's temporary does), a global or static of it — never from a class named only through a
  pointer, `sizeof`, `decltype` or a reference, and never from an lvalue
  `*p` / `p->m` of its type (c8 r6: r5 took ANY class-typed node as a
  creation, so a called `peek(Holder<MO>* hp) { … hp->val() … }` made a
  never-constructed `Holder<MO>` live and emitted its virtual `clone`'s
  deferred #1337 diagnostic on a VALID program). A `VirtualCall`
  reaches its static target, and its overriders only through that liveness: an
  override runs only through an object of a live derived class, whose vtable
  is then rooted (c8 r5 — r4 reached every same-named virtual of the module and
  emitted a never-instantiated `H<Box>::f`'s diagnostic for `a->f()` on an
  unrelated hierarchy; tests/unit/tree_interp/
  virtual_reach_unrelated_hierarchy_controls). And a block the `if constexpr` fold discarded
  defers its report only when the owner walk also crosses a TEMPLATED entity
  ([stmt.if]/2) — in plain code the discarded statement is still checked.
  **C5's parked arm — #1120** likewise waits on the producer debt.
- **#1409 round 2 — parked, reviewed ACCEPT.** Its unrelated-class reference
  refusal is right and fires on cpplet's own source: the chain carrying it
  gained 95 sites in 23 functions (`$tu1::ir::Ctrl`, `Node`, `*_logic::Match`)
  and the `scopes` rung trapped — every one a pre-existing SILENT wrong bind
  where a function template or overload set called with same-LEAF classes from
  different namespaces files or picks ONE instance (**#1454**, a 12-line repro).
  #1454 cleared the rung (job 1040: `scopes` 42) but the ladder still gained 91
  sites: under `--program` the SAME instance from two TUs is TWO `ir::Class`es
  (`basic_ostream<char, …>` ×44, `Node`, `$tuN::ir::Ctrl`) — **#1467**, a merger
  property no single-TU judge can see. #1409 lands when #1467 does.
- **The same-leaf family** is the next structural item: #1454, #1424 (an
  inherited member's owner matched by bare NAME — needs an instance → primary
  `Declaration` back-pointer), #1450 (`inner::E : Base<double>` loses a method
  when `outer::Base<double>` is also instantiated; plus a LAYOUT bug — a derived
  member placed inside the base's array tail — check that one first), #1447's
  and #1411's `home_scope` (the namespace of an `ir::Function`, the first step).
- **#1368's deleted-operator report / #1380's re-arm / #1405** — unchanged: the
  report re-lands only after #1405.
- **STOPPED on evidence**, kept deliberately with the shape written down: A9's
  `FillGap` and `TruncatedLeaf` (#1386), C-5's three alias reducers (#1193,
  closed by C-5a), C-5b's sibling reducer (#1372); A9's data left are
  `Fallback`, `FillHead`, `strip_filled_set`; **#1241 part 3** is its last open
  part; **#1362's key half** (a `::std` head spelled like a global one merges
  `::allocator<int>` with `std::allocator<int>`; the direction is spelling a
  `::std` head WITH `std::` everywhere — a registry-wide key change; the
  lower_type half landed).

## 6. History

Which run landed what, under which owner instruction, with which gates: one row
per wave in `docs/self-interp-recon.md` §4, plus the session memories; per-step
landing evidence in `consolidation/landing-log.md`; the retired tracker with its
§0 journal and §3 step table under the commit named at the top of this file.

Size: projected ≈ 130–150 agent-hours, actual five night runs and five day runs;
A's LOC was a wash (A9's deletions are where the projected −900 would have come
from), B strongly net negative (B4 −338 lines of table, B7 five mechanisms →
one).
