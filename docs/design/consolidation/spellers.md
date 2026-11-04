# Family A — canonical-name / instance-key spellers (research, read-only)

## Current corrections (2026-11-04)

The inventory below records earlier consolidation work. Its historical
`std` exclusion is retired by #2308/#2161: declaring namespaces qualify
both template heads and arguments, including `std`. Resolver path entries,
alias-target lookup and IR consumers use that same identity; splitting a
namespace into lookup path components does not remove it from the instance
name stored within that namespace.

For #2266, placeholder non-type arguments use a shared type-and-value
spelling (`Wrap<(long int)1>`). Fixed integral parameters retain their
converted value identity. `decltype(auto)` arguments that denote references
retain entity identity. The engine, shared template-id frame and registry's
allocation-free spelling path ask the same argument policy.


Method: greps over `src/`, every anchor re-verified with `sed -n`; two Explore
sub-sweeps (IR / registry side) plus direct reads. **~200 raw hits classified**
(`canonical::spell` 44 · `+= '<'` 13 · `spell*(` defs 40 · `registry.find*|add`
15 · `module_->classes` scans 35 · `Class::name` reads 58 · `"::"` joins in
`src/ir` 16) → **37 producers, 15 registry key/lookup sites, 12 IR by-name scans,
11 diagnostic-only (excluded)**. 2 probes (both 42) in `…/spellers-probes/`.

## Inventory

Class: (a) registry key · (b) lookup key · (c) scope-walk path component ·
(d) IR class/function name · (e) diagnostic (out of scope).

| site | cls | contract today | deviation |
|---|---|---|---|
| `semantics/canonical_name.cpp:564` `spell_impl` (+`:12` `spell_owner_class_prefix`, `:167` `peel_alias_target`, `:193` `spell_builtin_type`) | a | **THE ENGINE**: peel any non-dependent alias; owner(#657)+ns(#989) prefix in ARG positions; since A1 the two bools are one `Pos` threaded by the recursion, and wrappers / the alias peel spell their child at their OWN `Pos`; `std`/unnamed/inline excluded from the ns walk | reference; the three helpers are shared by all three spellers and agree |
| `instantiate.cpp:79` `spell_with_st` · `:2367` `alias_reduce_hook` + `:2100 :2132 :2206 :2287` `try_reduce_*` | a | engine + CB-212 hook; the hook is the engine's ONLY default-arg completion (#1027) | agrees **#1193 C-5b (b): the per-contract CB-212 hook is RETIRED** — `Contract::reduce`, the `registry_key(hook)` / `ir_fill(hook)` / `spell(n, out, hook)` overloads and the `spell_arg_via_hook` leg that read it are deleted; the reduction reaches EVERY contract through #1313's `ArgAliasReduceFn` environment callback, answered by this same `alias_reduce_hook(st)`. `spell_with_st` and `lower_type.cpp` `spell_arg` still call the hook on their own ENTRY node (an argument-position callback never sees the top node). Byte-identical on the 1734-file A9 capture; `cb212-after-env` read 0 everywhere and the counter is deleted too. |
| `instantiate.cpp:1682` `spell_canonical` | a | fast-path key: `<`/`, `/`>` frame hand-rolled, head = template's bare `text`, args via `spell_with_st` | head never qualified (deliberate); frame = 1 of 6 copies. The sibling hookless wrapper `instantiate.cpp:49` `spell` has **no callers** (dead) |
| `instantiate.cpp:3488` (owner) · `:3525` (#357 ns, only on clash) | a | **post-hoc string surgery on the finished key** | no consumer speller can reproduce either — this is why every lookup carries a synthetic-bare retry |
| `overload.cpp:235` `spell_tid_canonical` | c | hand-rolled mirror of the engine; peels only NAMESPACE/global aliases (cb105); `allow_ns_prefix` defaults **false**, enabled per leg | the #989/#1040/#1043 drift lived in exactly this asymmetry. Its companions `_fill_defaults` / `_arg_strip_filled` are **DONE A4** — two three-line wrappers on `canonical::scope_walk_fill()` / `scope_walk_strip()` |
| `overload.cpp:521-545` (inline, `callee_path`) | c | bare-head + args frame | spells args with the **default** `allow_ns_prefix=false`, unlike its own sibling at `:519` and unlike lookup/resolver — latent #1040-shape asymmetry (probe `qualhead.in` did NOT repro: it is in the code, not yet in a test) |
| `overload.cpp:5289 :5550 :5952` | b | synthesise a BARE TemplateId, re-spell, retry | 2nd frame copy is `overload.cpp:4877-4907` (CB-135: bare head + strip-filled args); these are 3 copies of a de-qualify retry that exists only because of `:3488`/`:3525` |
| `deduce.cpp:97` `spell_instance_key` | b | **DONE A3** — six-line wrapper on the engine under `as_registered(Path, strip_defaults)`; `Alias::PeelNone` (#405 verbatim) + `prefix_real_class_only` (#946: owner prefix only on a real ClassDecl/EnumDecl) | the drift it carried is gone: it now gets the modifier-aware BuiltinType table (`unsigned long` no longer keys as `int`), the ArrayType leg, `decltype` and the NTTP constant fold. `InstanceKeyStyle` is deleted; its three knobs are `Contract::Path` (`Leaf`/`LeafHead`/`Full`) and `Contract::Defaults::Strip` |
| `lookup.cpp:113` `_with_defaults` | b | **DONE A4** — three lines on `canonical::lookup_fill()`. The head truncated to the bare leaf **without** `spell_owner_class_prefix` is `head_verbatim` + `Path::LeafHeads`; the fill at every depth is `Defaults::Fill` + `DefaultsAt::All` + `FillGap::Exact`; the no-primary escape is `Fallback::AsWritten` | the thin engine wrappers `lookup.cpp:45` and `resolver.cpp:22` (name collides with `instantiate.cpp:1682`) agree |
| `lookup.cpp:314-330` · `:371-414` · `resolver.cpp:440-481` (inline) | b/c | three more bare-head+args frames (the 2nd with defaults) | frame copies 3–5; 3rd fill impl |
| `ir/lower_type.cpp:2201` `canonicalize_template_id` | d | head hand-rolled in 3 branches (`:2221` outer-TID owner, `:2232` `preserve_ns`, `:2244` bare leaf); args via `spell_arg` | **`preserve_ns=true` is unreachable** — the only caller is the forwarder `:2197` passing false. (`:2260` `spell_arg` — engine + the same `alias_reduce_hook` — agrees: the CB-212 invariant) |
| `ir/lower_type.cpp:2123` `_with_defaults` · `:2261` `_strip_filled` · `:2256` `spell_arg_strip_filled` | d | **DONE A4** — three wrappers on `canonical::ir_fill(hook)` / `ir_strip()`. The three head spellings were ONE rule plus a `Path`: `head_verbatim` + `Path::LeafHead` (bare leaf at the key's own head, the FULL `a::b::leaf` below it). `template_decl_of_head` is deleted (`FillHead::LeafTypeDecl`) | the two remaining IR heads are `canonicalize_template_id`'s branches, A6. Plus two more hand joins at `:1652`/`:1665` — fallbacks 4 and 5 of a 5-spelling retry ladder (`:1564-1680`) |
| `ir/lower_call.cpp:3423` · `lower_expr.cpp:1452` · `bind_callsites.cpp:1228` | d | `head.text + '<' + args + '>'` for member-template callsites | **three identical copies**, all on the **no-hook** `canonical::spell` — a different arg contract from `spell_arg`; each then suffix-matches with its own `"::"` check (`:3453`/`:1486`/`:1268`) |
| `ir/lower_collect.cpp:83` `cls->name = name_n.text` | d | the ONLY `ir::Class::name` assignment — inherits the instantiator's string | IR class identity IS the semantics key, and is never namespace-qualified (**#1037**) |
| consumers: `instantiate.cpp:3527 :3528 :3547 :4055(add) :4520` + `overload.cpp:4911 :4919 :5282 :5304 :5530 :5537 :5565 :5950 :5966` | b | 14 `registry.find*` + 1 `add`, all on `by_name_` (`instantiate.h:109`) | each is a string probe with 1–3 fallback spellings |
| consumers: `deduce.cpp:996 :1004 :3023 :3113 :3188 :3230 :3265 :3302 :3690 :3694` | b | symbol-table probes; **7 distinct `InstanceKeyStyle` combinations** | the retry ladder IS the drift compensator. Separately, 12 linear scans of `module_->classes` in `src/ir/` — **no string→Class index exists** (`class_ast_to_ir_` is `Node*`-keyed), so the IR never calls `registry.find`: it re-derives the key and scans |

Exempt by design (#1223): the conversion-function NAME speller
`spell_conversion_target` (parser/ast.cpp) — the one speller of the one
encoding (target = the OperatorName's child), called by scope_builder,
lower_collect, `same_operator_name`, instantiate's `spell_operator_name`
and overload's `user_defined_conversion`. It spells SOURCE text, not a
`canonical::spell` preset: scope_builder files the key before any name
resolves, and the engine refuses unresolved names since #1192. Limit: a
by-name probe misses an alias-spelled target (`using A = W; f(A)`).

Adjacent, deliberately NOT in the family: `specialize.cpp:554`
`reduce_arg_once` (structural node matcher — mirrors the engine's reductions but
spells nothing, so a spec/key disagreement is silent) and `merge_program.cpp:26`
`spell` (ODR fingerprint). Class (e), 11 excluded: `validate_{void_usage:42,
narrowing:100,pointer_init:82,189,redefinitions:54}` · `merge_out_of_line_
template_members.cpp:314,351` · `ir/{lower.cpp:116,lower_stmt.cpp:4743,
lower_operators.cpp:2444,dump.cpp:376}` · `fold_variable_templates.cpp:581`.

### Positions × contracts (extra question 2)

| axis | registry key (engine) | scope-walk path (overload) | as-registered (deduce) |
|---|---|---|---|
| TemplateId HEAD | bare (registry buckets under the leaf) | bare | bare — but `lookup.cpp:127` and all 5 IR heads also drop the #657 owner prefix here |
| template ARG | owner+ns qualified | owner+ns qualified | owner+ns qualified (all three since #989 r2) |
| QualifiedName 1st / later comp | owner yes / no; ns never | same | same |
| declarator wrapper `* & const [] () C::*` | forwards ns (defaults **true**) | forwards ns (defaults **false**) — #1040 was a leg that dropped it | same as overload |
| alias peel | ANY non-dependent alias | **only namespace/global-scope** — class-scope alias stays bare (cb105; a09d620 regressed on naive unification) | **none** (#405 — must match the filed string, alias names included) |
| defaults | filled in the AST by `build_mapping` + the CB-212 hook | fill or strip on retry | strip only (`InstanceKeyStyle`) |
| `std` exclusion | in `spell_owner_class_prefix` only, shared by all three; cost of lifting measured at 3 unit failures (989-appendix-r2) | | |

## Evidence

Closed, each produced by one deviation above: **#989** (3 rounds — engine
qualified, the walkers did not; then the wrappers dropped the flag; then the
alias-peel leg), **#1040** (whole-program regression of #989, ladder 976→1048 —
the `QualifiedType` leg dropped `allow_ns_prefix`), **#1043** (the alias-peel leg
~`overload.cpp:290`; 28 residual `allocator_traits` sites in `src/ir`), **#1024**
(redeclared alias → two Declarations → unpinned NameRef → raw-name key),
**#1027** (document-order default fill → decoy key), **#862 #930 #946 #657 #725
#828g3 #856**, CB-110/135/140/167/212/214, **#405 / a09d620**. Still **OPEN**:
**#1021**, **#1025** (`std` exclusion matches ANY scope named `std`), **#1026**
(two TUs' unnamed-namespace `Tok` share one instance under `--program`),
**#1029**, **#1030**, **#1037**. Ladder attribution (recon §2): the night's −35
`member is not a data field` and −~70 `allocator_traits<…>::construct/destroy`
(vs a 17-site baseline) were all this family; 976 → 1048 → **911**.

## Target design

**One speller, one recursion, contracts as data.** Replace the four independent
per-kind tables (`canonical_name.cpp:493`, `overload.cpp:235`, `deduce.cpp:97`,
the five IR heads) with one, moving every axis the copies differed on into (i) a
`Pos` threaded **by the recursion** and (ii) a `Contract` the caller picks from a
named preset. Position — not caller identity — decides qualification, and making
`Pos` a recursion parameter rather than a defaulted bool makes "a leg that
silently drops the flag" (#1040, #1043) unrepresentable. cb105 becomes
`Alias::PeelNamespaceScope`, not a copy; #405 became `Alias::PeelNone`
(**RETIRED 2026-09-05** — the reason for it, "the instance's alias cannot
be peeled", died with C-1a/C-2 of instance-aliases.md; the enumerator and
its branch are deleted and `as_registered()` peels like the registry key.
Measured as a key-move step: 8 of 1940 captures move, 5 of them
`[key-miss]` explainer only, 3 real IR improvements, no golden and no
`[key-stat]` move. Evidence: `run/local/peelnone-appendix.md`).

```cpp
namespace canonical {
enum class Pos : uint8_t { Head, Arg, PathFirst, PathRest, Wrapper };
struct Contract {
    enum class Alias    { PeelAny, PeelNamespaceScope } alias;  // PeelNone retired 09-05
    enum class Defaults { AsWritten, Fill, Strip }                defaults;
    bool qualify_owner_class;   // #657
    bool qualify_namespace;     // #989 — applied only where Pos allows
    // `const PreSpellHook* reduce;` — CB-212, RETIRED by #1193 C-5b (b);
    // the reduction is `canonical::ArgAliasReduceFn` environment (#1313)
};  // presets: registry_key() · scope_walk_path() · as_registered() ·
    //          registry_key_filled() · registry_key_strip()
bool spell(const Node&, const Contract&, std::string& out, Pos = Pos::Arg);
bool spell_template_id(const Node&, const Contract&, std::string& out);
}   // ^ the one "bare head + args" frame that is copied 6x today
```

Preserved as parameters, not copies: class-scope aliases bare in the walk;
deduce's keys alias-verbatim; the head unqualified (`Pos::Head` ignores
`qualify_namespace`); later QualifiedName components bare; `std`/unnamed/inline
excluded inside the one prefix helper; the CB-212 hook as the registry key's
reduction step (RETIRED as a per-contract datum by #1193 C-5b (b): it is now the `ArgAliasReduceFn` environment shared by all three contracts). Folded in separately: the `instantiate.cpp:3488`/`:3525` post-hoc
decorations, which force the three synthetic-bare retries and should become
`Pos`-aware prefixes a use site can reproduce.

**Q1 — a structural key instead of a string? Not as this step.** The key is not
registry-private: instance Declarations live in ordinary `Scope` buckets keyed
`std::string_view` (`scope.h:113`), `ir::Class::name` IS that string
(`lower_collect.cpp:83`), and it surfaces as `type_info::name()`
(`cps_interp.cpp:2713`) — structural means re-keying the symbol table, all 12 IR
scans and 57 goldens, and still needing a renderer. Cheap middle step: intern the
RESULT (`KeyId`) so "two keys that differ" is a comparable value, plus
`CPPLET_DBG_KEYS=1` — on a lookup MISS, re-spell under the other presets and
print which one would have hit. That instrument, not a new data structure, is
what the night lacked. Scale: an 8-line `vector<app::Tok>` probe mints **449
distinct keys**, avg 31 chars, max 75.

## Migration

Gate per step: unit + the changed kind's directory; full std when a spelling
moves; `self-interp-tu.sh` on 3 TUs; ladder + rungs after steps 2, 3, 6.

1. ~~**`Pos`/`Contract` in; engine re-expressed as `registry_key()`**~~ —
   **DONE 2026-08-28**, pure refactor, byte-identical. `canonical::Pos`
   ships with FOUR values, not five: `Head`, `Arg`, `PathFirst`,
   `PathRest`. There is no `Pos::Wrapper` — declarator wrappers
   (`* & const [] () C::*`) and the alias peel spell their child at
   their OWN position, and transparency is the stronger form of the
   sketch's "forwards": a leg cannot name a position that drops the
   qualification, which is the #1040 / #1043 shape. `Contract` carries
   `Alias`, `Defaults`, `qualify_owner_class`, `qualify_namespace` and
   the CB-212 `reduce` hook until #1193 C-5b (b) retired it into the
   shared environment; the position gates the two qualify flags
   (`pos_takes_owner_prefix` = "not `PathRest`",
   `pos_takes_ns_prefix` = "is `Arg`"), so the table above is now read
   off two one-line predicates. All three presets are implemented —
   `registry_key()` is the only one WIRED (the old `spell(n, out)`
   overload expands to it, unchanged for all 37 producers; the
   `spell(n, out, hook)` twin was RETIRED by #1193 C-5b (b) with the
   per-contract hook), `scope_walk_path()` waits for A2 and `as_registered()`
   for A3; `Defaults::{Fill,Strip}` are still caller-side, and asking
   for one makes `spell` return false rather than silently spelling
   as-written (which is why `as_registered()` is unusable until A4).
   Evidence: 6518 `[inst-add]`/`[key-stat]` lines over
   `tests/unit/{instantiations,instance_symbols,symbols,tree_ir}` plus
   10 probes diff clean between the pre- and post-binaries; `keys.in`
   449 distinct keys on both; `1024-key3.cpp` ONE `vector<…>` key; the
   `--dump-tree-ir` of `parser/driver.cpp`, `semantics/lookup.cpp`,
   `ir/lower_type.cpp` and `backends/cps_interp/cps_interp.cpp`
   byte-identical; no `[key-miss]` on `tests/unit/tree_interp`; unit
   suite 1868/0/2, unchanged, no golden moved.
2. **`overload.cpp:235` → engine with `scope_walk_path()`** — **DONE 2026-08-29**
   (A2; `:79`/`:184` fill/strip companions stay for step 4). The
   a09d620 step. Pins `tree_interp/cb105_trait_chain_iterator_alias`,
   `run/local/989rv-*.in`, the #862/#930/#1043 repros; kinds at risk
   `instance_symbols`, `tree_ir`.
3. ~~**`deduce.cpp:97` → `as_registered()`**~~ — **DONE 2026-08-29** (A3).
   `spell_instance_key` is a six-line wrapper: `canonical::spell(n,
   as_registered(path, strip_defaults), out, Pos::Head)`. Two knobs had
   no home in `Contract` and became fields rather than globals:
   **`Contract::Path`** (`Full` / `LeafHead` / `Leaf`) is the old
   `full_head`/`full_args` pair — `Pos::PathFirst`/`PathRest` only order
   components INSIDE a full expansion and cannot say "truncate to the
   leaf" — and **`Contract::prefix_real_class_only`** is the #946
   narrowing (prefix a real `ClassDecl`/`EnumDecl` only), which only
   `as_registered()` may set: an alias the peel cannot resolve (dependent,
   or a chase that bottoms out) still reaches the prefix leg, while the
   other peeling contracts prefix any `DeclKind::Type` and A1 pinned that.
   (Before the `Alias::PeelNone` retirement of 2026-09-05 it was EVERY
   alias that reached the leg under this contract.) `strip_defaults` became
   `Defaults::Strip`, implemented here at every TemplateId depth (the
   Strip half of step 4; `Fill` is still refused). One recursion change:
   a TemplateId's head spells at `pos == Pos::Head ? Pos::Head :
   Pos::PathFirst`, so `Pos::Head` names the head of THE key and a
   nested head stays a path component — a no-op under the two peeling
   contracts (identical qualification answers), and what lets
   `Holder<std::vector<int>>` truncate only its own head. −108 LOC net
   in `src/`. Evidence in `run/local/1049-a3-appendix.md`.
4. ~~**Collapse fill/strip**~~ — **DONE 2026-08-30** (A4). All SIX copies
   (`overload.cpp`'s `_fill_defaults` + `_arg_strip_filled`, `lookup.cpp`'s
   `_with_defaults`, `ir/lower_type.cpp`'s `_with_defaults` +
   `spell_arg_strip_filled` + `_strip_filled`) are three-line wrappers on
   `canonical::spell` under four new presets — `scope_walk_fill()`,
   `scope_walk_strip()`, `lookup_fill()`, `ir_fill(hook)`, `ir_strip()`.
   `Defaults::Fill` lives in the engine's TemplateId leg beside `Strip`.

   The copies **did not agree**, on seven axes, and this step preserved
   every disagreement as an explicit `Contract` datum rather than
   reconciling it — fill/strip decide which registry key is PROBED, so a
   moved key is a bug:

   | datum | the disagreement it names |
   |---|---|
   | `DefaultsAt {All, TopOnly, NestedOnly}` **(RETIRED — A9b)** | WHERE the policy acts. `lower_type`'s fill filled the TOP only (its args went to the plain hooked `spell_arg`); `_strip_filled` stripped only BELOW the top (`spell_canonical` walks the primary's full parameter list, so every top-level default IS in the registered name); everyone else acted at every depth |
   | `FillGap {StopAtFirstGap, Exact}` **(KEPT — CLOSED 2026-09-04, A9b/A9c/A9d)** — it names WHAT a `Fill` does with a parameter list it cannot complete, and the load-bearing half is that `StopAtFirstGap` spells a head with NO primary at all instead of falling back. Retiring it onto `Exact` sends every `::std` head (which has no primary parameter list in reach) through `apply_fallback` → `base_of`, which resets `path` to `Full` and `truncated_leaf` to `Verbatim` and so never reaches the #1172 truncation prefix: `tests/std/algorithm`'s `search_searcher` / `searcher_classes` regress, and 23 of 1492 unit captures move with two real key moves inside them. Re-attempted A9d ON TOP of the landed #1172 root fix — still regresses. Not a candidate again without its own laddered step | `overload` stopped at the first parameter with no default and spelled an over-long arg list as written; `lookup`/`lower_type` FAILED on either. `StopAtFirstGap` also carries `overload`'s empty-spelling rule (`Tmpl<>`'s placeholder arg counts as physically absent) and — the load-bearing half — spells a head with NO primary anyway instead of taking the contract's `Fallback` |
   | `Fallback {AsWritten, Fail, FailAtHead}` **(RETIRED — A9e, 2026-09-08)** | a head with no resolved primary: `lookup` spelled the node plainly, `lower_type` failed. `FailAtHead` is the CB-167 pair's split — an unspellable verbatim head failed the top-level call and spelled plainly below it |
   | `FillHead {LeafNameRef, QualifierFirst, LeafTypeDecl}` **(RETIRED — A9e, 2026-09-08, onto `QualifierFirst`)** | three different ways to find the primary behind a head: leaf-must-be-a-NameRef (`overload`), the QualifiedName's OWN `resolved_decl` first (`lookup`), leaf NameRef whose `Declaration` is a `DeclKind::Type` (`lower_type`'s `template_decl_of_head`) |
   | `head_verbatim` + `Path::LeafHeads` | the five IR heads and `lookup`'s fill emit the head's RAW TEXT — no alias peel, no #657 prefix — unlike the engine's own head. `LeafHeads` truncates EVERY TemplateId head to its leaf (`lookup`), `LeafHead` only the key's own (`lower_type`, `overload`) |
   | `strip_filled_set` **(RETIRED — A9e, 2026-09-08, onto the flag)** | `Strip`'s predicate: the `is_default_filled_arg` flag alone (deduce/A3) vs `template_arg_is_default_filled` — that flag OR the instantiator's LIVE pointer-set (`overload`, `lower_type`) |
   | `fill_strips_nested` + `qualified_name_per_component` **(RETIRED — A9)** | `overload`'s fill also STRIPPED, but only below the top and only until the recursion descended into a filled arg (the `resolved` latch); and it walked a QualifiedName component by component, each at `Pos::Arg` and each peeled on its own, so `std::chrono::seconds` keys as `std::chrono::duration<…>` under it and as a bare `duration<…>` under the engine |

   **Round 2** (review `run/local/1049-review.md`, REJECT) added two more
   data and fixed one moved key. `Contract::Reach` **(RETIRED — A9)** —
   the policy rides only through `TemplateId` (and `QualifiedName` under
   `qualified_name_per_component`), because every copy handed any other
   node kind to the PLAIN speller, so the policy died at the first
   declarator wrapper or alias peel; an in-engine divergence detector
   measured **7630 spellings** that differ across 25 corpus files
   (`std::vector<int, allocator<int>>&` vs `std::vector<int>&`), both
   named pins included. `Contract::TruncatedLeaf` — a `Path`-truncated
   leaf is emitted verbatim (#405/A3) or re-spelled through the NameRef
   leg (overload's fill, which can add the #657 owner prefix); the site
   fires 6846 times in `Respell` mode with 0 divergences, so that one is
   preserved on principle rather than on evidence. The moved key was the
   STRIP wrapper's ENTRY POSITION: `Pos::Head` where the copy's
   non-TemplateId leg used `allow_ns_prefix=true` (`Pos::Arg`), dropping
   the #989 prefix — `Searcher<nn::Cur, …>` → `Searcher<Cur, …>`
   (`run/local/1049rv-l.in`). All six wrappers' entry positions are now
   audited against their originals and pinned by a comment at each call
   site.

   **A9 — three of the nine data RETIRED on evidence.** `Contract::Reach`,
   `qualified_name_per_component` and `fill_strips_nested` were removed one
   at a time, each with its own build and its own A/B against ONE
   `cpplet.prefix` capture: **0 diffs on the 1480-file unit+probe capture
   and 0 on a 306-file std capture** (same recipe, `CPPLET_DBG_KEYS=all` +
   `CPPLET_DBG_CHAIN=1`, so `[inst-add]` / `[key-miss]` / `>>> DRIFT` /
   `[key-stat]` are inside the compared bytes), unit 2013/0/5 at every
   step. With `fill_strips_nested` gone the `in_filled` latch had no
   reader left and the parameter is deleted, so the compiler now proves
   nothing consults it. Net **−116 LOC** in `src/` (40 added / 156 removed).
   The divergences A4 measured are
   REAL but LATENT — 8322 spellings for `Reach`, 1530 for
   `qualified_name_per_component` (`ns::IBox` vs the peeled `Box<int>`),
   3431 for `fill_strips_nested` — and the std capture is what rules out
   a moved key on the three NON-retry presets (`lookup_fill`, `ir_fill`,
   `ir_strip`), whose keys are consumed directly rather than retried:
   14 962 `[key-miss]` and 80 556 `[inst-add]` lines, byte-identical.

   **A9b — `DefaultsAt` RETIRED, `FillGap` KEPT.** Same recipe, one datum
   at a time, each preceded by an in-engine divergence detector (spell both
   answers at every site the datum is reached; the detector is an
   instrument, not part of the patch).
   `DefaultsAt` — only `ir_fill` (`TopOnly`) and `ir_strip` (`NestedOnly`)
   set it; every preset is now `All` and the enum, the field and the
   `TopOnly` revert-to-`base_of` branch are deleted. Detector on the
   baseline tree: 203 349 fires, **730 divergent**, 26 files — 724 under
   `TopOnly`, where forcing `All` makes the nested spelling FAIL outright
   (`common_type_t<M, N>` → `common_type_t` + `false`, because `ir_fill`
   carries `Fallback::Fail` below the top instead of reverting to
   `base_of`), and 6 under `NestedOnly`, where the top-level default is
   stripped (`Searcher<Cur, equal_to<>>` → `Searcher<Cur>`,
   `Inner<char, int>` → `Inner<char>`). All 730 are LATENT: A/B **0 diffs
   on the 1492-file unit+probe capture and 0 on the 230-file std capture**
   (`tests/std/{chrono,memory,vector,functional,map,unordered_map,string,
   optional,tuple,span,array}`), unit 2025/0/5, `instantiations` 49 /
   `instance_symbols` 10 / `symbols` 17 unmoved.
   `FillGap` — **STOP, reverted.** Only `scope_walk_fill` sets
   `StopAtFirstGap`; forcing `Exact` diverges 17 589 times over 233 files,
   and unlike A9's three it is not absorbed: **23 of 1492 capture files
   move**. The mechanism is that `Exact` falls back through
   `apply_fallback` → `base_of` when the head has no primary, losing
   `Path::LeafHead` + `TruncatedLeaf::Respell`, so the CB-135 receiver-key
   rung asks `chrono::time_point<system_clock>` where it asked
   `time_point<system_clock>`. On `run/local/1049rv-l.in` that is a REAL
   key move — `[inst-add] Searcher::operator()<nn::Cur>` becomes
   `Outer::Searcher<nn::Cur, equal_to<void>>::operator()<nn::Cur>` — and
   the emitted IR changes (`1049rv-d.in`'s `Methods` list gains
   `operator()<int*>`). The datum stays.

   **A9c — the deliberate retirement of `FillGap` was ATTEMPTED with the
   owner's key-movement licence (2026-09-04) and STOPPED on a REGRESSION.**
   Evidence and instruments: `run/local/1049-fillgap-appendix.md`; the
   reverted code change is kept, unapplied, as
   `run/local/1049-fillgap-REVERTED-attempt.patch`. Three findings, in the
   order they were established.

   *(a) The option-3 question — "why does the fill lack the primary's
   parameter list there, and can it be made to have it?"* The list IS
   reachable at **16 050 of the 17 710** divergent sites, through the head
   QualifiedName's OWN `resolved_decl` — which is exactly
   `FillHead::QualifierFirst` (`canonical_name.cpp:691-697`). The heads that
   diverge are `Outer::Searcher` / `chrono::time_point`: QualifiedName
   nodes whose LEAF NameRef carries no `resolved_decl`, and
   `scope_walk_fill` looks only at the leaf (`FillHead::LeafNameRef`,
   `canonical_name.cpp:701-709`). But handing the exact walk that list
   does not restore the old spelling — it only MOVES the divergence, from
   17 710 to 2 321, and two of the three survivors are failures the
   current code never produces: a VARIADIC head
   (`std/tuple:19` `template<class... Ts> struct storage;`, 1 312 sites)
   that `n_args > n_params` (`canonical_name.cpp:1219`) hard-fails
   because the exact walk has no pack leg at all, and
   `chrono::time_point<system_clock>` (642 sites) whose second parameter
   default is unspellable, so a spelling that SUCCEEDED returns `false`.
   Both are `FillHead` / pack questions, not `FillGap` ones. **There is no
   byte-identical route.**

   *(b) What moves, measured on 1520 unit+probe + 230 std + the 143
   `tests/std/algorithm` inputs the A9b std corpus was missing.* 72 files
   move. **68 differ ONLY in the `CPPLET_DBG_KEYS` miss-explainer** — 1 312
   changed lines, every one the `scope-walk fill-defaults` rung, every one
   `miss` on BOTH sides, with `--dump-tree-ir` stdout, exit code, every
   `[inst-add]` key and `[key-stat]` byte-identical (`[key-stat]` is also
   unmoved on both probes: 404/403 on `spellers-probes/keys.in`, 408/407
   with ONE `vector<…>` key on `1024-key3.cpp`). **2 improve** and **2
   regress**, and they are the same mechanism seen from opposite sides.

   *(c) The mechanism, and why it is a STOP.* The retirement replaces the
   truncated head (`Path::LeafHead` + `TruncatedLeaf::Respell`) with the
   `base_of` fallback's FULL written path whenever the head has no
   primary. That path is right for a CLASS-nested head and wrong for a
   `::std` one, because the #1025/#989 exclusion means the registry files
   a `::std` class **bare**:

   | head | registry filed | old rung (truncated) | A9c rung (`base_of`) |
   |---|---|---|---|
   | `Outer::Searcher` (class-nested) | `Outer::Searcher<int*, equal_to<void>>` | `Searcher<…>` — **miss** | `Outer::Searcher<…>` — **hit** |
   | `std::default_searcher` (`::std`) | `default_searcher<int*, equal_to<void>>` | `default_searcher<…>` — **hit** | `std::default_searcher<…>` — **miss** |

   The improvement: `run/local/1049rv-{d,l}.in` go from an interpreter
   TRAP to running (`exit 1` → 42 / 0), the `>>> DRIFT: another speller
   hits this key` block disappears, and the member template is filed as
   `Outer::Searcher<int*, equal_to<void>>::operator()<int*>` with its
   `this` parameter and resolved members instead of the owner-less
   `Searcher::operator()<int*>` with `Placeholder "ambiguous or
   unresolved name: first_"` bodies. The regression is the mirror:
   `tests/std/algorithm/{search_searcher,searcher_classes}` go from PASS
   to `[interpreter trap]` on the SAME Placeholder, one instance is LOST
   (`default_searcher<pointer, equal_to<void>>::operator()<int*>`) and two
   keys lose their owner. A lookup that hit now misses ⇒ STOP.

   **The candidate root fix** (not attempted; it is not a `FillGap`
   question): make the TRUNCATED leaf's `TruncatedLeaf::Respell` take the
   #657 owner-class prefix at `Pos::Head` (`canonical_name.cpp:1067`
   already routes it back through the NameRef leg, but the prefix is
   gated off at that position). That yields `Outer::Searcher` for the
   class-nested head AND bare `default_searcher` for the `::std` one —
   the registry's own spelling in both — with no fallback involved. It
   moves the cb105 / A2 landmine and needs its own laddered step.

   **A9d — that root fix LANDED as #1172 (2026-09-04, one file, +29) and
   the retirement STILL does not compose.** The prefix was never "gated
   off": `pos_takes_owner_prefix(Head)` is true, but the Respell branch
   handed the head's LEAF NameRef to the NameRef leg, and that leaf carries
   no `resolved_decl` (the QualifiedName node holds the pin — the
   asymmetry the full-path leg already compensates for), so the #657 guard
   could never fire. Now the truncated leaf takes the prefix from the
   PATH's pin through the ONE `spell_owner_class_prefix`, under the same
   position rule as every other leg; a `::std` head stays bare by
   construction. Measured like an A9 step: 1520 unit + 373 std captures
   (WITH tests/std/algorithm), 2 moved, both the `1049rv-{d,l}`
   improvements; `[key-stat]` unmoved; ladder 859 / 68 231 / 570, census
   identical. Then the reverted `FillGap` retirement was re-applied ON TOP
   and re-captured: `search_searcher` / `searcher_classes` still regress.
   The two act at different sites — a `::std` head has no primary
   parameter list, so with the datum retired it takes `apply_fallback` →
   `base_of`, which resets `path` to `Full` and `truncated_leaf` to
   `Verbatim`, and never REACHES the truncation #1172 prefixes. So
   `FillGap` stays for a REASON (the "spells a head with NO primary anyway"
   half is load-bearing for every `::std` head), not for lack of
   measurement. Residue of #1172's own family, all pre-existing: an outer
   that is a class TEMPLATE needs the outer INSTANCE's identity in the key
   (`Outer<int>::Box<int*>` and `Outer<char>::Box<int*>` share ONE
   instance), three-level nesting was a SECOND site — `materialize_one`
   (instantiate.cpp) took the key's enclosing-class prefix one level up
   (`Mid::Box<…>`) where every lookup rung asks `Outer::Mid::Box<…>`
   (1172b, its own laddered step) — and an alias-typed variable's call is
   #1177 (not a key bug); the second same-named owner's instance filed
   under the FIRST owner's key is #1176. **A measured design fact for
   #1175's remaining half:** routing the key site through
   `spell_owner_class_prefix` fixes both nested shapes but moves 66 of 1520
   captures WORSE (`allocator_traits<allocator<const S*>>::construct<…>`
   collapses to bare `construct<…>`), because the helper REFUSES a
   template primary / materialised instance as owner (the self-nesting
   `span<span<…>::element_type>` guard — a design decision for an ARG
   position's type identity) while a KEY-HEAD owner must be spelled by
   name or it IS the collision the block prevents. The two owner-prefix
   contracts genuinely differ; finishing #1175 = a key-head owner position
   that threads `outer_class_inst`, NOT relaxing the guard.

   **A9e — the remainder: three RETIRED, one STOPPED** (2026-09-08, base
   `34ceca71`). Same recipe, one datum at a time, cumulative, each with its
   own build and its own `diff -rq` against ONE `cpplet.prefix` capture of
   **1711 files** (`tests/unit/{instantiations,instance_symbols,symbols,
   tree_ir,tree_interp}` minus `.skip`, the two spellers probes, the 27
   `run/local/1049rv-*` probes and `1024-key3.cpp`) under
   `CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`, stdout+stderr
   +exit.

   - `Fallback` **RETIRED** onto the ENGINE's own answer — **0 diffs**. It
     had two consumer sites and the presets disagreed at both: a
     fill/strip leg that cannot run re-spells under `base_of`, and an
     unspellable HEAD is `false`. `Fail` (`ir_fill`) and `FailAtHead`
     (`ir_strip`) were each a hand-rolled copy's local convention — CB-167
     is ONE contract split over two C++ functions, and `FailAtHead` existed
     only to rejoin the halves; that is a call-shape fact, not a spelling.
     `apply_fallback` is now three lines and the `!head_ok` branch one.
   - `FillHead` **RETIRED** onto `QualifierFirst` (lookup.cpp's answer) —
     **0 diffs**. The recipe's nominal value, the engine field default
     `LeafNameRef`, was measured FIRST and **REGRESSED**
     `tree_interp/global_qualified_multicomponent_type`
     (`O::DT.TB<int>` → `Placeholder "ambiguous or unresolved name: v"`),
     which is the #1172 asymmetry again: a class-nested head pins the
     QualifiedName NODE and leaves its leaf NameRef unpinned, so a
     leaf-only search finds no primary and the fill silently does not
     happen. `QualifierFirst` SUBSUMES `LeafNameRef` (it reads the same
     leaf when the path has no pin), and `lower_type`'s extra
     `DeclKind::Type` filter asked a question about the DECLARATION, not
     about what the primary of a head is. So the bug the disagreement hid
     was `overload`'s and `lower_type`'s: both could miss a primary that
     is there.
   - `strip_filled_set` **RETIRED** onto the `is_default_filled_arg` flag —
     **0 diffs**. The registry keys the shape `build_mapping` flagged, so
     the flag IS the predicate; the widening to
     `template_arg_is_default_filled` (that flag OR the instantiator's LIVE
     pointer-set of appended TemplateIds, CB-201(a)) made the key depend on
     WHEN it was spelled, which is the same defect C-5a's round-1 callback
     was rejected for. `canonical_name.cpp`'s forward declaration of the
     wide predicate goes with it, so the file no longer reaches into the
     instantiator at all.
   - `TruncatedLeaf` **KEPT — retirement ATTEMPTED and STOPPED.** Onto the
     engine's `Verbatim`: **8 of 1711 files move, all REGRESSIONS**, and
     they are exactly #1172 undone —
     `Outer::Box<int*, eq<void>>::operator()<int*>` keys as
     `Outer::Box::operator()<int*>`, the member template is instantiated
     with no owning class instance and every member lowers to
     `Placeholder "ambiguous or unresolved name: cur_ (1 candidate)"`
     (`instantiations/{c3_second_owner_key,
     nested_class_template_call_operator_key,
     nested_class_template_three_deep_key}`, the three matching
     `tree_interp` receivers, `1049rv-{d,l}`). The other direction —
     `Respell` everywhere — is not a retirement but a deliberate move of
     the #405 as-registered key contract, whose whole point is that the
     dropped components WERE the qualification. The datum names a REAL
     split and stays.

   `[key-stat]` on `run/local/consolidation/spellers-probes/keys.in`
   unmoved at 280/280.

   **Two data remain** on `Contract` and are NOT candidates:
   `FillGap` (measured, KEPT — above) and `TruncatedLeaf` (A9e, above)
   (plus the older `head_verbatim` / `Path` / `Alias` axes, which are A1–A3
   contract identity rather than A4 reconciliation debt).

   Byte-identity verified, not assumed: 1412 A/B captures
   (`tests/unit/{instantiations,instance_symbols,symbols,tree_ir}` + ALL
   `tree_interp` + the two spellers probes + `1024-key3.cpp`) under
   `CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`, stdout+stderr
   +exit — **0 diffs**, so every `[inst-add]` / `[key-miss]` / `[key-stat]`
   line is unchanged. Pins `tree_interp/cb_t45_chrono_seconds_zero`,
   `cb110_auto_chrono_static_chain`, the searcher/#125 tests. Net
   **ZERO** non-comment LOC in `src/` (317 added / 317 removed) plus
   +243 lines of comment — the six copies are gone, but the seven axes
   they disagreed on had to be paid for in engine legs and in the
   documentation of each datum. The reduction the design projected for
   this step assumed the copies agreed; they did not, and that is the
   step's real finding. The saving is structural, not textual: one
   recursion, one place to change a policy, and every deviation named.
   Evidence: `run/local/1049-a4-appendix.md`.
5. ~~**Collapse the 5 inline frames**~~ — **DONE 2026-08-29** (A5).
   `canonical::spell_template_id(head_leaf, args, spell_head, spell_arg,
   out)` (canonical_name.h:224, .cpp:817) owns the frame — the head, `<`,
   the `", "` join, the bail-on-the-first-unspellable-arg discipline and
   `>` — with `template_id_head_leaf()` (the QualifiedName→leaf reduction
   4 of the 5 sites hand-rolled) and `spell_head_verbatim()` (the 2 that
   append the leaf's text instead of re-spelling it) beside it. It takes
   its two spellers as function pointers, NOT a `Contract`, and that is
   the point: the five frames sit on TWO contracts, and merging those is
   A2. Which contract each is on, read off what it spells today:

   | frame | head | args | contract |
   |---|---|---|---|
   | `lookup.cpp:307` (alias-target instance probe) | engine | engine | registry key |
   | `lookup.cpp:363` (defaults-completed retry) | engine | lookup's `_with_defaults` | registry key + Fill |
   | `resolver.cpp:465` (qualified-TID path entry) | verbatim | engine | registry key |
   | `overload.cpp:531` (`callee_path`, qualified head) | verbatim | scope-walk `ns=false` | scope walk |
   | `overload.cpp:4895` (CB-135/CB-140 outer key) | scope-walk | scope-walk strip-filled | scope walk + Strip |

   The `:521` asymmetry is PRESERVED, not closed — closing it is A2's
   call, and a moved key is a bug. It is no longer *inherited from a
   default argument*, though: the site now passes an explicit
   `allow_ns_prefix=false` lambda with the #1040 shape named in a comment
   beside it. Correction to the inventory row above: the LEG is
   reachable — `ns::C<app::Tok>::f(t)` parses as
   `QualifiedName[TemplateId[QualifiedName[ns,C], <app::Tok>], f]`,
   which `spellers-probes/qualhead.in` missed only because
   `std::allocator_traits<X>::f` parses FLAT (bare-NameRef head, the
   sibling leg). `tests/unit/tree_interp/spell_template_id_qualified_head`
   pins it (not the first to reach it — `partial_spec_qualified_arg_not_
   wildcard` and `if_constexpr_concept_id_qualified` already did, per the
   review's instrumented count of 3/1338); the asymmetry still does not change a
   lookup on any shape found so far. `lookup.cpp:363` keeps its fill POLICY at the call site
   (it builds the completed arg vector, then calls the frame) — the
   policy itself moves to `Defaults::Fill` in A4.

   Fixed on the way (the A7 report's finding): `overload.cpp:5288`,
   `:5312`, `:5539`, `:5578` discarded `spell_tid_canonical`'s bool and
   probed the registry with the partial text a failed spell leaves
   behind (`asked=tuple<`, `function<R(`). They now check it. A truncated
   key can only ever MISS — a filed key always closes its `>` — so this
   removes a wasted map probe and a bogus `[key-miss] asked=` report,
   never a hit.

   Evidence: 1206 programs over `tests/unit/{symbols,instantiations,
   instance_symbols,tree_ir,tree_interp}` under `CPPLET_DBG_CHAIN=1
   CPPLET_DBG_KEYS=1`, combined stdout+stderr **and** exit code, diff
   clean prefix vs fixed (see the report for the residue); `keys.in`
   455 instances / 449 distinct keys on both binaries;
   `1024-key3.cpp` still ONE `vector<…>` key; unit suite unchanged.
6. **IR side**: one head for the five in `lower_type.cpp`; delete the unreachable
   `preserve_ns` branch; route the three mangled-name builders through the hooked
   contract. Goldens `tree_ir`; **#1037** becomes a one-line policy change.
7. **`KeyId` + `CPPLET_DBG_KEYS=1`** miss-explainer. 8. **Policy follow-ups, now
   one-liners on `Contract`/the prefix helper**: #1025 #1026 #1021 #1029 #1030.

## Risk

* **cb105 regression** (step 2, the a09d620 shape): `walk_chain` misses instance
  scopes → `Placeholder "call target unresolved: allocator_traits<…>::construct"`
  / `"member is not a data field"`. Measure `placeholder-census.sh` reason counts
  against the dawn dump (44 → −35 over the night for the first; `allocator_traits`
  −~70 vs a 17-site baseline plus #1043's ≥16). Any rise is this.
* **Key splitting** (one type, two keys — #1024/#1027): duplicate `[inst-add]
  key=` lines under `CPPLET_DBG_CHAIN=1`, extra `specialization` entries in
  `instance_symbols`. Measure distinct `[inst-add]` keys on
  `spellers-probes/keys.in` (**449** today) and on `run/local/1024-key3.cpp`
  (must stay ONE `vector<…>` key).
* **Golden churn hiding a real move**: 57 goldens across the four dump kinds
  contain a `<`. Bless per step, read every diff (house rule).
* **Whole-program-only regressions** — #1040 was invisible single-TU; only the
  ladder sees them. Baseline at 9200749b: **rc=0, 911 Placeholders, 65 988 IR
  functions, 608 with Placeholders**; sweep **196/196**; rungs p1–p7 **42**,
  `parser` **42**, `scopes` rc=1 at #1041. Re-ladder after EVERY key-spelling
  change. Co-gates: `CPPLET_DBG_OWNERSHIP=1` census stays at 0 bypasses;
  `CPPLET_PHASE_TIMING=1` for the extra branch per node (~450 spells/trivial TU).

## Size

LOC today: engine 348 · overload 383 (243+104+36) · deduce 212 · lookup ~105 ·
instantiate 102 + hook legs ~250 · `ir/lower_type` head/arg cluster ~230 · 3
mangled builders ~60 · 5 inline frames ~80 · 2 post-hoc decorations ~45 =
**≈1815**. After ~800–900 ⇒ **≈ −900 net**. Migrated: **37 producers** + 15
lookup call sites re-pointed; the 12 IR by-name scans stay until step 7.
Per step — LOC / Opus agent-hours / delegable: 1 ~350 / 3 / yes · **2 ~420 / 6–8
/ Fable-only** (cb105 + a09d620, cross-phase) · 3 ~250 / 4 / yes + adversarial
review · 4 ~350 / 6 / yes · 5 ~120 / 3 / yes · **6 ~300 / 8 / Fable-only**
(`Class::name` is RTTI-observable; #1037) · 7 ~200 / 4 / yes · 8 ~80 / 5 / yes,
one issue each. Total **≈37–41 agent-hours**, ~16 Fable-only. Steps 1, 5, 7 can
run in parallel worktrees; 2→3→4 must be serial — each changes what the next
one's byte-identity check compares against.
