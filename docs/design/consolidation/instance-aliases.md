# Dependent declarations — the root fix for the dependent-key family (C4, variant C)

Status: LANDED to its floor, 2026-09-06 (nights 1–3): C-1a C-2 C-1b C-3b
C-3 C-4 C-5 + `PeelNone` + #1173 #1184 (nights 1–2), then #1192 (rule (a)
ARMED), #1201 (SCOPE 2 retired by MEASUREMENT — the owner decision cost
nothing: cb130's twin is built since C-1a/C-2 — the refusal at the six
request roots, the gate an ARMED assertion, `dependent` = 0 by
construction, the #1179 stamp retired) and C-5a (night 3). Open: C-5b
(#1193), #1202 #1203 #1204 #1213. Owner decision (2026-09-05):
only the root fix; gates and census tricks are not fixes. This document
names the root, the invariant that closes it, and the steps with their
gates. Numbers marked *recon* come from `run/local/c-recon-report.md`
(the night's measurement slot, landed 03:15).

Family: #991 (`reverse_iterator<iterator>` decoys), #992 (a second dead
instance keyed on an explicit argument alone), #1066 (`.begin/.end`
`(Reference ?)` cluster, 53 ladder sites), #1067 (`subscript: base has no
type: current`, 9 sites), the closed #1024/#1027 (keys spelled through a
raw alias), #1175 (outer-instance identity in a nested key), #1176 (an
instance filed under the FIRST same-named owner). The C4 experiment
(run/local/b4/c4-notes.md, #991's 08-30 comment) measured the symptom:
a key-time alias peel removes 148 dead functions on cps_interp.cpp alone,
and two std tests plus cb74 live on BYPRODUCTS of the decoy walk.

## 1. The root, corrected

The 08-30 note said "the symbol table keeps ONE alias decl per primary
(no per-instance alias decls)". Read against the code on 09-05 that is
only half true, and the half that is false changes the design:

* **Instances DO own their alias declarations.** `materialize_one`
  grafts the whole substituted instance tree onto the scope tree through
  scope_builder's own visitor — instantiate.cpp:4341
  `register_declaration(st, *inst->tree, outer)` → `register_struct_decl`
  (scope_builder.cpp:462) → `visit_children` of the ClassBody → the
  `TypedefDecl` / `UsingAliasDecl` case (scope_builder.cpp:2538) registers
  `using iterator = int*;` into the INSTANCE's class scope, target already
  substituted. Function-template instances get their block scopes the
  same way.

* **What is missing is dependent-ness flowing through declarations.**
  `Declaration::is_dependent` is stamped at exactly three sites
  (scope_builder.cpp:1291, :1365, :1543) and all three are TEMPLATE
  PARAMETERS. A NameRef is marked `is_dependent` only when EVERY lookup
  candidate is a dependent declaration (resolver.cpp:336). So inside the
  primary `array<T, N>`, the member alias `using iterator = T*;` is a
  plain, non-dependent `TypeAlias` Declaration; the NameRef `iterator` in
  `reverse_iterator<iterator> rbegin()` is not dependent, gets a phase-1
  pin to the primary's alias (resolver.cpp:349), and
  `args_are_concrete(reverse_iterator<iterator>)` (instantiate.cpp:119)
  answers TRUE — it only refuses a NameRef that is `is_dependent` or pinned
  to a `TemplateParam`. The request scan (instantiate.cpp:1400/1430:
  `!has_dependent || args_are_concrete`) then MATERIALISES
  `reverse_iterator<iterator>` from the PRIMARY's body: a decoy keyed
  through the raw alias name, whose body can never lower
  (`iterator_traits<iterator>::difference_type` has no answer). Every
  member of the family is this one gap seen from a different site.

* **The second gap is a pin crossing the template boundary.** substitute's
  copy site (substitute.cpp:410, #472 site 2) drops `resolved_decl` and
  re-pins by DeclKind; `Type` / `TypeAlias` / `Namespace` / `Concept` /
  `Enumerator` pins are CARRIED into the instance (substitute.cpp:441),
  with one hand-written exception, CB-75: a Type/TypeAlias whose owning
  scope IS the primary's class-body scope is dropped so the instance
  re-resolves it (and finds its grafted copy). A template-local alias one
  scope deeper — a nested class's alias, or a function template's
  block-scope `using difference_type = …` (cb74's `push_heap`) — is
  carried, so the instance's NameRef points at the PRIMARY's alias whose
  target is still `T*`. CB-75 is the right rule applied to one scope
  instead of to the template.

The parser's `Ambiguous` machinery is NOT part of the problem (checked
09-05): `resolve_ambiguous` decides on the primary only when lookup
answers by KIND, leaves a dependent shape `Ambiguous`, and re-decides
per instance at instantiate.cpp:4470 — two-phase lookup as the standard
has it. The gap is one level below: the TYPE behind a name, not its kind.

## 2. The invariant

> A declaration is **dependent** when it is a template parameter, or
> when its meaning depends on one: an alias / typedef whose target
> mentions a dependent name; a class, enum or enumerator declared inside
> a template's own scope chain (its identity is per instance); a member
> whose declared type is dependent — transitively.
> A NameRef whose every candidate is dependent is dependent (today's rule,
> unchanged; it now reaches further).
> A dependent NameRef is never materialisation-concrete and never keeps a
> pin across instantiation: the instance re-resolves it in its own grafted
> scopes, where the same name is a concrete declaration (or dependent
> again, for a nested template — and then the rule repeats).

Consequences, each a step below: no decoy can be requested from a
primary's body (C-1); no instance NameRef can point at a primary's
template-local declaration (C-2); every key an instance files spells the
concrete type its own alias names (C-3); the #854 gate becomes an
assertion that never fires (C-4); the mechanisms that only existed to
work around the gap are retired by measurement (C-5).

## 3. What each existing mechanism becomes

| mechanism | where | why it exists today | after the invariant |
|---|---|---|---|
| `Declaration::is_dependent` on params only | scope_builder.cpp:1291/1365/1543 | the only dependent-ness source | the SOURCE stays; C-1 adds the transitive computation next to it |
| phase-1 pin refuses a dependent candidate | resolver.cpp:349 | keeps param NameRefs unpinned | unchanged; now also refuses alias/nested-type NameRefs of the primary |
| `args_are_concrete` / `has_dependent` | instantiate.cpp:97/119 | the materialisation gate | unchanged predicate, now TRUE only for real instances; its "unresolved = dependent" arm stays |
| CB-75 pin drop (primary class body only) | substitute.cpp:425 | the one scope where the gap was seen | subsumed by C-2's general rule; the special case is deleted |
| `mark_dependent_names(st, *inst->tree)` after substitution | instantiate.cpp:4471 | re-resolves what CB-75 dropped | the ONE re-resolution, now covering everything C-2 drops |
| `mark_dependent_names_with_instances` starting at the class scope | resolver.cpp:584 | member-template instances lose their class context (CB-135) | unchanged |
| `reduce_member_alias_args` pass (+ `_all` from constraint.cpp:1569) | instantiate.cpp:2177 | reduces `X<…>::alias` in keys at request time because the alias would otherwise spell itself | **C-5: 4 of its 5 call sites RETIRED** on byte-identical captures (1567 unit+probe, 373 std) — the per-round call at the head of `instantiate_all`, the `fold_intrinsics` call, and both `_all` calls in constraint.cpp; `_all` itself is deleted (no callers). The `run_pipeline` STEP alone reproduces every capture; without it four `static_assert`s of tree_interp/{member_alias_as_template_arg,partial_spec_alias_pack_identity} fail (#494), so the STEP STAYS |
| `alias_reduce_hook` (CB-212) on registry keys | canonical_name.cpp / registry | keys through a raw alias must still hit | **C-5: STOP, kept.** Neutered at its 3 real sites (`spell_with_st`, lower_type.cpp ×2): 133 of 1567 captures move, 98 worse, and `[key-stat]` rises 372→397 / 78→79 / 376→402 — 25 new decoy keys on `keys.in` alone. **C-5a: PARTIALLY RETIRED.** Its `try_reduce_alias_nameref` leg is gone (row below); the whole hook is still STOP — neutered again on top of C-5a's leg, 134 of 1582 unit+probe captures move (67 worse) and 322 of 373 std (235 worse), the dominant shape an ALIAS TEMPLATE the engine leg does not cover (`__iter_move_fn::operator()<I&>` → `__iter_move_fn::operator()<add_rvalue_reference_t<I&>>`, i.e. `try_reduce_alias_template_id`). The three legs that stay are `try_reduce_alias_template_id`, the C-5 depth-cut marker, `try_reduce_decltype_arg` and `try_reduce_plain_alias_tid` (#1027 default-arg fill)  — **C-5b (b): RETIRED.** The per-contract half is gone — `Contract::reduce`, the `registry_key(hook)` / `ir_fill(hook)` / `spell(n, out, hook)` overloads, the `spell_arg_via_hook` leg that consulted it, the `cb212-after-env` residue counter and the `engine spell +CB-212 hook` alternative in the #1049 A7 miss explainer. What made it retirable is #1313's ENVIRONMENT callback (`ArgAliasReduceFn`, installed once per pipeline and answered by the very same `alias_reduce_hook(st)`): every contract already reduced an alias-template argument identically, and the counter that measured the residue read **0 on every one of the 1734 A9 captures**. A9 capture `cpplet.base` vs patched: 172 files move, and after excluding the DELETED explainer line every one is byte-identical except the DBG-only `[instance-member] refused` noise of `tree_interp/reverse_iterator_qname_member_concrete` (16 lines, fewer re-entries); 0 IR bytes, 0 keys, 0 DRIFT moved. The hook itself SURVIVES as the environment's answer and as the two callers' own ENTRY pre-reduction (`spell_with_st`, `lower_type.cpp` `spell_arg`) — those reduce the TOP node, which no arg-position callback sees. |
| `try_reduce_alias_nameref` (3 sites) | instantiate.cpp | a NameRef arg whose alias chain ends in `Cls<concrete>::member` had to be reduced by hand — the engine stopped at the QualifiedName target | **C-5a: 1 of 3 sites RETIRED, 2 STOP.** The SPELLING site (the CB-212 hook's leg) is gone: 92 of 1582 unit+probe and 181 of 373 std captures move, **0 worse** — 88 + 180 of them differ only in the `CPPLET_DBG_CHAIN` `pins=` counter, and the one real move is the #1066 circular alias, which drops 100 `[alias-depth] cut` diagnostics and re-keys `ct<ct<R>::type>` → `ct<R>` at an unchanged 7 instances / 7 keys. The two sites that REWRITE A TREE stay, and the shape proves they are a different mechanism: removing `reduce_template_args_of`'s NameRef arm and the `effective_mapping` reduction turns `size_type(0)` in an instance body into `Placeholder "call target unresolved: size_type (0 args)"` (4 in tree_interp/class_member_alias_template_var alone) and leaves `reverse_iterator`'s `(Field current ?)` untyped — a speller may not type a field |
| `reduce_sibling_alias_template_args` (#517.3) | instantiate.cpp:768 | a substituted body still spells `Rev<iterator>` in the primary's vocabulary | **C-5: STOP** (10 moved, a MISCOMPILE). **C-5a: STOP again**, and now with the mechanism named: 95 of 1582 unit+probe move with 2 worse and 181 of 373 std with 3 worse, and `CPPLET_DBG_KEYS=all` says which contract fails — `[key-miss] head=Rev asked=Rev<iterator> (by scope-walk (member-call receiver))` under `engine spell Rev<It<int>> HIT` / `scope-walk ns=0 • ns=1 • fill-defaults Rev<iterator> miss`. The engine spells it right; the SCOPE-WALK contract does not, because `Alias::PeelNamespaceScope` refuses a class-scope alias HEAD in `peel_under` (cb105). A spelling leg cannot retire it (it also rewrites the substituted tree, which a speller may not) — C-5b  — **C-5b (b): STOP again**, and the residue is now small and named: on the stacked chain 7530c0f3 only **11 of 1734** captures move and **9 of them are DBG-only** (`[instance-member] refused` / `pins=`) — the `Rev<iterator>` shape the row was filed for (`tree_interp/sibling_class_scope_alias_template_arg`) is byte-identical, i.e. the C-5a/C-5b-a engine leg + #1313 DID absorb it. The **2 worse** are a different mechanism each: (a) **#707 positional shadowing** — `tree_interp/sibling_alias_local_shadow`, repro `run/local/1193b-shadow-repro.in` (42 on the chain, exit 1 with the reducer retired): a class-scope alias `it` used BEFORE a function-local `using it = int;` resolves to the LOCAL one, so the rewrite is the only thing implementing [basic.scope.block]'s point-of-declaration here — a LOOKUP gap, not a spelling one, and a speller can never fix it; (b) **class-scope member aliases in a substituted `reverse_iterator` body lose their types** — `tree_interp/member_template_two_instances_pin` gains `(Param n ?)` ×5 and 4 `Placeholder "return object of basic_string<…>: argument has no type"` on `reverse_iterator<__deque_iterator<std::string, allocator<std::string>>>`, i.e. the rewrite is also TYPING member signatures, which is the "a speller may not rewrite a tree" half of this row. Both need a resolver-side fix (the point-of-declaration rule for block-scope aliases, and the class-scope alias head the scope walk still refuses, cb105) before the row can close. |
| `Alias::PeelNone` in `as_registered()` (#405) | canonical_name.h | instance keys were FILED with alias names because the instance's alias could not be peeled | contract decision in C-3 (see §5) |
| `bare_name_alias` Declaration | instantiate.cpp:4424 | unqualified lookup of an instance by its bare name | unrelated to the gap; stays |
| #1024 within-TU alias dedup | scope_builder.cpp:2570 | legal redeclaration of an identical alias | stays; D7 folds merge_program's textual dedup into it |
| `materialize_one reject dependent-key` (#854) | instantiate.cpp | refuses a partially concrete key | DONE #1201: an assertion; the refusal lives at the request roots (`request_key_is_dependent`) |
| the `key_is_dependent` stamp (#1179) | registry / census / ladder | the instrument | RETIRED #1201 — dead once the gate is armed; `--counts` keeps its shape and prints `dependent=0` |

**Recon (03:15, run/local/c-recon-report.md + appendix, instrument
`c-recon-instrument.patch`):** the design's corrected root is CONFIRMED
by measurement. A counter at both `lookup()` exits (a name resolved FROM
a materialized-instance scope TO a Type/TypeAlias owned by a PRIMARY's
scope) reads **0** over 422 681 lookups on the #991 repro, the 114-file
corpus and lookup.cpp / lower_stmt.cpp / cps_interp.cpp — 78 886 land on
the instance's OWN class scope. The debt is one phase earlier, at
`materialize_one` before `registry.add`: keys spelled in the PRIMARY's
alias vocabulary — 40 118 `using`-member hits over the 114-file corpus
(1942 on the #991 repro; ~2 500 per self-interp TU), 750 function-scope
(the cb74 `D` in make/push/pop_heap), 101 nested-class; **zero**
typedef-member, alias-template, nested-enum, injected-class-name. Top
names: `Base` 37 073 (ranges' `using Base = conditional_t<Const, const V,
V>` — a TemplateId target with a dependent argument, by far the largest
shape), `iterator` 1141, `const_iterator` 967, `D` 750, `__iter` 348,
`size_type` 226, `InnerBase` 226, `value_type` 125, `pointer` 113.
Inventory fates measured: `alias_reduce_hook` (4 sites),
`try_reduce_alias_nameref` (3), `reduce_member_alias_args` (1 STEP + 3),
`reduce_sibling_alias_template_args` (#517.3, 1 — the direct compensation
for a substituted body still spelling `Rev<iterator>`) DIE with the
invariant; `args_are_concrete` (9), `try_reduce_alias_template_id` (10 —
alias templates are a language feature), `reduce_typename_member_aliases_
in_template_args` (3), `mapping_binds_dependent_arg` (#854, 1),
`peel_alias_by_name` (6), `peel_alias_target` (2) STAY; `alias_target_scope`
and `bare_name_alias` are unrelated. The sharpest lead: `alias_reduce_hook`
→ `try_reduce_alias_nameref` already chases `pointer` to
`allocator_traits<Allocator>::pointer`, asks `args_are_concrete(target)`,
gets NO and returns nullptr (instantiate.cpp:2141) — while `materialize_one`'s
own `args_are_concrete(NameRef pointer)` says YES and files the key. Two
predicates, one argument, opposite answers; a dependent alias DECLARATION
makes them agree by construction (and covers `array<T,N>::iterator`,
whose `T*` target the reducer never handled).

## 4. Steps

**Measurement rule learned on C-1a's ladder (09-05 05:50):** the whole-
program ladder read 845 = 806 concrete + 39 dependent against the
baseline 866 = 797 + 69 — dependent fell by 30 and 137 decoy functions
vanished, but CONCRETE ROSE by 9, and every one of the nine was a lookup
that HIT on the baseline and MISSED on the patch (`std::move(x)` in five
non-template functions of cpplet's own source; `allocator_traits<Alloc>::
construct` in a real `vector<string_view>::assign<reverse_iterator…>`
instance). The author's per-TU totals had FALLEN (lower_stmt.cpp 191 →
169) and hid a +1 inside `lower_condition`. So: a step's per-TU check
compares the concrete bucket BY FUNCTION (the `(Function …` headers
without the `dependent-key` token, joined with their Placeholder texts),
never totals; a function that gains a concrete Placeholder is a finding
even when the TU's total falls. The likely mechanism: an alias TEMPLATE
(`remove_reference_t`, a member alias like `allocator_traits<Alloc>::
pointer`) became a dependent DECLARATION through its OWN parameters and
a use with CONCRETE arguments inherited the flag — an alias template's
dependence is on its own params only.

Every step: Opus fix agent from a brief, independent adversarial review
(a FRESH reviewer with shape probes), A/B captures against a same-base
`cpplet.prefix` (`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all`), server gate
(unit + FULL std + sweep with TIMEOUT TUs re-run alone + both rungs), the
two-number ladder. **Ladder rule for this family: `dependent` may only
FALL, `concrete` may not RISE** except by a loud conversion explained by
reason and file. Every key movement is a whole-program hazard (#1040).

* **C-1a — dependent aliases.** At scope build, a `TypedefDecl` /
  `UsingAliasDecl` (and an alias template) declared anywhere inside a
  template's scope chain is `is_dependent` when its target mentions a
  dependent name (a NameRef to a dependent declaration, transitively —
  a fixpoint over the scope's declarations in source order, since an
  alias may name an alias declared later in the same class). Expected
  effect: `iterator` in the primary is dependent, `reverse_iterator<
  iterator>` is never requested from the primary, the #991 decoys and
  the #1067 cluster disappear at the source. Instances: the grafted
  alias has a substituted target, so it stays concrete and the
  instance's requests still fire. Gate additions: the `[inst-add]` list
  loses exactly the decoy keys (list them); the two byproduct-dependent
  tests (tests/std/algorithm/search_searcher, tests/std/iterator/
  move_iterator_spaceship) MUST pass — their instances have to come from
  their real call sites; if they do not, that is a real lookup bug to
  fix at the root inside the step, never a park. *Recon provenance:*
  BOTH trace to ONE alias, std/vector:28 `using pointer = typename
  allocator_traits<Allocator>::pointer;`. search_searcher: the decoy
  `default_searcher<pointer, equal_to<void>>` is the ONLY class carrying
  `operator()<int*>`; the correctly keyed `default_searcher<int*,
  equal_to<void>>` has ctor+dtor only, because the substituted
  `search<int*, default_searcher<int*, …>>`'s `searcher` parameter was
  typed with the DECOY's struct (`first_`/`last_` untyped). The instance
  really needed is `default_searcher<int*, equal_to<void>>::operator()
  <int*>`, trigger std/algorithm:3194 `searcher(first, last)` — once the
  decoy is gone the parameter is typed with the real instance and the
  member-template request must fire from that call. move_iterator_
  spaceship: `move_iterator<int*>` already has a typed `base`; the decoy
  only supplied the parameter TYPE `operator<int*,int*>` was substituted
  to — same alias, same fix.
  *Landed 09-05 (night): run/local/1067-report.md.* C-1a's FLOOR, from
  the review: `name_is_dependent_here` walks `find_direct` up the scope
  chain only — no base classes, no using-directives — and a name it
  cannot find counts NON-dependent; an under-approximation (a surviving
  decoy, never a false dependent). C-4 wants the dependent bucket at 0,
  so C-1b/C-2 widen it (bases; a dependent base's members). Function/
  block-scope aliases were EXCLUDED here because their pin survives the
  boundary (C-2); the alias→alias chase in `try_reduce_qname_member`
  caps at 4 hops silently (C-5 makes it loud; #2794 raised the
  cap of plain aliases to 16).
* **C-1b — dependent nested types and members.** A class / enum /
  enumerator declared inside a template's scope chain is dependent; a
  member (static data member, member function used as a value) whose
  declared type mentions a dependent name is dependent. Blast radius is
  the `->is_dependent` consumers (object_class.cpp:88/121/138 answer null
  for a dependent class — correct, no member-access decision on a
  primary; validate_* skip; overload.cpp:599/2220; intrinsics.cpp:299/
  2511/2665; apply_ctad.cpp:855). Each consumer is read before the step
  is armed; a consumer that today DECIDES something on a primary's
  nested type is a finding.
* **C-2 — no pin survives the template boundary.** substitute.cpp's
  policy block becomes one rule: a pin to a dependent declaration, or to
  any declaration owned by a scope inside the primary's template scope
  (class body, nested class, function block), is dropped; the instance
  re-resolves at instantiate.cpp:4471. CB-75's `primary_class_scope`
  special case is deleted (subsumed). cb74's `difference_type` in
  `push_heap` is the pin: the test that fails without this step.
  *C-2 landed 09-05 (night): run/local/1066-report.md.* The predicate is
  `scope_inside_template(const Scope*)` (scope.h); CB-75 and
  `injected.primary_class_scope` are gone; `mark_dependent_aliases`
  covers every scope. One guard the rule made necessary:
  `canonical::AliasExpansionGuard`, a Declaration-keyed re-entrancy cut
  shared by `peel_under` + `spell_impl` and the CB-212 `alias_reduce_hook`
  (without it a PRE-EXISTING decoy becomes a 511-frame stack death;
  `#include <numeric>` alone). It has NO depth backstop by design — a
  silent cap would spell a bare alias name into a key. Still silent and
  pre-existing, for C-5: `try_reduce_alias_template_id_impl` stops at 8
  hops and `peel_alias_target` at 4, both returning the unreduced
  spelling. Not C-2's: `reverse_iterator<const CharT*>` comes from the
  depth-1 decoy `basic_fixed_string<CharT, <expr>>` whose NON-TYPE
  `<expr>` argument escapes the #854 gate, and `is_bare_dependent_name`'s
  SCOPE-2 hatch now accepts a dependent ALIAS as a "pure renaming"
  (`gcd<R>` / `lcm<R>`, pre-existing on both binaries) — both C-4.
* **C-3 — keys spell what the instance's alias names.** With C-1/C-2 an
  instance's alias NameRef resolves to a concrete alias; `registry_key()`
  peels it. Measure with the A9 recipe whether `Alias::PeelNone` in
  `as_registered()` (#405) still changes any capture; if it does not, it
  is retired by the A9 rule (byte-identical AND ladder not worse). If it
  does, the captures that move are listed and the datum stays with the
  reason written down (as `FillGap` was). #1175's outer-instance
  identity and #1176's first-owner mis-filing are measured here: both
  should be closed by the instance's own scope answering (`Other::Box`'s
  primary found through the instance's owner, not by name).
  *C-3 measured 09-05 (night): run/local/1175-report.md + review.* Half
  1, `Alias::PeelNone`: its stated reason (the instance's alias could not
  be peeled) is gone after C-1a/C-2 — the one-line flip to `PeelAny`
  moves 7 of 1923 captures, all improved or diagnostic-only, 0 keys
  removed, no golden moves; not byte-identical, so A9's rule does not
  retire it in a measurement step; nothing worse, so no STOP — it is a
  known pessimisation whose retirement is its own laddered step (the
  measurement is written at the preset). #1175 (1) is ORDER, not
  spelling: the request scan dequeues a nested TemplateId before its
  outer instance exists, so CB-214's `registry.find(outer_canon)` misses
  and the key falls to the owner walk that spells the PRIMARY;
  `spell_owner_class_prefix` was never the wrong site (A9d stands).
  #1176 is the scanner's bare-name `templates` map + #357's
  namespace-only picker; the head's own `resolved_decl` decides. BUT the
  review (REJECT, round 1) found the deeper root both halves land on: a
  member class template's INSTANCE is registered under its BARE canonical
  name in the primary's / namespace scope, so two outer instances share
  ONE Declaration and a receiver typed `Outer<char>::Box<int*>` runs
  `Outer<int>`'s body with a correct, distinct KEY — a loud trap becomes a
  silent wrong body. Round 2 found the real site one phase later: the
  Declarations were never shared (`--dump-instance-symbols` shows a
  `Box<int*>` inside `Outer<int>` AND inside `Outer<char>`) — the IR was
  what collided: `qualify_class_names` (ir/lower_collect.cpp) skipped
  every name containing `<` ("an instance's name IS the key", A6's rule,
  true until the key gained `Outer<int>::`), so two instances were two IR
  classes with ONE name. Now the walk qualifies a class whose owner chain
  is class-template instances by the owners' own names — the key site's
  walk, so key and IR name are one string by construction (verified on
  297 names, 0 exceptions) — `lower_type` gains a qualifier-prefixed
  class probe (before CB-206's ambiguous suffix retry), and the wait is
  bounded by queue PROGRESS so `A<int>::B<char>::C<long>` files its full
  chain. Left: a NON-template nested class of an instance still gets a
  bare IR name (#1190, latent); an ownerless key raised inside another
  primary with no `outer_use_site` (F5) is C-4's. Also C-3's: a non-type argument naming a static member
  spells the member's NAME (`Arr<n>` shared by `Box<int>` and `Box<char>`,
  #1186) — C-3b: a non-type argument is its per-instance VALUE
  ([temp.type]/1), folded from the instance, never from the primary
  (`fold_template_arg_constants` runs on the primary one STEP before
  `instantiate_all`, the wrong layer).
  *C-1b landed 09-05 (night): run/local/992-report.md + review.* ONE src
  file (scope_builder.cpp): a class / enum / enumerator declared inside
  a template's scope chain is dependent by declaration; a class-scope
  member whose declared type (return + params; a data member's type AND
  initialiser) mentions a dependent name is dependent; one fixpoint with
  the aliases (an alias may name a member and a member an alias). Two
  real miscompilations fixed (a nested class through `<untyped>.v`; a
  static member as `ambiguous or unresolved name: n`), 18 goldens re-
  blessed as pure `dependent` markers, per-TU byte-identical on cpplet's
  own source. NOT marked (C-2 already drops their pins): ctors/dtors, a
  template's non-member locals/params. #992 itself is NOT a dependence
  gap — the explicit-TemplateId scan asks `args_are_concrete` about the
  EXPLICIT list only and materialises a mapping leaving the pack unbound
  (`ha<double>` + `V<>`): #854's partially-concrete-key gate, C-4. The
  review found the `Arr<n>` collision turning loud → silent (#1186),
  which C-3b closes in the same landing.
  *C-3b measured 09-05 (night): run/local/1186-report.md + review.*
  #1186 is fixed at the right layer: `materialize_one` folds the instance
  tree with the ONE folder `fold_template_arg_constants` right after
  C-2's re-resolution, and `fold_constants`' `eval` learns a NameRef /
  QualifiedName denoting a constant integral object (via `constant_var_
  initializer`, a 32-deep cycle guard, `narrow_to_builtin`) and `sizeof`;
  spellers untouched; std captures byte-identical. The review widened the
  residue: any initializer `eval` cannot fold — `static_cast<int>(sizeof
  (T))` (the idiomatic spelling), a constexpr CALL, `Other<T>::n + 1` —
  still files the bare NAME key silently on both binaries (#1189), the
  enumerator flavour too (#1187). Cost: the fold on every instance tree,
  ~+10 % compile time on tests/std/map/basic_usage — watched, not a
  regression.
* **C-4 — the gate is an assertion.** Two rules, not one: (a) when the
  ladder's `dependent` bucket reads 0 on the whole-program corpus,
  `materialize_one`'s
  dependent-key refusal becomes an internal invariant violation (loud,
  with the key), not a silent skip. *#1179's finding:* `args_are_concrete`'s
  comment claims an UNRESOLVED NameRef counts as dependent, but the code
  returns TRUE (concrete) for it — the "conservative arm" does not exist;
  C-4 decides it explicitly (an unresolved name in a key is a refusal,
  never a filed key) and fixes the comment. (b) A key is NEVER filed
  holding a NameRef that denotes a per-instance object — a static member
  of a template (a dependent declaration in the primary since C-1b; in
  the instance its grafted twin must FOLD to its value, C-3b, or the
  request is a loud refusal) — the rule #1189's shapes need: an
  unfoldable per-instance argument today files a bare-name key that every
  instance hits. Also from #1179: the stamp's
  `peel_primary_aliases` mode (one notch wider than the gate, so a decoy is
  counted dependent today) becomes redundant once C-1a makes the alias a
  dependent declaration — retire the mode here, proving the two modes
  agree on the whole corpus first.
  *C-4 measured 09-05 (night 2): run/local/991-report.md.* Three of
  four residues closed at their sources (the deduction-guide debris —
  #1191, guides do not PARSE; #992's explicit prefix; F5's ownerless
  request), rule (b) landed (cast + enumerator folds, a loud refusal for
  the rest — #1187 #1189). NOT done, with reasons: "an unresolved NameRef
  reads dependent" was blocked until #1192 and is now ARMED (below);
  residue (ii) `gcd<R, R>` is pinned to the block alias, not the hatch's;
  and the assertion was not armed: the corpus's `dependent` bucket read
  35 and every site was a SCOPE-2 "bare renaming" the #854 gate kept ON
  PURPOSE (`template<class R> using Id = R; Id<T>` requested from a
  primary), so `dependent = 0` == retiring SCOPE 2, believed to cost
  cb130_unique_ptr_array_form.
  **#1201 CLOSED IT (2026-09-06).** The cost was already gone: since
  C-1a / C-2 the instance's grafted body requests the CONCRETE twin
  itself, so cb130 passes with the hatch deleted (`[ran, 712 steps]`).
  The three moving parts, in order:
  1. SCOPE 2 (`is_bare_dependent_name`) deleted. `[key-stat]` on the
     spellers probes 368 instances / 367 keys -> 315 / 315 and 78 -> 73;
     the #1179 pair on keys.in `167 = 132 + 35` -> `132 = 132 + 0` with
     `concrete` unchanged; 53 renaming decoys gone (`unique<FwdIt>`,
     `swap<T1>`, `sort<FwdIt>`, `__swap_fn::operator()<U>`, …).
  2. The refusal moved UP to the request ROOTS, which the trace named:
     **75 701 of 75 701** refused requests on the unit corpus came from
     `materialise_pick` (overload_signature.cpp) — a call resolved inside an
     UNINSTANTIATED PRIMARY body, whose deduced mapping binds that
     primary's own parameters. `request_key_is_dependent` is now public
     (instantiate.h) and asked at all six roots (the picker ×3, the
     instantiator's two queue loops, the late IR-side instantiation, the
     reflection intrinsic). ONE predicate, never two.
  3. The gate ARMED: a dependent key reaching `materialize_one` is a
     loud internal-invariant error ("the tree is unfinished", the #298 /
     #316 channel), not a user diagnostic. Measured 0 rejects over the
     unit (2 115) and full std (872) corpora before arming.
  `mapping_is_identity` (#1036) is NOT subsumed and stays: the dependent
  rule reads an UNPINNED NameRef as concrete on purpose, and 643 unit /
  5 159 std identity requests survive it. The #1179 measurement stamp is
  RETIRED with the hatch (`Instance::key_is_dependent`, `Function::
  key_is_dependent`, `stamp_dependent_key_bodies`, the ` dependent-key`
  token, the `peel_primary_aliases` mode) — proven dead first: 0 stamped
  instances over unit + std + both probes + four self-interp TUs. What
  that costs is honest to state: the peel arm was strictly WIDER than
  the gate (it caught a #991-shaped `reverse_iterator<iterator>` decoy
  that IS filed), so `dependent = 0` is now a construction, not a
  measurement; a returning decoy of that family shows up as a filed
  instance with an unresolvable body in the CONCRETE bucket instead. *Round 3 (the
  SERVER GATE stopped round 2 — the FULL std trapped std/variant/
  visit_basic, `holds_alternative<Value*>` was lost in cps_interp.cpp, the
  variant/tuple machinery was no longer instantiated, two sweep TIMEOUTs
  — none of which the unit suite, nine std dirs or 24 probes had shown):*
  three rules were too WIDE. The explicit-prefix rule (#992) is DROPPED —
  it silenced requests deduction never re-creates (#992 is measured, not
  fixed: the root is running the call's deduction at the request site);
  rule (a) is asked at NON-TYPE positions only and a bare NAME always has
  an identity (as a general predicate it refused `vrun<V, R, …>` whose
  `R` is deduced from a `decltype` over unpinned names); the enumerator
  fold is restricted to PER-INSTANCE enums (folding the namespace-scope
  `subrange_kind::sized` re-spelled an existing key — the #1040 hazard).
  Lesson, again: a widening or narrowing of the request gate needs the
  FULL std in the author's own gate before review — picked dirs and
  probes do not see `std::visit`.
  *C-4 rule (a) ARMED 09-05 (#1192).* The three CONCRETE declaration
  kinds phase 1 left unpinned were each fixed at their own root, not at
  the gate: a LAMBDA CLOSURE type is born in `infer_type`
  (deduce.cpp, the `LambdaExpr` case) after `mark_dependent_names` has
  walked the tree, so the pin is written there; an ENUM type reached
  through an enumerator was pinned at `owning_scope->owning_decl`,
  which is NULL for a scoped enum and the ENCLOSING CLASS for an
  unscoped one, so scope-builder now hands the enum type Declaration to
  every enumerator (`Declaration::enum_type_decl`) and
  `type_slot_of_enumerator` reads that; and a CLASS NAME reached from
  inside a derived class found the BASE class constructors, which
  `collect_from_bases` (lookup.cpp) inherited like ordinary member
  functions and which stopped the scope walk before the class template
  one scope out - constructors are not found by name lookup at all
  ([class.ctor.general]/2), so they are dropped from the inherited half.
  The gate is then `mapping_binds_unresolved_name`
  (instantiate.cpp), one `materialize_one reject unresolved-name <key>`
  line under `CPPLET_DBG_CHAIN=1`, and `args_are_concrete`'s comment lie
  is closed. Cost across the WHOLE unit corpus: ONE test, and it is
  #1194's ill-formed cross-TU `using QT` conflict, where the name is
  AMBIGUOUS and has no identity to have - the same trap, exit 1, one
  Placeholder earlier, and the alternative is giving both TUs one shared
  `Box<QT>` key. `[key-stat]` on the wave's probes: keys.in 368/367 ->
  340/339, qualhead.in 78 -> 73, both Placeholder-clean before and
  after.
* **C-5 — retire the workarounds.** `reduce_member_alias_args` (+ the
  constraint.cpp call), `alias_reduce_hook`, and whatever *recon* §1
  lists as (a) — each by the A9 recipe, one at a time, ladder after each.
  D7 (merge_program's textual alias dedup vs #1024's structural one) is
  the last item of this list.

  *C-5 measured 09-05 (night 2): run/local/c5-report.md.* The A9
  recipe, one mechanism at a time: `reduce_member_alias_args`'s four
  call sites + `_all` RETIRED (the pipeline STEP alone reproduces every
  capture; without it #494's static_asserts fail); the three others
  STOPPED on evidence — `reduce_sibling_alias_template_args` (10 moved,
  a MISCOMPILE), `try_reduce_alias_nameref` (94 moved / 91 worse), the
  CB-212 `alias_reduce_hook` (133 moved / 98 worse, 25 new decoy keys).
  One reading: they are the only code that turns an INSTANCE's own
  `Cls<concrete>::member` alias into the member's type at key time, and
  the ENGINE lacks that leg (`peel_alias_target` stops at a QualifiedName
  target) — #1193 = C-5a, the prerequisite for retiring all three. Both
  depth cuts loud with a marker PER ALIAS DECLARATION (`<alias-depth-
  exceeded:P5@19:1>`; round 1's one shared marker keyed every over-budget
  chain onto ONE instance — the review caught it with two 5-hop chains;
  not a refusal: the type is renderable, only the hop budget declined,
  and a refusal would trap legal code HEAD runs); the cut (4 hops then, 16
  for plain aliases since #2794) pinned by a golden and a two-chain test, the depth-8 one loud but unreached —
  recursion over tests/std/ranges peaks at 3. D7 done: one `alias_decls_equivalent`;
  the textual Opaque key did no work the structural check was not
  redoing; a same-name / different-type alias across TUs is diagnosed by
  neither and traps late (#1194).

  *C-5a landed 09-06 (#1193): run/local/1193-report.md, appendix §8.*
  The engine leg is `canonical::peel_alias_target`'s QualifiedName arm
  plus exactly ONE environment callback (canonical_name.h):
  `MemberAliasReduceFn` → instantiate.cpp's
  `reduce_member_alias_for_key`, which substitutes the PRIMARY's member
  alias with the head's arguments. No instance is asked for and none
  can be: the member alias lives in the primary's body and the head
  carries the arguments, so the answer exists whether or not the
  instance has been materialised, and a speller that could REQUEST one
  would be the #1040 hazard itself. Round 1 had a second callback that
  looked a materialised instance up; on
  tests/unit/tree_interp/vector_of_alias_to_pointer the decoy key
  `reverse_iterator<__detail::alloc_pointer<allocator<char>>::type>` is
  spelled at depth 2 while `alloc_pointer<allocator<char>, void>` only
  reaches the registry at depth 3, so 90 of 1581 captures regressed;
  with the reduce callback in front of it the instance leg then
  answered **0 of 61 063** leg calls over the unit corpus +
  std/{algorithm,vector,string} (round-2 review) and was deleted, with
  deduce.h's `class_decl_for_type` export and the registry half of the
  `run_pipeline` installation. Its round-1 `active.size() >= 8` bound
  went the same way — max active depth is 1 everywhere, and a dead
  SILENT cut that spells a bare alias name into a key is the decoy this
  family removes; what is left is one per-node re-entry set, loud under
  `CPPLET_DBG_KEYS=1`, the same shape as the C-2 guard. Two further
  corrections the measurement forced: the leg is tried BEFORE the alias
  pin (a member alias of a class template is pinned to the PRIMARY's
  declaration, whose target is dependent and stops the peel), and its
  answer is TERMINAL — peeling on took
  `allocator_traits<A>::size_type` → `size_t` → `decltype(sizeof(0))`,
  which no contract can spell, so the arg fell back to the literal
  `size_type` (`numeric_limits<size_type>`, 10 captures). Pins:
  tree_interp/c5a_nested_member_alias_chain (12 nested
  `Tr<Al<L>>::pointer`; exit 1 "resolve loop did not converge" on the
  prefix, 42 here, clang's identity `char************`) and two
  `instantiations` goldens of the same shapes — neuter the leg and both
  regain their decoy keys (`Tr<Al<Tr<Al<char>>::pointer>>`,
  `Rev<Traits<Alloc<char>>::pointer>`). Fates:
  `try_reduce_alias_nameref` 1 of 3 sites retired, `alias_reduce_hook`
  partially retired (that leg), `reduce_sibling_alias_template_args`
  STOP — all three rows in §3. `[key-stat]` unmoved on the three
  probes (368/367, 78/78, 375/374).

## 5. Decisions the steps need (owner)

1. **Keys.** Once an instance's alias peels to its concrete target, is
   there any reason to keep alias NAMES in filed keys (#405)? *Recon:*
   across all 784 `.expected` goldens exactly ONE pins an alias name
   inside an instance key (tree_ir/coroutine_template_promise: `integral_
   constant<size_t, 0>`, and `size_t` is a NAMESPACE-scope typedef, not a
   class-scope alias); none of the 72 `== Instance: … ==` keys does, and
   the four alias-key tests pin the REDUCED spelling. The corpus does not
   defend `Alias::PeelNone` for class-scope aliases at all, so the
   decision rests on #405/#946's reasoning, not on goldens. The candidate
   answer stands: a key is type identity; the alias name was only there
   because the instance's alias could not be peeled. C-3 measures it on
   the capture diff and retires the datum by the A9 rule if byte-identical.
2. **Dependent members (C-1b).** Marking a primary's member functions
   dependent widens "no decision in the primary's body". Anything that
   deliberately resolves inside a primary today (constant folding of
   `sizeof`-free expressions, `if constexpr` pre-evaluation) will show up
   in the full std gate. The step lands with the list of such sites, or
   stops.

## 6. Risks named

* `has_dependent`'s cached flag is inherited verbatim by substituted
  copies (the comment at instantiate.cpp:104); `args_are_concrete`
  re-derives from pins. With C-2 dropping more pins, the re-derivation
  in an instance depends on re-resolution (instantiate.cpp:4471) having
  run BEFORE the instance body is scanned for requests. It does today;
  the step pins it with a test (an alias-typed member template request
  inside an instance).
* A wider dependent set means fewer phase-1 pins in primary bodies. The
  resolver's diagnostics (`validate_undeclared_names` and friends) skip
  dependent shapes already; a validator that starts firing on a primary
  is a regression the unit suite will show.
* Whole-program regressions (#1040): every step re-laddered; a `concrete`
  rise that is not a loud conversion is a STOP.
