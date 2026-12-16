# Family E — one ICS for IR: constructor, conversion-function and copy/move selection (stage 0)

Research, read-only. Measured on **bb356b81** (2026-12-16) with `make -j8`
binaries; no file under src/, tests/ or std/ was changed. The temporary
instrumentation of §4 lived in a throw-away worktree and is not committed.
Implementation waits for the owner's decision (§5, §7).

Method: every definition in `src/ir/` and `src/semantics/` whose name selects
or ranks (`pick|select|score|rank|prefer|repick|best|viable|conversion`) was
listed with `grep`, opened, and its callers counted; the claims about
deviations were checked by probes against clang++ 16 (`-std=c++23`). The 93
candidate issues (C01 constructor selection 42, C02 conversion functions at
IR sites 34, C07a undiagnosed ambiguity 17) were read through `gh` and every
shape they name was run three ways: clang++, `cpplet --execute`, and
`CPPLET_UNTYPED_STRICT=1 cpplet --execute`. The untyped risk was measured by
an `[ics]` trace at the six IR pickers (§4) over the unit corpus, a 1/8
sample of std and cpplet's own `src/` TUs.

Mention counts on bb356b81 (non-unique, all of `src/`), as the brief quoted
them — all reproduced: `ctor_param_score` 38 (10 files) ·
`pick_constructor` 76 (11) · `pick_constructor_by_types` 31 (9) ·
`convert_arg_via_ctor` 39 (10) · `pick_copy_or_move_ctor` 12 (2) ·
`prefer_{better,forwarding,same_class,self}_ctor_template` 35 (5) ·
`apply_user_conversion` 74 (13) · `conversion_rank` 94 (9). Also
`try_instantiate_ctor_template` 40 (13), `maybe_convert_arg_via_ctor` 37
(10), `select_init_ctor` 33 (6), `select_il_ctor` 28 (6),
`repick_method_by_score` 13 (7).

## 0. Verdict

**The hypothesis holds.** IR lowering chooses constructors, conversion
functions and copy/move constructors itself, and it does so through **37
selection sites** (28 rankers or pickers; 9 gatherers, adapters and proofs,
§2.1) that sit on **two incompatible integer scales** (`ctor_param_score`
0..110 and the method re-pick's −20..+100, [P7] in callable_select.h) plus
about **ten post-pick "prefer_*" patches**, each repairing one
[over.ics.rank] sub-rule after the fact. Semantics has its own, more faithful
ranker (`pick_best`, per-argument dominance) and a third one for
diagnostics (validate_ambiguous_calls.cpp, arithmetic only). One variable
declaration can pass through up to **11** ranking functions (§2.2).

The divergence is observable on one shape: `X(int,long)` vs `X(long,int)`
called with `(short, int)` is ambiguous; the free-function spelling is
diagnosed by semantics, the constructor spelling silently picks
`X(long,int)` because `pick_constructor_by_types` **sums** per-argument
bands (callable_select.cpp:2853, :2872). Same arguments, two answers.

Issues: of the 93 candidates **61 are confirmed in the family** (46 broken,
15 partly broken), **23 already pass** on every shape they name (close
candidates), **9 belong elsewhere** (§3). Of the 61, **35** are decided by a
ranker or candidate-set rule (34 at IR sites, 1 in semantics' ranker), 13 need
a semantic fix the ranker cannot supply, 12 are missing diagnostics, 1 is an
EH residue.

Untyped risk (§4): **small, and of one shape.** Over 4 586 unit tests, 146
std tests and all 215 own-src TUs, an IR ctor or method picker saw an
argument with no IR type in **0.046 % / 0.005 % / 0.013 %** of its decisions
(unit 400 of 879 035; std 13 of 237 141; src 296 of 2 279 530). On unit and
std, every such decision where the untyped argument could change the
outcome (two or more viable candidates) was a **braced-init-list** argument,
which has no type by definition and is ranked by [over.ics.list], not by a
type; own src/ adds **5** non-list decisions in two TUs (overload.cpp,
lookup.cpp), to be named by E2. The large untyped count at
`apply_user_conversion` (17 129 on unit) is 97 % `Placeholder` operands —
sources that are ALREADY loud refusals — and the rest are non-decisions
(no expression, or no destination type) except 7 (unit) / 2 (std) / 0 (src)
silent pass-throughs. The real constraint is a
different one: **the IR `Type` carries neither cv-qualification nor enum
identity** (ir.h `Type`; "The IR carries no cv-qualification"), so an honest
ICS cannot be computed from IR types at all; today's pickers smuggle that
information in through side vectors (`arg_is_const`, `arg_is_null`,
`SemanticBindingVeto`).

Recommendation: **variant (a)** — one ICS engine that every IR site calls —
**with the engine computed on semantic (AST) types and shared with
semantics' `pick_best`**, so that both phases rank with one function. (b)
"decide once in semantics and stamp the node" is the right END state for
user-written calls but cannot be reached first: semantics records no
constructor choice for seven of the eight initialisation forms, the
compiler-generated copies (by-value parameters, returns, throws, aggregate
elements) have no AST node to stamp, implicit special members and inherited
constructors exist only as IR Functions, and today's pins do not survive
instance cloning. §5 has the comparison.

Should the milestone run? **Yes, with stop criteria (§8).** It is the
largest live family in the tracker that sits on ONE contract; the rule set
is closed and written down ([over.match.*], [over.ics.rank],
[over.match.best]); a shared engine already exists in a correct shape on the
semantics side; and the untyped measurement removes the risk the brief named
first. The main risks are different ones: performance (the IR pickers decide
~0.88 M times over the unit corpus), golden churn in ~160 diagnostic goldens
whose wording changes from "no viable" / "aggregate route" to "ambiguous",
and the self-interp rungs, since cpplet's own 215 TUs go through
`pick_constructor_by_types` 0.97 M times (§4, §9).

## 1. Goal and contract

**Goal.** Every place that chooses among constructors, conversion functions
or copy/move constructors, or ranks two candidates, does it through ONE
implementation of [over.best.ics] / [over.ics.rank] / [over.match.best], fed
by ONE candidate-set builder per initialisation rule. A second scale, a
summed score or a post-pick patch is unrepresentable, not merely discouraged.

**Contract** (target; names are proposals):

```
namespace ics {                                   // src/semantics/ics.{h,cpp}
  // One argument, described ONCE at the site.
  struct Arg {
      const Node* ast;          // the expression (for [over.ics.list], null-ptr constants, bit-fields)
      NodePtr     type;         // semantic type, cv and enum identity intact
      ValueCategory cat;        // lvalue / xvalue / prvalue, from value_category.h
      bool        null_ptr_constant, braced;      // [conv.ptr]/1, [over.ics.list]
  };
  // One implicit conversion sequence ([over.best.ics]) — a RECORD, not an int.
  struct Sequence {
      enum Kind { Standard, UserDefined, Ellipsis, List, Bad, Unknown } kind;
      StdConv first;            // rank Exact/Promotion/Conversion + lvalue transform + qual adj
      RefBinding ref;           // none / binds to lvalue|rvalue / cv of the referent / derived-to-base distance
      const Declaration* via;   // the conversion function or converting ctor (UserDefined)
      StdConv second;           // [over.ics.user] second standard conversion
  };
  Sequence implicit_conversion(const Arg&, const ParamType&, Context);   // Context: copy/direct/list/[over.best.ics]/4
  Order    compare(const Sequence&, const Sequence&);                     // [over.ics.rank]: Better/Worse/Same/Unknown
  Verdict  best_viable(const Candidates&, std::span<const Arg>, Context); // [over.match.best] 2.1..2.8, then /3
}
// Verdict = Best{cand} | Ambiguous{set} | NoViable{why per cand} | Undecided{position}
```

Candidate sets are built by one function per rule — `candidates_ctor`
([over.match.ctor]), `candidates_copy` ([over.match.copy]: converting ctors
AND conversion functions in ONE set, explicit filtered by context),
`candidates_conv` ([over.match.conv]), `candidates_ref` ([over.match.ref]),
`candidates_list` ([over.match.list] two phases) — and each yields
templates as DEDUCED-NOT-INSTANTIATED candidates: only the winner is
instantiated (today a ctor template is instantiated before it is ranked, and
the loser is filed as a decoy instance — #1913).

`Unknown` is a value, not a guess: a position whose sequence is `Unknown`
compares `Unknown` against anything except `Bad`, and `best_viable` returns
`Undecided` only when such a position is what keeps two candidates apart.
`Undecided` becomes a loud Placeholder through `require_typed`'s funnel with
the reason `ics: undecided at argument N` — the C5 rule applies: the engine
refuses on the `Yes` half only, never folds `Unknown` into a match or a
rejection.

IR-side the engine is reached through ONE adapter,
`callable_select::select(Kind, Class*, args…) → Verdict`, which maps IR
`Function`s to their declarations (`ast_back`, the instance clone's
ParamDecls) and synthesises parameter types for implicit special members
(`const C&`, `C&&`) and inherited constructors.

## 2. Inventory

Paths are relative to `src/`. `I-n` are IR sites, `S-n` semantics; the
numbering is used by §3 and §7. Counts: 37 IR rows (I-1..I-37) of which
28 decide or rank and 9 only gather, adapt or prove (I-9, I-11, I-12, I-13,
I-15, I-24, I-27, I-33, I-36), plus 13 semantic rows.

Columns: **def** · **callers** (non-comment references minus decl/def, and
the important ones) · **question** · **std rule** · **deviation** ·
**re-decides?** (does it override or duplicate a semantic decision stamped
on the node?).

### 2.1a callable_select (the "#471 one engine" — in fact two scales)

| # | def | callers | question | std | deviation | re-decides? |
|---|---|---|---|---|---|---|
| I-1 | `pick_constructor_by_arity` callable_select.cpp:250 | 1 (lower_class_init.cpp:1801, through `Lowerer::pick_constructor(cls, n)` :1800) → about 4 uses (lower_internal.h:2877, lower_collect.cpp:6306…) | ctor of cls with exactly N params | [over.match.ctor] | Arity only. A second match → null with no diagnosis (:260). Ignores defaults, explicit, types, inherited ctors (`owning_class != cls` :254). | no (semantics records nothing) |
| I-2 | `pick_constructor_by_types` callable_select.cpp:2702 | 20 refs: lower_class_init.cpp:1806/1830/1860/1896 (the 3 `pick_constructor` overloads + `via_conversion`), :6389/:6414/:6551/:6573/:6628/:6644 (`select_init_ctor`), lower_call.cpp:6296/:6349 (`convert_arg_via_ctor`), lower_byval.cpp:2484/:2573 (copy/move), lower_collect.cpp:5251/:5601, callable_select.cpp:576/:703 (recursive UDC probe) | best ctor of cls for IR arg types | [over.match.ctor]/[over.match.copy] + [over.match.best] | **(a) Sums per-arg scores** (`sum += s` :2853; winner `sum > best_score` :2872). A candidate that is better at one arg and worse at another wins on the larger sum: probe `sum_scalar`. The #2532 tie-break (:2899-2930) runs only on EQUAL sums and only between candidates with identical `per_arg` vectors. **(b)** Equal sums with no tie-break → null + `*ambiguous_out` (:2933-2941), unless `special_ctor_may_be_missing`; then the null reads as "the copy route decides" (also :2881-2896). **(c)** `explicit` is filtered only when the caller says so (`allow_explicit` :2746). The three `Lowerer::pick_constructor` overloads always pass `true` (lower_class_init.cpp:1806-1866). **(d)** A template instance is never crowned (`is_template_instance && s != 0` :2849; `allow_udc` skips them :2753). Templates are ranked elsewhere (I-11..I-16). **(e)** Only `owning_class == cls` (:2733). **(f)** An ellipsis argument scores 0 (:2771), plus +1 for a candidate with no ellipsis (:2869). **(g)** Two tiers: the caller runs `allow_udc=false` first and `allow_udc=true` only if that found nothing (select_init_ctor :6389 → :6628). So a candidate with no UDC beats one that needs a UDC at another position, even when the second is better somewhere. [over.match.best] would call that ambiguous. | no |
| I-3 | `ctor_param_score` callable_select.cpp:1591 | 9 refs: :2834 (inside I-2), :1513 (`brace1_aggregate_initialises_param`), lower_class_init.cpp:5444/:5447 (I-14), :5545/:5547 (I-15), :5927 (I-16) | one arg vs one ctor param → int band | [over.best.ics] + [over.ics.rank] | One number per (param, arg). Bands: same-class 110 / 105 (`const C&&`, :1797) / 100 (lvalue→`C&`/`const C&`) / 90 (rvalue→`const C&`) / **80 (`C&&` param, LVALUE arg :1805)** — accepted, should be non-viable per [dcl.init.ref]/5.4.4, so it relies on a copy Function existing to outscore it. AST fallback 90/-1/50/1 (:1711-1762). Same-kind scalar 60/61/65/66 (:2099-2100). Generic accept 30 (:2141). UDC = 0 (:1816), so a UDC sits below every standard conversion **but the second standard conversion is not scored** (it is put back only in I-2's tie-break via `udc_ref_binding_better`). Reference binding takes one ref off both sides (:1604-1607); /3.2.6 cv and /4.4.4 nearest-base are invisible here (they live in I-4). Scales are not comparable with I-8 ([P7]). | no |
| I-4 | `ics_rank_position` callable_select.cpp:2352 | 1 (:2610, inside I-5) | order two tied candidates at one arg | [over.ics.rank]/3.2.5, /3.2.6, /4.4.2-4.4.4 | Runs only after I-2 found equal sums AND identical per-arg bands. Does not touch a pair with different ref-ness (`ra != rb` → 0, :2363-2364). By-value non-class params go to the semantic `BindingVeto::standard_rank` (I-17). | no |
| I-5 | `udc_ref_binding_better` callable_select.cpp:2571 | 1 (:2922, inside I-2) | does `a` beat `b` on the 2nd standard conversion of the same UDC, or by I-4 | [over.ics.rank]/3.3, /3.2.3 | Same UDC only (`ua.via == ub.via` :2591). Refuses (stays tied, so loud) if either side binds a non-const lvalue ref to the UDC prvalue (:2588). Any position that is neither identical nor rankable → false (:2617). Conservative, standard-shaped, but reachable only as a tie-breaker of the summed score. | no |
| I-6 | `brace1_initializer_list_score` callable_select.cpp:2661 | 1 (:2824) | `{x}` arg vs `initializer_list<E>` param | [over.ics.list]/5, [over.ics.rank]/3.1 | Bands 67/68/69 sit in the same sum as I-3. An untyped braced element at a class E → 67 (:2667). Enum arms through AST proof only. | no |
| I-7 | `pick_scalar_conversion` callable_select.cpp:1049 (adapter) / :1125 (engine) | :1059, :1880 (inside I-3's UDC tier), :2192, lower_internal.h:6504/:6532 (`pick_class_scalar_conversion`), lower_stmt.cpp:5627 (var-decl `int i(c)`) | the conversion function of a class to a scalar dst | [over.match.conv] + [over.match.best]/2.1-2.2, /2.4 | **The most faithful IR picker.** Pairwise "beats every other" (:1243-1257, `scalar_conv_better` :1101). Implicit object first (`implicit_object_compare` :1077, ref-qual + cv), then 2nd-standard-conversion rank, then /4.3 float rank, then non-template (:1123). Explicit only for exact/qualification + direct-init (:1188-1191). Name hiding per tier (:1196-1219). Deviation: a tie whose candidates share one IR return type is flagged `unproven` and returns `first` (:1279-1297). The emitter takes `p.first` = **first declared** (lower_internal.h:6711-6714). | no |
| I-8 | `repick_method_by_score` callable_select.cpp:3425 | 5 call sites: lower_call.cpp:2707 (`repick_call_operator`), :5262 (member-call ambiguity recovery), bind_callsites.cpp:2075 (#1309 unqualified member / #1420 free call), :2345 (implicit-this), lower_operators.cpp:5249 (`operator[]`, #2713) | re-pick among same-name methods / free fns by IR arg types | [over.match.best] | **The second scale ([P7]):** value category +10/+5 (:3778-3780), structural +40, promotion +25 (:3819), IL +100/-20 (:3657-3660), penalties -20; **summed** (:3920), strict max or null (:4008). /3.2.3 is a special case only for exactly 2 live candidates that differ only in `T&&` vs `const T&` (:3946-3975). Otherwise an "unrankable temporary" falls back to the pre-S6 legacy pick (:3983-3998). Ref binding goes through the semantic veto (`veto->answer` :3583). | **yes, partly.** Runs when semantics left the call unpinned or IR could not map the pin to the instance clone. The pin exists on the PRIMARY's overload, but `fn_ast_to_ir_` misses (lower_call.cpp:5228-5235). At bind_callsites.cpp:1960-1990 it overrides the IR's own "source-order pick" for calls semantics refused to rank (semantics rejects an untyped arg, overload.cpp:6160-6175, CB-30). |
| I-9 | `repick_candidates` callable_select.cpp:4236 | 4 (lower_call.cpp:2700/:5240, bind_callsites.cpp:2338, lower_operators.cpp:5236) | candidate gathering for I-8 ([P5] tiers) | [class.member.lookup] | Gatherer, not a ranker. Own/inherited tiers, subobject verdicts ([P5b]/[P5c]). | — |
| I-10 | `find_method` callable_select.cpp:4296 | 29 refs (lower_call.cpp ×10, bind_callsites ×8, lower_operators ×8, …) | the method of cls named N by arity / receiver const / ref-qual | [over.match.funcs] (partial) | Types ignored entirely. >1 in the winning const tier → `ambiguous` out-param ([P3]). Arity filter soft ([P2]). Its "ambiguous" is what triggers I-8. | fallback only, when no usable pin (lower_call.cpp:5081-5105 tries `resolved_decl` first; pins are dropped only for qualifier/field-callable reasons, :5112-5157) |
| I-11 | `il_param_provably_unviable` callable_select.cpp:3356 | 1 (:3651) | can `{…}` convert to this `initializer_list<E>` param | [over.ics.list]/2 | Negative proof only; feeds -20 into I-8's sum. | no |
| I-12 | `second_standard_conversion_rank` callable_select.cpp:862 | 15 refs (I-3 :2071, I-6 :2691, I-7 :1164, I-8 :3811/:3848, lower_class_init.cpp:5433/:6015/:6092, lower_internal.h:6461) | Exact / Promotion / Conversion of one scalar→scalar | [over.ics.scs] Table | Shared helper (IR types: no enum identity, so the enum arms read the AST elsewhere). | no |
| I-13 | `conversion_functions_in_hierarchy` callable_select.cpp:1008 | 16 refs (lower_internal.h ×6, lower_stmt.cpp:531, lower_operators.cpp:3278, lower_class_init.cpp:6521, lower_byval.cpp:3864, I-3 :1568) | the candidate set of conversion functions | [over.match.conv]/1, [class.member.lookup] | Gatherer. | — |

### 2.1b lower_class_init.cpp — the ctor cascade and its patches

| # | def | callers | question | std | deviation | re-decides? |
|---|---|---|---|---|---|---|
| I-14 | `select_init_ctor` lower_class_init.cpp:6301 | 7: :7434 (`build_class_ctor_call_block` = var-decl), :9137 (`init_class_from_derived_conversion`), lower_collect.cpp:3913 (global ctor), lower_bodies.cpp:697/:1986 (mem-init), lower_expr.cpp:1078, lower_call.cpp:2440 (`build_class_init_prvalue` = `T(args)` / `T{args}` prvalue) | "the" ctor for an initialisation | [dcl.init]/16.6.2, [over.match.ctor], [over.match.copy] | A **pipeline**, not overload resolution: I-2 (std only, explicit filtered by `init_ctx` :6370) → `prefer_forwarding_ctor_template` (:6451) → `prefer_same_class_ctor_template` (:6460) → `prefer_better_ctor_template` (:6466) → template rescue `try_instantiate_ctor_template` only if nothing (:6478) → `rank_udc_template_against_concrete` (:6557) → copy-init template-only (:6579) → I-2 with `allow_udc` (:6628) → `two_udc` probe (:6644). Each stage can only replace the earlier winner on its own narrow rule. No stage compares the whole set at once. Ambiguity reported only as `!out.ctor && tied` (:6708). | no |
| I-15 | `Lowerer::pick_constructor` ×4 lower_class_init.cpp:1800/:1804/:1825/:1838 | 19 call sites (lower_call.cpp:658/:1721 new-expr, :4036 class-name call; lower_class_init.cpp:7452/:8084; lower_collect.cpp:5239/:5605/:6306/:7294/:7309; lower_bodies.cpp:694/:1660; lower_byval.cpp:2472; lower_internal.h:2877/:2885) | adapters over I-1 / I-2 | — | All pass `allow_explicit=true`. Only the :1838 overload builds a `SemanticBindingVeto`; :1804 (2-arg) has **no veto**, so `T&&`-vs-lvalue stays the 80 band of I-3. | lower_call.cpp:4036 **overrides the semantic CtorDef pin** (comment :4003-4011) and passes RAW `ir->type` (:4031), not `ctor_pick_arg_type`. |
| I-16 | `pick_constructor_via_conversion` lower_class_init.cpp:1891 | 5: :8111 (member init), lower_call.cpp:982/:993/:1766/:1777 (new-expr ×2) | I-2 with `allow_udc=true, allow_explicit=true` | [over.match.ctor] + UDC args | Tier 2 of the two-tier search (I-2 (g)). | no |
| I-17 | `SemanticBindingVeto::standard_rank` lower_class_init.cpp:5696 (+ `answer` / `refuses`) | via `BindingVeto*` in I-2/I-4/I-8; built by `binding_veto` :5774 | semantic rank of a by-value non-class param, and "can this ref param bind" | [over.ics.rank]/3.2.5, /4.4.2 | **Bridge to semantics** (`argument_standard_rank`, overload.cpp:15635). Returns `kRankUnknown` for a reference/class param, a synthesized member (no ParamDecl AST), a dependent type, or an untyped arg (:5700-5750). Used only as a tie-breaker. | no (asks semantics) |
| I-18 | `prefer_better_ctor_template` lower_class_init.cpp:5841 (+ `_for_args` adapter :1869) | 4: :6466 (I-14), lower_byval.cpp:2598, lower_call.cpp:6321, via adapter :8094 / lower_call.cpp:694/:1739 | does an instantiated ctor template beat the crowned concrete ctor | [over.match.best]/2.1, /2.4 | Rescores both with I-3 (:5922-5934). All-arithmetic: per-position better/worse (:5987-6023, correct shape). Class positions: per-position with veto (:6041-6057). **Otherwise a sum with margin 10**: `tf_sum >= crowned_sum + 10` (:6111-6112). Returns `crowned` on any unknown type (:5999). Gate: runs only when `crowned` "converts" somewhere (:5943-5951). | no |
| I-19 | `rank_udc_template_against_concrete` lower_class_init.cpp:5400 | 3: :6557, lower_call.cpp:997/:1781 | template instance with UDC vs concrete UDC pick | [over.match.best]/2.1, /2.4, [over.ics.rank]/2.1 | Per position, but "better" = band difference ≥ 10 (:5411, :5451-5452). Two UDCs into different classes count as indistinguishable, and the non-template is kept (contract lower_internal.h:3229-3246). | no |
| I-20 | `prefer_forwarding_ctor_template` lower_class_init.cpp:5462 | 5: :6451, :8087, lower_call.cpp:674/:1727/:6318 | rvalue class arg: forwarding template `U&&` beats concrete `const X&` | [over.ics.rank]/3.2.3 | Binary patch. Runs only when the crowned ctor binds a class rvalue to a non-`&&` param. The template wins only if it has `&&` at every such position (contract lower_internal.h:3168-3193). | no |
| I-21 | `prefer_same_class_ctor_template` :6269 → `prefer_self_ctor_template` :4401 (→ `prefer_const_rvalue_ctor` :6180) | same_class: 3 (:6460, lower_call.cpp:683/:1733). self: 3 (:5494, :6293, lower_byval.cpp:2533). const_rvalue: 2 (:6291, lower_byval.cpp:2515) | one arg of cls itself: copy/move ctor vs ctor template; const xvalue → `C(const C&&)` | [over.ics.rank]/3.2.3, /3.2.6; [over.match.best]/2.4 | Verdict per template read off the AST before instantiation (`self_ctor_template_verdict`, `ctor_templates_lose_to_self_copy` :4382). Taken only if every template is Better/NotCandidate. | no |
| I-22 | `try_instantiate_ctor_template` :4533 → `try_instantiate_own_ctor_template` :4759 | 10 call sites (lower_class_init.cpp:4647/:5524/:5964/:6478/:8116, lower_operators.cpp:447, lower_call.cpp:969/:1748/:4054/:6441, lower_internal.h:2894) | deduce + pick + instantiate a member ctor template | [over.match.best] + [temp.func.order] | Pass 1 asks **semantic `pick_ctor_template`** (= `pick_best`) over the deducing templates (:5228-5248). No unique winner → **first that deduces in (score, body) order** (:5261-5263): an ambiguity goes undiagnosed. Pass 2 is partial ordering (:5265+). Templates are never ranked jointly with concrete ctors (that is I-18/I-19/I-20/I-21). | no (semantics is asked, IR owns the decision) |
| I-23 | `pick_il_constructor` :2042 / `select_il_ctor` :2150 | pick_il: 1 (:2163). select_il: 12 call sites (lower_class_init.cpp:518/:2767/:8040, lower_collect.cpp:4291/:7699, lower_stmt.cpp:2640/:4735/:5522/:5683, lower_call.cpp:720/:1800) | [over.match.list] phase 1 | [over.match.list]/1.1 | **No overload resolution among IL ctors**: a second IL ctor → null (`if (match) return nullptr` :2062). **No `explicit` check** (probe `explicit_il_copy_list` runs). Element viability is one-sided: an untyped element is admitted (:2106); a class E always admitted (:2129-2137). | no |
| I-24 | `ctor_param_provably_unviable` :6799 / `no_ctor_provably_viable` :6870 | 1 / 1 (:6963) | negative proof for P0960 paren-aggregate fallback | [dcl.init]/16.6.2.2 | Proof only. | no |
| I-25 | `try_instantiate_conversion_template` :3801 | 2 (lower_internal.h:3030, :6516) | `template<class T> operator T()` for dst | [temp.deduct.conv], [over.match.conv] | Instantiated only when no non-template function yields dst exactly (lower_internal.h:6411-6415). | no |

### 2.1c lower_byval.cpp / lower_call.cpp / lower_internal.h — copy/move and conversion emitters

| # | def | callers | question | std | deviation | re-decides? |
|---|---|---|---|---|---|---|
| I-26 | `pick_copy_or_move_ctor` lower_byval.cpp:2345 | 6: :1587, :1614, :1850, :2019, :2083, :2643 (all inside the `own_into` funnel) | copy/move ctor for a by-value slot (param, return, var copy-init, aggregate element) | [class.copy.elision]/3, [over.match.ctor]/[over.match.copy], [dcl.init]/16.6.2 | Builds a one-type **probe** that encodes category (bare = lvalue, `&&` = rvalue, :2357-2405). Picks with **explicit allowed** (`pick_constructor(cls,{probe})` :2472, no veto). Then patches: explicit → re-pick without (:2483-2501), "otherwise the explicit pick stays" (:2480); `prefer_const_rvalue_ctor` (:2515); `prefer_self_ctor_template` (:2533); derived-source re-pick with veto (:2573); `prefer_better_ctor_template` (:2598). Four sequential patches after the first pick. | no |
| I-27 | `copy_move_pick_trusted` :1393 / `ctor_template_may_outrank` :1334 / `derived_glvalue_selects_other_ctor` :1568 | 1 (:1669) / 1 (:1394) / 2 (:1692, lower_stmt.cpp:6471) | is I-26's pick trustworthy enough to report "deleted"? / would the derived source select another ctor? | — | Meta-predicates **about the picker's own blindness** (a template it cannot see may outrank, :1320-1333). Evidence that the pick is known to be approximate. | no |
| I-28 | `apply_user_conversion` lower_internal.h:6580-7065 | 36 call sites (lower_expr, lower_binary_op, contextual_convert ×3 each; lower_var_decl, lower_return, lower_call_args, lower_new_expr, lower_overloaded_bin_op ×2; `convert_argument_via_user_function` lower_byval.cpp:726/:746; …) | run the source class's conversion function to dst | [over.match.conv], [over.match.ref], [over.match.copy]/1.2 | Scalar dst → I-7 (good), but an `unproven` tie → first declared (:6711-6714). Class dst: conversion functions only. Derived-yielding ones are asked only when none yield dst (:6918-6956). Among several yielding: `pick_by_implicit_object` (:6234), **const-match else `cands.front()` = declaration order** (:6236-6240), with no 2nd-standard-conversion comparison and no ambiguity. Reference dst: same-ref-kind tier, then other-kind tier (:7013-7014). **Converting ctors of dst are never in this set.** | no |
| I-29 | `convert_via_source_conversion_fn` lower_call.cpp:5857 | 11 call sites (lower_class_init.cpp:7533, lower_collect.cpp:3937, lower_bodies.cpp:614/:1106/:2185, lower_expr.cpp:333, lower_call.cpp:1012/:1885/:2477/:6428) | class→class through the source's conversion function | [over.match.copy]/1.2, [dcl.init]/16.6.3 | **Ctor-first tiering.** Contract (lower_internal.h:4860-4866): asked "only once its own constructor selection found NOTHING — so a viable constructor keeps the call". [over.match.copy] puts both in ONE set: probe `conv_vs_ctor` (clang ambiguous, cpplet runs the ctor). At a reference param the leg is skipped (`!ref_type`, lower_call.cpp:6427). | no |
| I-30 | `convert_arg_via_ctor` lower_call.cpp:6063 (+ guard `maybe_convert_arg_via_ctor` lower_internal.h:4915, 25 call sites) | 2 direct (lower_expr.cpp:2458, lower_internal.h:4936) | converting ctor for an argument / return / operand | [over.match.copy]/1.1, [over.best.ics]/4 | I-2 with `allow_udc=false` (:6296, correct for /4). Then forwarding + better-template patches (:6318-6324), the blocked-explicit probe (:6349), I-29 (:6428), template rescue (:6441). | no |
| I-31 | `pick_by_implicit_object` lower_internal.h:6234 | 4 (:6951, :6957, :7013, :7014) | choose among conversion functions yielding the same class | [over.match.best] on the implicit object param | Const match else first declared (see I-28). | no |
| I-32 | `pick_builtin_operand_conversion` lower_internal.h:6136 → `builtin_operand_conversion::pick` (shared with semantics, #1685) | 3 (lower_internal.h:7202, lower_operators.cpp:2300, lower_expr.cpp:2479) | scalar a class operand of a built-in operator converts to | [over.match.oper]/3.3, /7, [over.built] | Two rules, not overload resolution over the built-in candidates: (1) exact the other operand's type; (2) the unique scalar conversion. Otherwise null (caller leaves the operand) (comment :6112-6124). | no — **one implementation shared with semantics** (good) |
| I-33 | `repick_call_operator` lower_call.cpp:2693, `prelower_repick_args` :2712 | 2 (:3594, :3662) / 5 | I-8 for `operator()` after `find_method` tie | [over.call.object] | Adapter. prelower pushes `nullptr` types for null/unlowerable args (:2729, :2737). | fallback when unpinned |
| I-34 | `semantic_assign_pick` bind_callsites.cpp:445, inside `resolve_binary_op_target` :484 | 4 (:794, :824, :1473, :1550) | `operator=(const T&)` vs `(T&&)` when unpinned | [over.ics.rank]/3.2.3 | Asks the semantic predicate. Silent → "historical tie-break": exact IR-type match, then `first_param_ref_kind` (:770-870). | fallback when unpinned; reversed candidates use the pin only (:492-497) |
| I-35 | `select_overload_by_target` lower_expr.cpp:4702 | 1 (:4547) | [over.over] for an unpinned overload-set name | [over.over] | Exact IR function type only. A tie → null. Templates not considered (only `DeclKind::Function` with an IR Function). Semantics has its own `select_function_by_target` (overload.cpp:20409, 7 callers). | **duplicates** the semantic [over.over] pass for names it left unpinned |
| I-36 | `standard_conversion_between` lower_operators.cpp:4236 | 2 (lower_expr.cpp:2514, lower_call.cpp:6000) | does a standard conversion A→B exist (AST categories) | [conv], [expr.cond]/4.3 | Existence only (No/Yes/Unknown). | no |
| I-37 | `resolve_call_target_free` bind_callsites.cpp:1621 | (binding pass) | callee of a free call when semantics left it unpinned | [over.match.best] | Name lookup + `arity_ok` window (:1864-1876) + **source order**, overridden by I-8 only on a strict best (:1960-1990). | fills gaps only (uses `resolved_decl` first, :1629-1630) |

### 2.1d Semantics-side rankers (the reference implementations)

| # | def | callers | role | notes |
|---|---|---|---|---|
| S-1 | `conversion_rank` overload.cpp:4140 (fwd decl :1877) | many | one arg-type → param-type rank: Exact 0, CvAdjust 10, Promotion 20, Conversion 30, User 40, Ellipsis 50, Incompat -1 (:1570-1581) | lower = better; an integer ladder |
| S-2 | `rank_args_vec` overload.cpp:6098 | pick_best | per-arg ranks of a concrete candidate | **An untyped (uninferable) arg rejects the candidate** (`kRankIncompat`, :6160-6175, CB-30). That makes semantics leave the call unpinned, and IR's I-37/I-8 then decide it on their own scale. |
| S-3 | `rank_template_candidate` overload.cpp:7676 | pick_best | same for templates after deduction | — |
| S-4 | `pick_best` overload.cpp:8739 | `resolve_callee` :13478, operators, `pick_ctor_template` … | [over.match.best] | Keeps `ranks` per arg (:8783-8785). Per-position `compare_ics` (:9376) with the /3.2.6 cv, /4.4.x, /3.3 refinements; dominance `conv_dominates` (:9514-9531); templates as a later tier (:9570). The closest thing to the standard in the tree. Still picks B in `sum_vs_perarg_fn` (clang: ambiguous); /3.2.3 apparently not part of the per-position compare for `S&&` vs `const S&` on a prvalue. Root cause UNVERIFIED. |
| S-5 | `pick_ctor_template` overload.cpp:25113 | 1 (lower_class_init.cpp:5245) | `pick_best` over ctor TEMPLATES only | IR's only use of the semantic ranker for ctors |
| S-6 | `argument_standard_rank` overload.cpp:15635 | 3 (:6191, :15766, lower_class_init.cpp:5753) | S-1 for one by-value arg | IR bridge (I-17) |
| S-7 | `user_conversion_exists` overload.cpp:25531 | ~20 (traits; lower_expr.cpp:297 for [expr.cond]/4) | the ONE best conversion fn OR converting ctor | Has the combined [over.match.copy] set semantically, but answers existence/trait only. IR does not use it to select. |
| S-8 | `probe_construct` overload.cpp:21804 | 7 (traits, defaulted-member deletion) | is `T(args)` constructible | Ctor walk with `best_usable` / `best_deleted` single rank (`deleted_wins` :21556) + `pick_best` for trivial/nothrow ties (:21578-21583). A third ctor ranker, traits only. |
| S-9 | `maybe_instantiate_template_ctor` overload.cpp:19315 | 1 (:21237) | pre-instantiate a ctor template for a var-decl | **Instantiates without recording a pick** on the node. |
| S-10 | `pick_implicit_assignment` overload.cpp:26018 | 5 (incl. IR bind_callsites.cpp:1443) | implicit copy/move `operator=` | Shared with IR. |
| S-11 | `better_free_operator` overload.cpp:17830 | 1 (:17967) | member vs free operator | H6 enum special case. |
| S-12 | `ics_rank` / `better` validate_ambiguous_calls.cpp:96 / :424 | the validator | arithmetic-only ICS rank + correct "not worse anywhere, better somewhere" dominance | **A third ranker.** Arithmetic types only, diagnostics only. |
| S-13 | `select_function_by_target` overload.cpp:20409 | 7 | [over.over] | IR duplicate: I-35 |

---


### 2.2 Call graph — how many scorers one initialisation passes through

Notation: `→` calls, `⟶?` only if the previous stage returned null / tied.

**A. Variable `T t(args)` / `T t{args}` / `T t = e;`** —
`lower_var_decl` (lower_stmt.cpp:5207) → `build_class_ctor_call_block`
(lower_class_init.cpp:7321; called from lower_stmt.cpp:5399/:5543/:5666/:5670):
1. braces: `select_il_ctor` (I-23) first;
2. `select_init_ctor` (I-14):
   - I-2 (I-3 per arg, I-6, the I-17 veto; tie → I-5 → I-4 → I-17
     `standard_rank`);
   - I-20, then I-21, then I-18 (I-3 again plus margin);
   - ⟶? I-22 (S-5 `pick_best` over templates; else first-deducing);
   - I-19 (margin);
   - ⟶? I-2 with `allow_udc` (I-3's UDC tier → `has_converting_ctor`
     → **recursive I-2** :576/:703, and I-7 :1880);
3. ⟶? I-29 → I-28 → I-31.

Separately, a scalar destination from a class: lower_var_decl → I-7
(lower_stmt.cpp:5627). Copy-init from the same class → own_into → I-26.

**Count: one var-decl can pass through up to 11 distinct ranking
functions on two scales, plus the semantic `pick_best`.**

**B. `new T(args)` / `new T{args}` / placement** — `lower_new_expr`
(lower_call.cpp:491) holds **two private copies** of the cascade
(placement :625-1015 and regular :1700-1890):
- `pick_constructor` (I-15 → I-2 with veto) → I-20 → I-21 → I-18 →
  I-23 → I-22 → I-16 → I-19 → I-29.
- It does **not** go through `select_init_ctor`. The order is different,
  and there is no `allow_udc=false` `two_udc` probe. The comment at
  lower_call.cpp:2418-2438 records the same divergence once fixed for
  `build_class_init_prvalue` ("the pick differed BY CONTEXT").

**C. Member / base mem-initializer** — `build_ctor_mem_init_prologue`
(lower_bodies.cpp:392) → I-14 (:697 / :1986), or bare I-15 (:694, a
non-ArgList holder). Separately, `emit_member_ctor_call`
(lower_class_init.cpp:8004) has **its own cascade**:
I-23 (:8040) → I-15 (:8084) → I-20 (:8087) → I-18 (:8094) → I-16
(:8111) → I-22 (:8116). No I-21, no I-19.

**D. `T(args)` / `T{args}` prvalue (functional cast, temporaries)** —
`build_class_init_prvalue` (lower_call.cpp:2299) → I-14 (:2440), then
I-29 (:2477). Exception: a call-by-class-name **inside a member body**
→ `lower_call_expr` :4009 **drops the semantic CtorDef pin** → I-15
(:4036, raw IR types, no veto) → I-22 (:4054).

**E. Function-call argument to a class parameter** — `lower_call_args`
→ `pass_arg` (lower_byval.cpp:783):
- same class → `own_into` → I-26 (4-5 sequential patches);
- other type → `maybe_convert_arg_via_ctor` → I-30 (I-2 std-only → I-20
  → I-18 → explicit probe → I-29/I-28 → I-22);
- class source to non-class param → `convert_argument_via_user_function`
  (lower_byval.cpp:668) → I-28 (→ I-7).

The callee itself came from semantics (`resolved_decl`), or from I-37 /
I-10 → I-8 when unpinned.

**F. `return e;` / `throw e;`** — `lower_return` → I-28 (scalar or
unrelated class), or `own_into` → I-26 with `InitCategory::Rvalue`
([class.copy.elision]/3), or I-30 for a converting ctor.
`copy_move_pick_trusted` (I-27) decides whether a deleted pick is
reported.

**G. Built-in operator with class operand** — `lower_binary_op` /
`lower_unary_op` → `convert_class_operands_for_builtin`
(lower_internal.h:7139) → I-32 (→ shared `builtin_operand_conversion::pick`)
→ I-28. Overloaded operator: semantics pins it.
`lower_overloaded_bin_op` (lower_operators.cpp:285) only converts the
operands (I-30, and I-22 at :447 for the CB-183.d assignment). Unpinned
`operator=` → I-34; unpinned `operator[]` → I-10 → I-8 (:5249).

**H. Contextual bool / switch / integral** — `contextual_convert` /
`contextual_to_integral` (lower_stmt.cpp:517) → I-28 → I-7.

**I. Copy into a by-value slot / aggregate element** — `own_into`
(funnel) → I-27 `derived_glvalue_selects_other_ctor` → I-26;
`own_converted_aggregate_element` → I-28.

**J. `[expr.cond]` class arms** — `convert_class_conditional_arms`
(lower_expr.cpp:243) → S-7 (existence) + I-36 + I-30 in probe mode +
I-32.


### 2.3 Where IR decides AGAIN what semantics already decided

Semantics stamps a constructor choice on a node for ONE shape only, and
records no choice for every other initialisation; so most IR picks are not
re-decisions but the ONLY decision. The real re-decisions:

| site | what semantics decided | what IR does |
|---|---|---|
| I-15 at lower_call.cpp:4036 (class-name call inside a member body, `S(v + n)`) | `resolve_callee` → `pick_best` pinned a CtorDef (overload.cpp:13478 / :13532) | drops the pin on purpose ("don't trust the resolver-pinned target", lower_call.cpp:4003-4011) and re-picks with raw IR types and no binding veto |
| I-8 `repick_method_by_score` (member-call recovery lower_call.cpp:5262) | pinned the overload on the PRIMARY template's member | the pin does not map to the instance clone (`fn_ast_to_ir_` miss, lower_call.cpp:5228-5235), so IR re-ranks on its own scale |
| I-8 / I-37 at bind_callsites.cpp:1960-1990 | REFUSED to rank: an uninferable argument rejects the candidate (S-2, overload.cpp:6160-6175, CB-30) | ranks the same candidates by source order + I-8's sum |
| I-22 `try_instantiate_ctor_template` | `pick_ctor_template` (S-5 = `pick_best` over ctor templates) is asked | on no unique winner IR takes "the first that deduces" (lower_class_init.cpp:5261-5263) — an ambiguity semantics would report goes undiagnosed |
| I-34 `semantic_assign_pick` | asked first | on silence, the "historical tie-break" (exact IR type, then ref kind, bind_callsites.cpp:770-870) |
| I-35 `select_overload_by_target` | semantics has its own [over.over] pass (`select_function_by_target`, overload.cpp:20409) | a second, exact-IR-type-only [over.over] for names semantics left unpinned |
| S-7 `user_conversion_exists` / S-8 `probe_construct` | build the [over.match.copy] set and a ctor ranking for TRAITS | IR never asks them when it selects; the trait and the pick can disagree (#2928: `__is_constructible` true while the copy itself is refused) |

### 2.4 Probes (clang++ 16 is the second opinion)

| probe (shape) | standard / clang | cpplet | route |
|---|---|---|---|
| `sum_scalar` — `X(int,long)` vs `X(long,int)` from `(short, int)` | ambiguous | **picks `X(long,int)` silently** (exit 42) | I-2 sums 30+65 > 60+30 |
| `sum_scalar_fn` — the same as free functions | ambiguous | "call to 'f' is ambiguous" (correct) | S-4 `pick_best` |
| `sum_vs_perarg` — `X(S&&,bool)` vs `X(const S&,int)` from `(S{}, 7)` | ambiguous | picks `X(const S&,int)` | IR ctor picker |
| `sum_vs_perarg_fn` — the same as free functions | ambiguous | **also picks** the second | S-4 misses /3.2.3 on this pair — a semantic-ranker defect, not yet filed |
| `conv_vs_ctor` — `A a = b;` with `A(const B&)` and `B::operator A()` | ambiguous ([over.match.copy]) | the constructor runs (exit 41) | I-29 ctor-first tiering |
| `explicit_il_copy_list` — `V v = {1,2,3};` with `explicit V(initializer_list<int>)` | ill-formed | runs (exit 42) | I-23 has no explicit filter — not yet filed |
| `move_only_lvalue` — `M b(a)` with only `M(M&&)` | ill-formed | diagnosed (correct) | the implicit deleted copy wins at 100 over 80 |
| #2035 — `B b = ip;` with `B(bool)` and `B(double*)`, `int* ip` | `B(bool)` | `B(double*)` (exit 50) | I-3 scores any pointer→pointer 60 |

## 3. Issues — 93 candidates against bb356b81

Method: every shape named in each issue was run through clang++ 16 (`-std=c++23`: exit code, or `CE:` and the first error), then `cpplet --execute` plain and under `CPPLET_UNTYPED_STRICT=1`; about 110 repros were written where the issue gave only prose. The repro files are scratch (run/local/ics0/repro, not committed); each row names its shapes. Where clang and the issue disagreed, the standard decided (#837).

**STRICT changed no exit code anywhere.** It changes only the message: #2002, #2738 and #2764 get a compile-time "untyped operand" error instead of the run-time refusal. Both exit 1.

Sub-tags. **ICS**: an IR picker of §2.1 makes the wrong decision, and one correct candidate-set + [over.ics.rank] engine at the IR sites fixes it. **ICS-S**: the same, but the decision is the semantic ranker's (S-1/S-4). It is fixed only if that one engine also serves semantics. **SEM**: needs a typing, deduction, lookup or declaration fix even with a perfect ranker. **DIAG**: only a missing diagnostic; the owner is named.
"rt-Placeholder" = loud only at RUN time, as a `Placeholder` trap, with no compile-time diagnostic.

| # | fam | class | sub-tag | site (fn file:line) | missing rule | evidence (exit codes / output vs expected) |
|---|---|---|---|---|---|---|
| 286 | C01 | BROKEN (umbrella) | ICS | I-2/I-3 `pick_constructor_by_types` callable_select.cpp:2702 / `ctor_param_score` :1591 vs S-1 `conversion_rank` | one ranking source; [over.match.best]/2.1 | audit item = this milestone; `sum_scalar.in` 42 vs clang ambiguous |
| 1009 | C01 | PASSES | — | — | — | conv-op arg `new S(i)`/`S s(i)`, array arg `new W(1,buf)`, `string`→`string_view` via `make_unique`+`new`: all 42 = clang. close-candidate |
| 1070 | C01 | PASSES | — | — | — | `U u = nullptr`/`U v(nullptr)` with `explicit U(int*)`+`U(nullptr_t)` → nullptr_t (42); `{1,nullptr}` at unique_ptr member 42. close-candidate (the carve-out cleanup in lower_call.cpp was not checked) |
| 1078 | C01 | PASSES | — | — | — | lvalue at `T(U&&)`: array elem + `f(u)` now compile errors (clang CE); `T(const B&)` from derived 42. close-candidate |
| 1154 | C01 | PASSES | — | — | — | `requires(false)` sole ctor: rt-Placeholder "aggregate route…" (exit 1), as the issue asked (loud, not a zero). clang CE. close-candidate (compile-time diag would be better) |
| 1169 | C01 | PASSES | — | — | — | `Z z(nullptr)` and `Z z(0)` → template (42 = clang). close-candidate |
| 1170 | C01 | PARTIAL | ICS | I-15 `Lowerer::pick_constructor(cls,arg_types)` lower_class_init.cpp:1804/:1838, called from `lower_new_expr`'s private cascade (lower_call.cpp:625-1015 / :1700-1890) | null-pointer-constant / `nullptr_t` identity ([conv.ptr]/1, [over.ics.scs]) carried as part of the arg description | static_cast 42, mem-init 42 PASS; **`new X(nullptr)` builds no object** ("read of uninitialised memory", also with `std::nullptr_t`) — silent route to garbage; `vector::emplace_back(nullptr)` rt-Placeholder "placement-new: no matching ctor"; clang 42 |
| 1275 | C01 | BROKEN | ICS | I-30 `convert_arg_via_ctor` lower_call.cpp:6063 (probe drops `ref_is_rvalue`) + I-3 80-band | [over.ics.ref]/3, [dcl.init.ref]/5.4.4 (`T&&` not viable for lvalue) | `rc = r` (named `int&&`): internal trap "reference bound to a value that is no address" (clang CE). Valid twin `rc = std::move(r)` **also traps** (clang 42); `rc = 4` 42 |
| 1276 | C01 | BROKEN | DIAG (IR picker: I-30 / I-34 no-candidate exit) | I-3 scalar→pointer arm callable_select.cpp:2141 → now refused, then the assignment falls through | [conv.ptr]/1 only a null pointer constant converts int→ptr; [over.match.oper] no viable `=` | `op = 3`, `op = lr`: internal trap "a int value stored into an object of type OnlyPtr" (clang CE); valid twins 42 |
| 1297 | C01 | PARTIAL | ICS | I-20 `prefer_forwarding_ctor_template` lower_class_init.cpp:5462 (class-rvalue-only gate) on top of I-3, which lacks /3.2.3 and /3.2.6 | [over.ics.rank]/3.2.3 and /3.2.6 for scalars and lvalues, with templates ranked jointly | `R r(1,2)` 53 (clang 42); `R r(1,b)` 51 (clang 42); array element `P arr[1]={P(1,B(7))}` 42 PASS; note 3 (two `arg_types` conditionings) is internal and not probed |
| 1331 | C01 | PASSES | — | — | — | `C c(np)`, `C2 d = np`, `f(np)`, `g(np)`/`g(nullptr)` explicit spec, `unique_ptr p(np)`: all 42. close-candidate |
| 1333 | C01 | BROKEN | ICS | I-22 `try_instantiate_ctor_template` lower_class_init.cpp:4533 (viability ignores arg const) | [dcl.init.ref]/5.4.4: `X&&` cannot bind a const rvalue → candidate not viable | exit 2 (template ran, moved from const) vs clang CE "no matching constructor" |
| 1336 | C01 | PASSES | — | — | — | the 3 `std::move`/`move` tag probes → 1/2/2 (42). Static-member gate is fixed (`!f->is_static`, bind_callsites.cpp:2036). close-candidate |
| 1388 | C01 | PASSES | — | — | — | `return m;` and `take_box(m)` with only `Box(M&&)`: compile errors (clang CE); valid twins 42. close-candidate |
| 1400 | C01 | BROKEN | ICS | I-26 `pick_copy_or_move_ctor` lower_byval.cpp:2345 (I-2 tie → null → "no callable"); I-3 band 100 for both `C&` and `const C&` | [over.ics.rank]/3.2.6; [dcl.init.ref]/5 (`C&` cannot bind const) | non-const lvalue: rt-Placeholder "no callable copy constructor" (clang 42); const twin also rt-Placeholder (clang 42); only-`C(C&)` from const **runs** (exit 1 = `C(C&)`; clang CE) |
| 1402 | C01 | PASSES | — | — | — | lvalue and const xvalue at the only ctor `OnlyRv(M&&)`: compile errors; xvalue twin 42. close-candidate |
| 1416 | C01 | PARTIAL | SEM | not a ctor pick: `*u` on `auto& u = *v.rbegin()` (vector<unique_ptr>) falls to the built-in `*` + explicit-bool check | typing of the deref result (overloaded `*` lost) | (a) forwarding template hijacks copy 42, (b) comma operand 42, (c) const xvalue `const U&&` 42 all PASS; (e) still "'operator bool' is explicit" (valid program rejected); (d) `Box<int>` vs `Box<int,Alloc>` not reconstructible from the text → untested |
| 1438 | C01 | PASSES | — | — | — | static `f(int,double)`/`f(double,int)` with auto args from a member: 42; the gate reads `!f->is_static` (bind_callsites.cpp:2036). close-candidate |
| 1458 | C01 | PASSES (UNCERTAIN) | — | (I-8 `types_structurally_match` callable_select.cpp:3437 still has no cv model) | — | `f(T&)` template vs `f(const int&)`: free, member, generic-lambda and class-template member all 42. Not shown that the probe reaches the bare-name rescue |
| 1466 | C01 | PASSES | — | — | — | `T(B&)`/`T(const B&)` from non-const D → `B&` (42); `vector<B>::push_back(d)`, `B b = d`, `f(d)` slice right (42). close-candidate |
| 1510 | C01 | PARTIAL | ICS | I-14 `select_init_ctor` lower_class_init.cpp:6301 ctor-first, then I-29 `convert_via_source_conversion_fn` lower_call.cpp:5857 asked only on "nothing" | [over.match.copy]/1 one set (ctors + conversion functions) + [over.match.best]/2.4 non-template wins | (1) mixed explicit/non-explicit templates `Box b=&i` 42 PASS; (2) `Box b = s;` with `Src::operator Box()` + `template Box(U)` → template ran (50; clang 42) |
| 1855 | C01 | PARTIAL | ICS | I-22 pass 1 (`pick_ctor_template`, lower_class_init.cpp:5228-5263) / I-14: explicit template crowned, then refused | [over.match.copy]/1.1: explicit ctors (templates too) are not candidates in copy-init | H1, H2, H3, H3b, H4 all 42 PASS; **H2b `S s = &i;`** (`explicit S(T*)` + `S(const T&)`) → compile error "the only constructor of 'S' that matches is explicit" (valid program rejected; clang 42) |
| 1913 | C01 | BROKEN | ICS | I-20 `prefer_forwarding_ctor_template` lower_class_init.cpp:5462 (instantiates before testing `binds_rvalue_ref`) | rank the deduced form before instantiating (a decoy instance is filed) | exit 42 = clang, but `CPPLET_DBG_CHAIN` still shows `[inst-add] key=A<Tok>::A<Tok>` (the decoy) |
| 1977 | C01 | BROKEN | ICS (DIAG owner: IR picker) | I-14 `select_init_ctor` ambiguity exit :6708 + I-29 ctor-first lower_call.cpp:5857 | [over.match.copy]/1 one set; [over.match.best]/3 ambiguity → ill-formed | k (`T(const U&)` + `U::operator T()`) silent 42 (clang CE ambiguous); `O g=1L` and `la[0]`: rt-Placeholder "no viable constructor…" (wrong words; ambiguity; clang CE); `string s = cs[0]`: rt-Placeholder (clang CE) |
| 2018 | C01 | PARTIAL | ICS | I-6/I-11 il element viability (callable_select.cpp ~:2661/:3356) → I-8 | [conv.ptr]/1: a literal-0 element is a null pointer constant ([over.ics.list]/5) | il_explicit 42, il_member_s 42 (free twin 42) PASS; il_zero_ptr `f({0,0})` → rt-Placeholder "multi-element brace-init…" (picked `f(long)`; clang 42) |
| 2035 | C01 | PARTIAL | ICS | I-3 `ctor_param_score` Pointer-vs-Pointer same-kind 60 | [conv.ptr] (no `int*`→`double*`), [conv.bool]; /4.1 | `B(bool)`+`B(nullptr_t)` with `int*` 42 PASS; free-function twins f/g/h 42 PASS; **`B(bool)`+`B(double*)`, `B b = ip`** → `B(double*)` (50; clang 42) |
| 2090 | C01 | PASSES | — | — | — | r3p5 (`return r;` of `&&` param) and r3p6 (local, `mv(b)`) both 42 = clang. close-candidate |
| 2282 | C01 | PARTIAL | ICS | I-17 `SemanticBindingVeto`/`SemanticCtorVeto::refuses` lower_class_init.cpp:5696 (requires a literal `ReferenceType` AST) | [dcl.init.ref]/5.4.4 through an alias ([dcl.typedef]) | `new O(i)`, `new O{i}`, base init, delegating, `[&]`/`[i]` lambda, `emplace_back(const_d)` (11 = clang) all PASS; **alias `using IntRR=int&&; AL a(i)`** → `AL(IntRR)` (50; clang 42) |
| 2285 | C01 | PASSES | — | — | — | R6 (`Fl` constraint) / R3 (enable_if) 42; `co_return local` → `return_value(M&&)` (42). close-candidate |
| 2326 | C01 | BROKEN | ICS | I-2 sum callable_select.cpp:2853/:2872 (and I-8 sum :3920) | [over.match.best]/2.1 per-argument comparison | `X(int,int,long)`/`X(long,long,int)` (s,s,1) silent pick (exit 1 = w1); `X(long)/X(double)` silent; `(int,int)/(short,long)` silent; `X(long)/X(unsigned)` and `X(int,long)/X(long,int)`: rt-Placeholder "aggregate route"; clang CE on all |
| 2358 | C01 | BROKEN | ICS | I-30 `convert_arg_via_ctor` lower_call.cpp:6063 → I-20 forwarding template; conversion-function leg skipped at a ref param (`!ref_type` :6427) | [over.match.copy]/1 one set + [over.match.best]/2.4 (non-template `operator T() const` beats `T(U&&)`) | 50 vs clang 42, silent |
| 2539 | C01 | BROKEN | ICS | I-22 `try_instantiate_ctor_template` lower_class_init.cpp:5228-5263 (explicit template demoted in direct-init) | [over.match.ctor] (explicit ctors are candidates in direct-init) + [temp.func.order] | 50 vs clang 42 |
| 2592 | C01 | PASSES | — | — | — | `take({"abc"})` with `O(const Str&)`/`O(Str&&)` → 42 = clang. close-candidate |
| 2644 | C01 | BROKEN | ICS (blocked by SEM: SFINAE-guard proof in I-18) | I-3 same-kind 60 vs cross-kind 30 (callable_select.cpp ~:2099/:2141); I-18 margin-10 rule lower_class_init.cpp:6111 depends on the gap | [over.ics.scs]: all arithmetic conversions have one rank; [over.match.best]/2.1 | `S(int)/S(bool)` with `x+1u` silent 10 (clang CE ambiguous); `T(double,double,int)/T(long,long,long)` 50 (clang picks 1) |
| 2650 | C01 | BROKEN | ICS (candidate set) | I-2 `owning_class == cls` filter callable_select.cpp:2733 / inherited-ctor arity filter | [over.match.funcs]/8, [class.inhctor.init]: inherited ctors with default args are candidates | `D b(5L)` → `B(int)` (51; clang 42) |
| 2653 | C01 | BROKEN | ICS | I-3 ref-binding peel callable_select.cpp:1604-1607 ignores the array bound | [dcl.init.ref]/5 (`int[3]` is not reference-compatible with `int[4]`) | `X(int(&)[4])`+`X(const int*)`: now rt-Placeholder "aggregate route" (valid program refused; clang 42); `+ X(const int*, int=0)` same; `X(int(&)[4])` alone runs silently (60; clang CE) |
| 2706 | C01 | BROKEN | SEM | I-22 / I-18: an expression-SFINAE default template argument on a ctor template is not deduced or substituted | [temp.deduct]/8 SFINAE on default template args | `F f(s)` rt-Placeholder "aggregate route"; `F(Str())` 50; std::string form 50; template alone rt-Placeholder; clang 42 for all |
| 2773 | C01 | BROKEN | ICS | I-30 `convert_arg_via_ctor` / I-14 copy-init std-only tier: I-3 cannot bind `B* const&` to a converted temporary | [dcl.init.ref]/5.4.2 + [conv.ptr]/3 | `get(&d)` rt-Placeholder "no conversion…"; `R r2 = &d` rt-Placeholder "no viable constructor…"; `const B* const&` same; clang 42 |
| 2897 | C01 | BROKEN | SEM | the requires-expression check of `V(e)`/`V{e}`/`static_cast<V>(e)` (S-8 `probe_construct` overload.cpp:21804 is not consulted) | [expr.prim.req.simple]/1, [temp.deduct.general]/8 | 105 vs 42 |
| 2928 | C01 | BROKEN | SEM (+DIAG at I-26) | S-8 `probe_construct` overload.cpp:21804 (trait); I-26 tie → "no callable" | [over.match.best]/3: the tie is ambiguous → the trait is false and the copy is ill-formed | `__is_constructible` true (50; clang 42); `TU b(a)` rt-Placeholder "no callable copy constructor" (clang CE ambiguous) |
| 2981 | C01 | BROKEN | ICS | I-3 closure arm 40 vs UDC 0 (#1873) | [over.ics.rank]/3.3: user-defined sequences through different functions are indistinguishable → [over.match.best]/3 | silent `B(int(*)(int))` (exit 1 = k1); clang CE ambiguous |
| 3126 | C01 | BROKEN | ICS | I-3 (ref-to-array identity vs array-to-pointer) + I-2 / I-30 | [over.ics.rank]/3.2.1 (lvalue transformations excluded) → ambiguous | direct-init `C d(a)`: rt-Placeholder "aggregate route"; by-value `c(a)`: silent `C(int*)` (2); clang CE both |
| 833 | C02 | PASSES | — | — | — | `A& r = c` via `operator A&()`, `g(c)`; `const A&` via `operator const A&() const`; explicit `p.operator const int*()` all 42. close-candidate |
| 837 | C02 | BROKEN | DIAG (IR: `contextual_to_integral` lower_stmt.cpp:517 → I-28 silent `return expr` lower_internal.h:6820) | — | **The issue premise is wrong:** [stmt.switch]/2 + [conv.general]/5: contextual implicit conversion to integral excludes explicit conversion functions. clang: CE "requires explicit conversion" | cpplet: internal rt trap "integer operation on an operand with no integer type"; expected a compile error, not the issue's exit 0 |
| 973 | C02 | BROKEN | SEM | member-call resolution of a conversion-function-id that only a conversion TEMPLATE declares (I-10 `find_method` → never reaches I-25) | [class.conv.fct]/1, [temp.deduct.conv] | rt-Placeholder "method not found" vs clang 42 |
| 1069 | C02 | PASSES | — | — | — | `f(s)` with `explicit operator int` and the explicit ctor-template twin: both compile errors (clang CE). close-candidate |
| 1093 | C02 | PARTIAL | DIAG (validate_* cast pass) | named-cast validity, not a pick | [expr.static.cast]/2, /4 (no conversion between unrelated classes) | (1) non-const `operator int&&` vs `operator int() const` 42 PASS; (2) `static_cast<X&>(y)` (unrelated) accepted, exit 5 (clang CE) |
| 1094 | C02 | BROKEN | ICS | I-28 `apply_user_conversion` class-dst arm lower_internal.h:6580-7065 / I-29 (no explicit filter for an aggregate dst) | [over.match.copy]/1.2: explicit conversion functions excluded in copy-init | `take(s)` with `explicit operator U()` runs (7; clang CE) |
| 1108 | C02 | BROKEN | DIAG (semantic operator resolution) | operator picker drops the explicit candidate → built-in BinaryOp fallback | [over.match.oper]/no viable → ill-formed | `o + 1` / `o == 1`: internal rt trap "integer operation on … Struct O" (clang CE) |
| 1220 | C02 | BROKEN | ICS | I-28 / I-26 copy-init route (no explicit filter on a class dst) | [over.match.copy]/1.2 | `W r = s;` with `explicit operator W()` → 42 (clang CE); direct-init/static_cast twin 42 PASS. (The pre-extracted 1220_1.cpp was garbled `s_value()`; re-made as 1220_x.cpp) |
| 1254 | C02 | PASSES | — | — | — | const `Box` with `explicit operator bool()`+`operator bool() const` in `!b`, cast, `?:`; `operator int()`/`() const` const/non-const pair: 42. close-candidate |
| 1286 | C02 | PASSES | — | — | — | user `V(w)`, `V{w}`, `take(V(w))`, `?:`: 42; std shape `cond ? string_view(top().path) : string_view{}` under 2-TU `--program`: 42. close-candidate (ladder site preprocessor.cpp:1722 not re-run) |
| 1301 | C02 | PASSES | — | — | — | inherited `operator T()` via `using B<T>::B`: `int rb = d`, `static_cast`, `take(d)`, `d.operator int()`, two-level non-template base: all 42. close-candidate |
| 1410 | C02 | PASSES | — | — | — | `operator A() const` at a `const A&` param, and the `A(const C&)` twin: 42. close-candidate |
| 1434 | C02 | PASSES | — | — | — | inherited `operator A&()` and template `operator T&()` at `g(A&)`: 42. close-candidate |
| 1435 | C02 | PARTIAL | SEM | I-28 reference-dst tiers lower_internal.h:7013 (the IR `Type` has no const; the verdict belongs in overload.cpp) | [dcl.init.ref]/5.1.2, [over.match.ref]/1.1 | non-const `operator A&()` on a const object and a prvalue `operator A()` → `A&`: now compile errors PASS; **`operator const A&() const` → `g(A&)`** accepted (42; clang CE) |
| 1543 | C02 | NOT-FAMILY (declaration matching: out-of-line conversion fn, renamed template param) | — | out-of-line merge `same_operator_name` | — | rt "function 'operator int' has no body" vs clang 42 (BROKEN) |
| 1884 | C02 | NOT-FAMILY (conversion-function-id spelling: alias target) | — | ast.cpp `spell_conversion_target` | — | rt "'operator SI' has no body" vs clang 42 (BROKEN) |
| 2269 | C02 | PARTIAL | NOT-FAMILY remainder (EH: the half-built temporary's dtor) | — | [except.ctor]/3 | (1) `operator K()` at `const K&` 11 ✓, (2) `P(Str&&)` 31 ✓, (3) derived `Str` 5 ✓, (5) member-default-init temp dtor 41 ✓; **(4) throwing converting ctor: 65 vs 64** |
| 2424 | C02 | PARTIAL | ICS | indirect call: `pass_arg` → I-29 `convert_via_source_conversion_fn` lower_call.cpp:5857 not applied without a callee ParamDecl | [dcl.init.ref]/5.4.1 → [over.match.copy] | `p(w)` through a function pointer: 41 (clang 42); local `const W<int>& r = w` 42 PASS |
| 2449 | C02 | BROKEN | SEM | I-25 `try_instantiate_conversion_template` lower_class_init.cpp:3801 (no deduction for `const U*` vs `const char*`) | [temp.deduct.conv] | rt "Subscript on null pointer" vs clang 42 |
| 2474 | C02 | PARTIAL | ICS | array-element copy-init of a class element (`own_converted_aggregate_element` / array leg) does not enter I-28/I-29 | [dcl.init.aggr]/4.2 → [over.match.copy] | `A arr[2]={BaseConv{},A{}}` internal trap "BaseConv value stored into A" (clang 42); `operator Der2&()`→`A` 42 ✓; `reference_wrapper<int>`→`int&` 42 ✓ |
| 2536 | C02 | BROKEN | ICS | I-7 `pick_class_scalar_conversion` (lower_internal.h:6504/:6532) / `contextual_convert`: a function/array-reference target is "no scalar dst" | [over.match.conv]/1 + [conv.func]/[conv.array] + [conv.bool] | both: rt-Placeholder "no conversion of class `S` to `bool`" (valid program refused; clang 42) |
| 2544 | C02 | PARTIAL | SEM | I-28 reference dst → `bind_ref` without the enum identity of the declared return type | [dcl.init.ref]/5.4.1 (E is not reference-related to `unsigned` → temporary) | b1 `RW<E>`, b2 `operator E&`, b3 `operator int&` PASS; **b5 `const unsigned& = ce`** binds `e` directly (54; clang 42) |
| 2553 | C02 | BROKEN | SEM | semantic typing of `?:` with a class arm (infer_type; J route uses S-7) | [expr.cond]/4.3 | `sizeof(c ? rl : gu)` is 8 (50; clang 42) |
| 2591 | C02 | BROKEN | ICS | I-7 `pick_scalar_conversion` callable_select.cpp:1125 candidate filter for a bool dst | [over.match.conv]/1.1 (only standard-convertible results) + [conv.bool] (scoped enums excluded) | `operator EC()`+`operator int()`: rt-Placeholder "ambiguous conversion…" (clang 42); `operator EC()` alone: `if (s)` taken (exit 1; clang CE) |
| 2731 | C02 | BROKEN | ICS (+DIAG) | I-14 `select_init_ctor` tier 2 (`allow_udc`, I-2 recursive :576/:703 + I-7) | [over.ics.rank]/3.3 (different conversion functions → indistinguishable → ambiguous; clang follows CWG2327 → `operator M()`) | `M m(s)` 50, mem-init `: m(s)` 50, `M(s).v` 50; copy-init 42 ✓ |
| 2735 | C02 | BROKEN | DIAG (access after selection; the IR picks the conversion function, so `validate_access` never sees it) | I-28 / I-14 picks; `validate_access` | [over.match.general]/3, [class.access.general]/4 | private `operator M()` at `M m(s)` 42; copy-init + `operator int` 3; protected `operator int` 3; clang CE on all |
| 2738 | C02 | NOT-FAMILY (template-instance typing of `*current_` + surrogate predicate `class_has_no_conversion_function`) | — | overload.cpp `call_operator_for_object_expression` ~19950 | — | both repros: rt "untyped variable `x`" (STRICT: compile-time untyped error) vs clang 42 (BROKEN) |
| 2752 | C02 | BROKEN | SEM | the declaration side: `operator C auto()` is not registered as a conversion function | [class.conv.fct]/9, [dcl.spec.auto.general] | `int r = s` 0; `static_cast<int>(s)` 0; `take(s)` compile error "no matching function"; clang 42 |
| 2764 | C02 | BROKEN | SEM | front-end typing of a built-in operator reached through a conversion function (I-32 is shared, but semantics leaves the expr untyped) | [over.match.oper]/3.3, /7, [over.built] | `auto r = s+1` rt untyped (STRICT: compile-time); `decltype(s+1)`, `decltype(-s)`, `decltype(p[0])` wrong (50); clang 42 |
| 2771 | C02 | BROKEN | DIAG (IR picker: I-31 `pick_by_implicit_object` lower_internal.h:6234 front-pick; the const check scans own fns only) | I-13 gatherer + I-31 | [class.member.lookup] ambiguity / [over.match.best]/3; [over.match.funcs]/5 | `M m = d` (two bases) silent B1 (1); `const A& r = d` silent B1 (1); const D + inherited non-const `operator A&()`: rt "read of uninitialised memory"; clang CE all |
| 2772 | C02 | BROKEN | ICS | I-29 ctor-first lower_call.cpp:5857 (+ I-14) | [over.match.copy]/1 one set + [over.match.funcs]/5 (implicit object `const D&`, identity vs derived-to-base) | 51 (ctor ran) vs clang 42 |
| 3019 | C02 | BROKEN | DIAG (IR picker: I-7 `implicit_object_compare` callable_select.cpp:1077 / I-28 cv re-pick) | — | [over.match.funcs]/4-5 (a cv object cannot bind a non-cv implicit object) | accepted and wrong value: 51 (clang CE) |
| 3060 | C02 | BROKEN | SEM | conversion-function template to a class template-id: explicit call untyped; I-25 does not deduce `Box<T*>` | [temp.deduct.conv]/1, [class.conv.fct]/1 | rt-Placeholder "member-access on non-class type: <untyped>.v" vs clang 42 |
| 3061 | C02 | BROKEN | ICS (+DIAG) | I-29 conversion leg skipped at a ref param (`!ref_type` lower_call.cpp:6427) → ctor-first | [dcl.init.ref]/5.4.1 → [over.match.copy]/1 one set → [over.match.best]/3 | 42 (ctor ran) vs clang CE ambiguous |
| 1207 | C07a | NOT-FAMILY (CTAD guide ranking, apply_ctad) | — | apply_ctad.cpp | [over.match.class.deduct] + [temp.func.order] | `B b(p)` is not `B<int>` (50; clang 42). The issue's literal program is ill-formed under clang (paren-aggregate init of `int` from `int*`), so the probe adds a ctor template (BROKEN) |
| 1299 | C07a | NOT-FAMILY (partial-specialisation ambiguity, specialize.cpp) | — | `select_specialization` | [temp.spec.partial.order] | silent primary (exit 1) vs clang CE (BROKEN) |
| 1465 | C07a | PARTIAL | DIAG (`validate_access` on a derived-to-base binding) | — | [class.access.base]/4-5 | two different bases `g(const B1&)`/`g(B2&)`: now compile error "ambiguous" PASS; private-base twin accepted (7; clang CE) |
| 1503 | C07a | NOT-FAMILY (unqualified lookup: unnamed namespace, `Scope::find_direct`) | — | — | [namespace.udir]/6 | 42 vs clang CE (BROKEN) |
| 1598 | C07a | NOT-FAMILY (partial-spec ambiguity + alias-spelled spec ordering) | — | specialize.cpp | [temp.spec.partial.match]/1.3 | `CT<char,int> c` silent primary (clang CE); `template<> C5<IP>` via alias loses (50; clang 42) (BROKEN) |
| 1726 | C07a | BROKEN | DIAG (ICS-S: semantic `resolve_operator` / pick_best tie → no pin → IR built-in fallback) | — | [over.match.best]/3 for operator candidates | `a + 42`: internal rt trap (clang CE); comma twin `(a, 42)` **silent 42 = built-in comma** (clang CE) |
| 1765 | C07a | BROKEN | DIAG (semantic pick_best / validate_ambiguous_calls; not IR) | S-4 / S-12 | [namespace.udir]/6 + [over.match.best]/3 (identical signatures) | 3 silent vs clang CE |
| 1845 | C07a | BROKEN | ICS (shared I-32 `builtin_operand_conversion::pick` lower_internal.h:6136) | exact-match rule instead of ranking the built-in candidates | [over.match.oper]/3.3, [over.built] + [over.match.best]/3 | `il <=> 7L` 42 and `il < 7L` 50 (operator long), silent; clang CE both |
| 1886 | C07a | PASSES | — | — | — | `f(signed int)`/`f(long)` with unsigned: compile-time "call to 'f' is ambiguous". close-candidate (the intrinsics `canon` cleanup is no-behaviour, not checked) |
| 1897 | C07a | BROKEN | ICS-S | S-1 `conversion_rank` overload.cpp:4140 (null-pointer conversion vs integral conversion), S-12 one-sided | [over.ics.scs] Table: both are Conversion rank → ambiguous | `f(0)` with `f(int*)`/`f(long)` silent 2 vs clang CE |
| 2002 | C07a | NOT-FAMILY (qualified lookup in bases + access) | — | `class_member_type_hit`, `validate_access` | [class.member.lookup], [class.access.base]/5 | m_amb: rt untyped refusal (STRICT: compile-time untyped error, not the right diagnostic); n_priv 42; clang CE both (BROKEN) |
| 2651 | C07a | BROKEN | ICS (ctor shapes) + ICS-S (free shapes) | ctors: I-3/I-2; free: S-1/S-4 | [over.ics.scs] same rank for different kinds; [over.ics.rank]/3.2.1; [over.match.best]/2-3 | `f(0)` 60, `X a(0)` 60, `X(int*,int=0)` 60, `h(&i,5)` 61, `h(…,int=0)` 61, `X x{{4}}` 60: all silent; `X(const int(&)[3])`/`X(int*,int=0)` rt-Placeholder; `g(a)` / `f({4})` rt "call target unresolved"; clang CE all |
| 2696 | C07a | BROKEN | ICS | I-8 `repick_method_by_score` sum callable_select.cpp:3920 (`CPPLET_DBG_PICK`: sums 100 vs 125, ambig=0) | [over.match.best]/2.1 | `k(t,t,t)` in a template: silent 2 vs clang CE |
| 2702 | C07a | BROKEN | DIAG (S-12 validate_ambiguous_calls cannot type a BinaryOp arg; S-2 rejects untyped) | — | [over.match.best]/3 | `f(x+1u)`: rt-Placeholder "call target unresolved"; member `s.f(x+1u)`: compile error with the wrong text "multiple subobjects"; clang CE |
| 2929 | C07a | BROKEN | DIAG (ICS-S: semantic operator= resolution over the using-decl set; IR I-34 `semantic_assign_pick` bind_callsites.cpp:445 falls through) | — | [namespace.udecl]/1 + [over.match.best]/3 | internal rt trap "int value stored into D" vs clang CE |
| 3097 | C07a | NOT-FAMILY (unqualified lookup, inline namespace) | — | — | [basic.lookup.general]/5 | 42 vs clang CE (BROKEN) |
| 3115 | C07a | BROKEN | SEM | S-4 `pick_best`: a comma expression's value category is not given to ranking | [expr.comma]/1 + [over.ics.rank]/3.2.3, /3.3 | 42 (first candidate) vs clang CE ambiguous; `f(mk(),0)` is correctly an error |

### 3.1 Counts

| class | C01 (42) | C02 (34) | C07a (17) | total |
|---|---|---|---|---|
| BROKEN | 19 | 18 | 9 | **46** |
| PARTIAL | 8 | 6 | 1 | **15** |
| PASSES | 15 | 7 | 1 | **23** |
| NOT-FAMILY | 0 | 3 | 6 | **9** |

Sub-tags of the 61 BROKEN + PARTIAL: **ICS 34** (C01 22, C02 9, C07a 3), **ICS-S 1** (1897, plus the free-function half of 2651, and 1726/2929 by mechanism), **SEM 13**, **DIAG 12**, other 1 (2269's EH remainder).
UNCERTAIN: 1458 (passes, but the rescue path may not be reached); 1416(d) untested.
Close-candidates (PASSES): 1009 1070 1078 1154 1169 1331 1336 1388 1402 1438 1458 1466 2090 2285 2592 833 1069 1254 1286 1301 1410 1434 1886.

### 3.2 Fix groups (same site / same rule → likely the same step)

1. **Per-argument [over.match.best]/2.1 instead of sums** (I-2 :2853/:2872, I-8 :3920): 2326, 2696, 2644 (2nd shape), 286. The semantic twin (S-4) is already per-argument.
2. **One scalar/pointer conversion-rank table for ctor params (I-3 bands)**: 2644 (cross-kind 30 vs 60), 2035 (ptr→ptr 60), 1276 (int→ptr), 1170 (null-constant bit on the `new`/placement routes), 2018 (literal-0 element), 2651 (ctor shapes), and in semantics 1897 + 2651 (free shapes). One [conv.ptr]/[over.ics.scs] predicate serves both sides.
3. **Reference-binding viability + /3.2.3 + /3.2.6 inside the scorer, not as post-pick patches** (I-3 80-band, I-17 veto, I-26): 1275, 1297, 1333, 1400, 2282 (alias peel), 2653 (array bound), 3126 (/3.2.1), 2773 (bind to a converted temporary), 2928 (tie → ambiguity at I-26).
4. **One [over.match.copy] candidate set (converting ctors + conversion functions), retiring the ctor-first tiering of I-29/I-14**: 1510(2), 1977, 2358, 2772, 3061, 2731 (/3.3 different functions), 2474(1) and 2424(1) (routes that bypass the funnel), 2771 (I-31 front-pick → ambiguity), 2981 (/3.3).
5. **The explicit filter by init context, applied to the candidate set** (not "pick then refuse"): 1855 H2b, 1094, 1220, 2539 (explicit template demoted in direct-init), 837 (contextual-integral → diagnostic).
6. **Ctor templates ranked jointly with concrete ctors: deduce → viability → rank → instantiate the winner** (retire I-18/I-19/I-20/I-21): 1913 (decoy), 1297, 2539, 1333, 2358, 1510(2), 2644 (margin-10 dependency). Blocked by SEM for 2706 / 2644 (SFINAE-guard evaluation for ctor templates).
7. **Conversion-function candidate set for scalar / bool / built-in destinations (I-7, I-32)**: 2536, 2591, 3019, 1845.
8. **SEM, independent of the ranker**: 2706, 2897, 2928 (trait), 2449, 3060, 973, 2752, 2764, 2553, 2544(b5), 1435(m), 3115, 1416(e).
9. **Semantic-side diagnostics (operators, validators, access)**: 1726, 1765, 1108, 2929, 2702, 2735, 1093(2), 1465(private base).

## 4. The untyped-operand risk, measured

**Question.** Do the parallel scorers exist to cover operands with no type
(CLAUDE.md: "`irtype=-1` = untyped, the blind spot the scoring arms exist to
cover")? If so, an honest ICS that refuses loudly on a missing type would
reject valid programs.

**Instrument.** `CPPLET_DBG_PICK` traces only `repick_method_by_score`; none
of the ctor pickers has a trace. So a throw-away `[ics]` trace was added (in a
separate worktree, never committed) at the return of the six IR pickers —
`pick_constructor_by_types`, `select_init_ctor`, `convert_arg_via_ctor`,
`pick_copy_or_move_ctor`, `apply_user_conversion`, `repick_method_by_score` —
printing per decision: argument count, how many arguments have a null IR
type (`untyped`) or a half type (`Reference`/`Pointer` with no pointee, a
`Struct` with no class — `half`), whether a candidate was picked, and whether
the picker reported a tie; for each untyped argument, its AST kind and IR
kind. Run with `--dump-tree-ir` (lowering only) and `CPPLET_DBG_PICK=1`
together. Corpora: the unit behavioural kinds that lower (tree_interp,
program, multi_input, tree_ir: **4 586** tests), a 1/8 sample of std
(**146** tests, every 8th by path), and every `src/**/*.cpp` TU under
`-I std -I src` (**215** TUs, all lowered, none timed out). The full std
suite and the ladder were not run (not needed for the answer; the brief
capped full std at one run).

Calls are counted at each picker's return, so a `select_init_ctor` call that
runs `pick_constructor_by_types` twice counts three times; the ratio is what
matters.

| corpus | ctor + method picker decisions | with an untyped arg | share | untyped AND a pick made | of those, ≥2 viable candidates and the arg not a braced list |
|---|---|---|---|---|---|
| unit (4 586) | 879 035 | 400 | 0.046 % | 114 | **0** |
| std sample (146) | 237 141 | 13 | 0.005 % | 13 | **0** |
| own src/ (215 TUs) | 2 279 530 | 296 | 0.013 % | 202 | **5** (all `repick_method_by_score`, overload.cpp ×2, lookup.cpp ×3) |

Per picker (unit / std / src calls; untyped):

| picker | unit calls | untyped | std calls | untyped | src calls | untyped | what the untyped args are |
|---|---|---|---|---|---|---|---|
| `pick_constructor_by_types` (I-2) | 451 591 | 227 | 117 691 | 5 | 965 394 | 63 | braced lists (`brace≥1`) and `{}` (`brace=0`, the `select_init_ctor` `InitList` rows); 2 unit calls with no AST |
| `select_init_ctor` (I-14) | 220 300 | 124 | 62 703 | 5 | 372 704 | 32 | `InitList` (121 / 5 / 20 arguments); a `Placeholder` (`NewExpr`/`CallExpr`, IrKind 47: 2 / 0 / 14); one `NameRef` (unit) |
| `convert_arg_via_ctor` (I-30) | 157 998 | 0 | 42 772 | 0 | 791 086 | 0 | — (declines `!arg->type` before deciding) |
| `pick_copy_or_move_ctor` (I-26) | 48 531 | 0 | 13 783 | 0 | 147 762 | 0 | — |
| `repick_method_by_score` (I-8) | 615 | 49 | 192 | 3 | 2 584 | 201 | `InitList` 20 / 3 / 196 (all with ≥2 viable candidates); coroutine-lowering `NameRef`s 29 / 0 / 0 (ONE viable candidate — arity decided); 5 src decisions with `NameRef` args and two viable candidates (one of them a tie) |
| `apply_user_conversion` (I-28) | 81 641 class-source calls | 17 129 | 20 418 | 4 941 | 499 205 | 1 020 | **97 % / 99 % / 62 % `Placeholder` operands** (already a loud refusal — mostly instance bodies of iostream / string members, ~100 per iostream test); the rest is "no expression" (263 / 1 / 210) or an operand AND destination both untyped; a real untyped operand with a typed destination, passed through silently: **7 / 2 / 0** |

`ctor_param_score` (I-3) saw an untyped argument at 43 (unit) / 5 (std) /
56 (src) positions and ACCEPTED 90 of them at band 1 (callable_select.cpp
:1764-1765); 14 src positions were rejected by an earlier arm.

**Reading.**

1. The scorers are NOT, in practice, covering untyped operands: 99.95 % of
   their decisions see fully typed arguments.
2. The one untyped argument that does change outcomes is the
   **braced-init-list**, untyped by design. An honest ICS ranks it by
   [over.ics.list] from its AST (`Sequence::List`), which is MORE than the
   scorers do today (they give it a neutral band, so the remaining arguments
   decide). So the class the brief feared — "honest ICS refuses, valid code
   rejected" — measures at **0** on the unit corpus and the std sample, and
   at **5 decisions in 2 TUs** of cpplet's own src/: six-argument member
   calls in overload.cpp and lookup.cpp whose `NameRef` arguments have no IR
   type (the bodies pass STRICT, so they are in an exempt bucket — a decoy or
   closure body; E2 must name them before E3 switches anything).
3. `apply_user_conversion`'s untyped count is dominated by `Placeholder`
   operands, which an engine would leave exactly as loud as they are.
4. What the measurement does NOT cover: the engine reads SEMANTIC types,
   whose gaps differ from the IR's. E2's census is that measurement; S1 is
   its stop rule.
5. The binding constraint is not untypedness but **information the IR type
   cannot hold**: cv-qualification and enum identity. That is why the
   engine must read semantic types (§5).

### 4.1 What each scorer does with a missing type (code reading)


| scorer | lines | decision on a null / unknown type |
|---|---|---|
| I-3 `ctor_param_score` | callable_select.cpp:1764-1765 | `if (!pt) return 1; if (!at) return 1;` — **accept at the lowest positive band**. Every candidate gets 1 at that position, so the other args decide the sum. An unlowered PARAM type (self-class `Reference(nullptr)`) first tries AST: name match 90, self-class vs non-struct -1, builtin vs scalar arg 50, unknown shape 1 (:1711-1762). |
| I-2 `pick_constructor_by_types` | :2771 (`i >= user_params → continue`), :2834 | Inherits I-3. Callers really do push nullptr: lower_call.cpp:1701 (`is_deferred_brace_arg` → `arg_types.push_back(nullptr)`). Brace-count reject only if the param type is known (:2774-2776). |
| I-6 `brace1_initializer_list_score` | :2665, :2667 | Untyped param → -2 (not this arm). Untyped braced element at a class E → 67 (accept). |
| I-4 `ics_rank_position` | :2356-2358, :2367 | Null param types → 0 (does not decide). |
| I-5 `udc_ref_binding` | :2172-2180 | Null param / arg → empty `UdcRefBinding` (no via) → pair not ranked → stays tied (loud). |
| I-8 `repick_method_by_score` | :3559 (null AST → reject), :3787-3808 | Null `at` skips every structural arm (`if (at && pt_peeled)` :3808); only the value-category band +10/+5 (:3778-3780) applies, the same for all non-rref candidates. A `T&&` param vs lvalue gets the legacy reject only when the veto is Unknown. The `CPPLET_DBG_PICK` trace prints it as `irtype=-1`. |
| I-7 `pick_scalar_conversion` | :1130 | `!scalar_type_kind(dst)` → empty pick. Unknown source category (0) never ranks ref-qualifiers (:1083-1085) → `unproven` / `category_undecided` → caller takes `first` (lower_internal.h:6711-6714) or reports ambiguity (:6717). |
| I-28 `apply_user_conversion` | lower_internal.h:6586 (caller quoted :6587), :6596 | `if (!expr \|\| !expr->type \|\| !dst) return expr;` — **operand returned unchanged, silently**. Same for a non-class source. "No candidate" paths that are not provably const/volatile/ref-qual/explicit-blocked also `return expr` (:6820, :7029, :7032). |
| I-29 `convert_via_source_conversion_fn` | lower_call.cpp:5863 | `!arg->type` → false (declines). |
| I-30 `convert_arg_via_ctor` | lower_call.cpp:6076 | `!arg->type` → false (declines; the arg goes on unconverted). |
| I-18 `prefer_better_ctor_template` | lower_class_init.cpp:5999 | Any null arg / param type at a compared position → keep `crowned`. |
| I-19 `rank_udc_template_against_concrete` | lower_class_init.cpp:5416 | Null param type → keep `concrete`. |
| `template_ctor_needs_arg_conversion` | contract lower_internal.h:3205 | Unknown arg type → false (one-sided). |
| I-17 `standard_rank` | lower_class_init.cpp:5700-5750 | No type / synthesized param / dependent → `kRankUnknown` (decides nothing). |
| I-23 `il_elems_convertible` | lower_class_init.cpp:2106 | `if (!a) continue;` — **unknown element admitted** ("UNKNOWN IS NOT A REJECTION"). |
| I-33 `prelower_repick_args` | lower_call.cpp:2729, :2737 | Null AST or failed lowering → `nullptr` type pushed (→ I-8's null arm). |
| S-2 `rank_args_vec` | overload.cpp:6160-6175 | **Uninferable arg → `kRankIncompat`, the candidate is rejected.** That is the semantic opposite of I-3, which accepts it at 1. A call semantics leaves unpinned for that reason is then decided by I-37/I-8 on the IR scale. |

So the five answers to "no type" are: accept-low (I-3, I-6, I-23),
neutral (I-4, I-5, I-17, I-18, I-19, I-8 structural arms),
decline-and-pass-through (I-28, I-29, I-30), first-declared (I-7
`unproven`) and reject (S-2). The C6 untyped census
(`CPPLET_DBG_UNTYPED`) measures operands at IR **consumers**. It does
not measure these picker inputs. `arg_types` vectors are built before
any consumer sees them, so the census is blind to them. UNVERIFIED
whether any picker input is counted.

### 4.2 CPPLET_DBG_PICK traces (exact format strings)

Lines on bb356b81. None of the **ctor** pickers (I-2/I-3/I-14/I-26/I-28) has a trace.

1. **callable_select.cpp:3486** (`kDbgPick`, inside I-8 `repick_method_by_score`):
   - :3488 `"[pick] hits=%zu argc=%zu\n"`
   - :3492-3493 `"[pick]   arg%zu nodekind=%d lvalue=%d irtype=%d\n"` — nodekind = AST `NodeKind` int (-1 null); lvalue = `is_lvalue_expr_shape` (0/1, -1 null); irtype = IR `TypeKind` int, **-1 = untyped**
   - :3502 `"[pick]     elem irtype=%d\n"` (per braced-list element)
   - :3544 `"[pick]   cand#%p arity-rejected\n"`
   - :3917 `"[pick]   cand#%p params=%zu => %s sum=%d\n"` (`%s` = `REJECT` | `score`)
   - :3972 `"[pick] temporary: T&& over const T& ([over.ics.rank]/3.2.3)\n"`
   - :3996-3997 `"[pick] unrankable temporary binding: pre-S6 pick %p%s\n"` (`%s` = `""` | `" (tie)"`)
   - :4005 `"[pick] best=%p score=%d ambig=%d\n"`
2. **lower_class_init.cpp:3096** (`dbg_late`, in `instantiate_member_template_late` :3077):
   - :3098 `"[late-inst] inst_decl=%p ast=%p\n"`
   - :3455 `"[late-inst] ir lookup found=%d owning_ok=%d\n"`
3. **lower_class_init.cpp:3804** (`dbg`, in I-25 `try_instantiate_conversion_template`):
   - :3805 `"[conv-tmpl] cls=%s ast=%p dst=%d\n"` (dst = IR TypeKind, -1 null)
   - :3930 `"[conv-tmpl]   member tdecl wrapped kind=%d children=%zu\n"`
   - :3934 `"[conv-tmpl]   name kind=%d nchildren=%zu text=%s\n"`
   - :4002 `"[conv-tmpl]   instantiated -> %p\n"`
4. **semantics/resolve_auto.cpp:1273** (`dbg`):
   - :1276 `"[resolve-auto] var %s @%u: inferred=%d dep=%d anchor=%d\n"` (inferred = AST NodeKind or -1)
5. **semantics/overload.cpp:15050** (`dbg_pick`):
   - :15052 `"[member-call] receiver tid canon=%s inst=%p method=%s\n"`

Measurement gap: to count "how often each ctor scorer decides" you need
new trace points, at minimum:
- I-2 return (:2944);
- each `prefer_*` replacement in I-14 (:6451-6466);
- I-22 pass-1 fallback (:5261);
- I-28 `pick_by_implicit_object` front-pick (lower_internal.h:6240);
- I-7 `unproven` (lower_internal.h:6714);
- I-29 ctor-first (lower_call.cpp:6428).

## 5. Target design — (a) one IR ranking function vs (b) decide once in semantics

| | (a) one ICS function, called by every IR site | (b) semantics decides, stamps the node, IR only reads |
|---|---|---|
| what exists | semantics' `pick_best` already ranks per argument with dominance (`compare_ics` overload.cpp:9376, `conv_dominates` :9514) — a lambda, to be extracted; `SemanticBindingVeto` (lower_class_init.cpp:5696) and `ctor_pick_arg_type` (:286) already bridge IR sites to semantic ranks/types; `pick_scalar_conversion` (I-7) is a faithful pairwise picker to fold in | `resolve_callee` pins a CtorDef for ONE shape (class-name call in a member body, overload.cpp:13478) and IR discards it (lower_call.cpp:4003-4011); `maybe_instantiate_template_ctor` and `pick_ctor_template` pre-instantiate / rank ctor templates without recording a pick; `user_conversion_exists` (S-7) builds the [over.match.copy] set but answers existence only |
| user-defined conversion sequences | engine owns [over.ics.user] incl. the second standard conversion; one [over.match.copy] set replaces ctor-first tiering (I-29) | semantics must model every UDC destination IR has, incl. by-value class slots it never sees as an initialisation |
| list-init | [over.match.list] phases + [over.ics.list] in the engine; the braced argument is a `Sequence::List`, which is also what removes the only untyped decisions measured (§4) | same rules, plus stamping onto `InitList` nodes that IR later regroups (`normalize_brace_elision` rewrites the tree) |
| references | `RefBinding` record from semantic types: cv, `&`/`&&`, reference-compatibility, array bound, derived-to-base — the facts the IR `Type` cannot carry | natural (semantic types) |
| ctor templates | deduced-not-instantiated candidates ranked jointly; only the winner instantiated | same, but semantics must also see inherited ctors and implicit specials, which today exist only as IR Functions |
| compiler-generated copies ([class.copy.elision]/3, by-value params, return, throw, aggregate elements, temporaries) | decided at the IR site, where `own_into` computes `InitCategory` — the engine gets an `Arg` with the category | **no AST node to stamp**; would need a new semantic pass that predicts every copy the lowering emits |
| instances | IR maps its `Function` to the instance clone's declaration and ranks there | pins sit on the PRIMARY's overloads and miss instance clones (lower_call.cpp:5228-5235) — the reason IR re-picks today |
| untyped argument | `Unknown` sequence → `Undecided` only when it decides → loud | semantics REJECTS a candidate for an uninferable argument (S-2, overload.cpp:6160-6175, CB-30) and leaves the call unpinned — the hole IR re-picking fills today; (b) keeps the hole |
| goldens / branches touched | every IR picker site (§2.1), ~160 unit + ~13 std diagnostic goldens whose wording moves to "ambiguous"; self-interp: cpplet's own src/ passes the ctor pickers on most TUs (§4) | all of the left column PLUS a new semantic pass on every TU — the scopes/resolve rungs run it on cpplet's own src/ |
| first deliverable | E1 (semantic, no behaviour change) and E3 (concrete ctors) each close issues on their own | nothing closes until the stamping pass AND the IR reader both land |

**Recommendation: (a), with the engine on semantic types and shared with
`pick_best`.** It is (a) in where the decision is made and (b) in what the
decision is computed from. That choice removes both the parallel scorers and
the semantics/IR disagreement (`sum_scalar` vs `sum_scalar_fn`), needs no new
pipeline pass, and keeps (b) open as a later relocation: once every IR site
calls `ics::best_viable`, moving a call to semantics is moving a call, not
writing a ranker. What (a) does NOT buy: semantic typing gaps (13 SEM issues
in §3) stay — the engine refuses loudly where today a scorer guesses.

## 6. Landing rule — how parallel scorers stay out

Four mechanical checks, in the shape of `ladder-judge` and the untyped
ratchet, plus one review rule. All are introduced by E0 and gate every later
landing that touches `src/ir/` or `src/semantics/overload.cpp`.

1. **`tools/ics-ratchet.sh` (static).** Pins in `tools/ics-baseline.txt`
   the reference count of every legacy ranking symbol of §2.1
   (`ctor_param_score`, `pick_constructor_by_types`, `prefer_*_ctor_template`,
   `rank_udc_template_against_concrete`, `pick_by_implicit_object`,
   `repick_method_by_score`, `pick_scalar_conversion`, `semantic_assign_pick`,
   `select_overload_by_target`, …). A count above its pin FAILS; a pin is
   lowered by the step that retires a use and is never raised by the script.
   It also FAILS on a NEW definition under `src/ir/` whose name matches
   `(score|rank|prefer|repick|better|_pick)` outside `ics.{h,cpp}` and the
   adapter — a heuristic, so a false positive is resolved in review by
   renaming, never by an allowlist entry for a ranker.
2. **`CPPLET_DBG_ICS=1` decision census (dynamic).** Every IR selection
   site reports `engine | legacy | undecided` per decision; the gate runs it
   over unit + std + own src/ and FAILS when `legacy` rises at any site or
   `undecided` is non-zero on a VALID program (the C6 shape: an exempt bucket
   only for Placeholder operands and after-error TUs, read from the census's
   own classifier).
3. **The pair corpus.** `tests/unit/tree_interp/ics_pair_*.in`: each test
   holds ONE argument shape spelled as a constructor call, a free-function
   call, a member call and (where it applies) an operator, and asserts the
   same verdict — same pick, or the same compile-time diagnosis. Every
   ranking fix of the milestone adds its shape here; the `sum_scalar` /
   `sum_scalar_fn` pair is the first one.
4. **The milestone's §3 rules unchanged**: `ladder-judge.py` by function (a
   gain in a new `ics: undecided` reason is a HOLD, read by reason per rule
   8), both rungs, the sweep and the FULL std for every step (each step is a
   widening change — rule 4).
5. **Review rule (no crutches, rule 6):** a fix that adds an integer score,
   a margin, a tie-break that runs only after a sum, or a post-pick `prefer_*`
   pass is REJECTED without review. Fix the rule in the engine or the
   candidate set.

## 7. Migration — steps, each landing alone through the full gate

Full gate = unit + full std (both under `CPPLET_UNTYPED_STRICT=1`), sweep,
ladder judged by function, rungs `parser` + `scopes` (+ the ladder-relevant
`resolve`/`lower` rungs for E3+), `ics-ratchet`, census; adversarial review.

| step | what lands | retires | expected closures |
|---|---|---|---|
| **E0** instruments | `CPPLET_DBG_ICS` census at the six pickers of §4 (the throw-away trace, made permanent and quiet); `tools/ics-ratchet.sh` + baseline; the first `ics_pair_*` tests (marked `.skip` on the issue that fixes them). No behaviour change. | — | none (the 23 PASSES of §3 are close candidates the owner can close now, each with a pinning test) |
| **E1** extract the engine | `src/semantics/ics.{h,cpp}`: `Sequence`, `compare`, `best_viable` lifted out of `pick_best` (the `compare_ics` / `conv_dominates` lambdas); `pick_best` calls it. Fix there the two semantic-ranker defects found: [over.ics.scs] null-pointer vs integral conversion (one rank), and the `X(S&&,bool)` vs `X(const S&,int)` miss (§2.4 `sum_vs_perarg_fn`, to be filed). | the `pick_best` lambdas; validate_ambiguous_calls' `ics_rank`/`better` (S-12) become callers | #1897, free-function half of #2651 |
| **E2** shadow mode | the IR adapter `callable_select::select` computes the engine verdict next to every legacy pick and the census prints disagreements. Triage table in this file: each disagreement is "legacy wrong" (an issue of §3 or a new one) or "engine gap" (a missing input). No behaviour change. | — | none; the gate for E3 is **engine gaps on the valid corpus = 0** |
| **E3** concrete constructors | `select_init_ctor` decides concrete ctors (own + inherited, explicit by context) through the engine; a tie is a lowering-time `ambiguous` diagnostic, not a null that falls into the aggregate route | I-2's sum and two tiers, I-3's bands for ctors, I-4, I-5, I-17's tie-break role, I-1 | #2326, #2035, #1276, #2653, #3126, #2650, #2981, #2282, #1275, #2773, #2651 (ctor half) |
| **E4** one route | the private cascades go through `select_init_ctor`: `lower_new_expr` ×2 (lower_call.cpp:625-1015, :1700-1890), `emit_member_ctor_call` (lower_class_init.cpp:8004), the class-name call that drops the semantic pin (lower_call.cpp:4036), and `pick_copy_or_move_ctor` (its probe-type encoding becomes an `Arg` with a category) | I-15 adapters, I-26's four patches, I-27's "is the pick trusted" predicates | #1170, #1400, the IR half of #2928 |
| **E5** ctor templates jointly | templates enter `candidates_ctor` deduced-not-instantiated; [over.match.best]/2.4-2.6 in the engine; only the winner instantiated | I-18, I-19, I-20, I-21, I-22's pass-1 "first that deduces" fallback, the margin-10 rules | #1913, #1297, #1333, #2539, #2644 (both shapes; the SFINAE-guard part of #2706 stays SEM) |
| **E6** one [over.match.copy] set | converting ctors and conversion functions in ONE set, explicit filtered by context, access checked on the selected function; `apply_user_conversion`'s class-destination arm and `convert_via_source_conversion_fn` become callers | I-29's ctor-first tiering, I-31's front-pick, the class-dst half of I-28 | #1510, #1977, #2358, #2772, #3061, #2731, #2771, #2474, #2424, #1094, #1220, #1855, #2735, #837 |
| **E7** scalar / bool / reference / list destinations | [over.match.conv], [over.match.ref], [over.match.list] candidate sets; `pick_il_constructor` ranks IL ctors and filters explicit; the built-in operand conversion ranks the built-in candidates | I-7 (folded in), I-23's "second IL ctor → null", I-28's reference tiers, I-32's exact-match rule | #2536, #2591, #3019, #1845, #2018, #1435, #2544; the `explicit_il_copy_list` probe (to be filed) |
| **E8** method re-pick and cleanup | I-8 / I-34 / I-35 / I-37 call the engine where semantics left the call unpinned; [P7]'s second scale deleted; `ics-ratchet` pins at 0 | I-8's sum, I-10's ambiguity-as-trigger role, `semantic_assign_pick`'s historical tie-break, I-35's exact-type duplicate of [over.over] | #2696, #286 (the umbrella), #1458 (verify the rescue path) |

Expected total: **42 of the 61 confirmed issues** close inside the
milestone: the 35 ranker-decided ones of §3 (#1726 and #2929, tagged ICS-S
by mechanism, stay with the semantic diagnostics below), the 5 missing
diagnostics whose natural owner is an IR picker (#1276, #837, #2771, #3019,
#2735), and 2 SEM-tagged rows whose missing fact — const and enum identity —
the semantic-type engine reads directly (#1435, #2544). The other 19 are its named dependencies, not its scope: SEM
(#2706, #2897, #2928 trait half, #2449, #3060, #973, #2752, #2764, #2553,
#3115, #1416(e)); semantic-side diagnostics (#1726, #1765, #1108, #2929,
#2702, #1093(2), #1465 private base); EH (#2269(4)). Several of them will
turn from silent to LOUD on the way (the engine refuses where a scorer
guessed); that is intended (rule 8).

## 8. Stop criteria

**Done** when: every site of §2.1 calls the engine or is deleted;
`ics-ratchet` pins are 0; the census reads `legacy = 0` and `undecided = 0`
on unit + std + own src/; the pair corpus passes; the 42 issues of §7 are
closed; the ladder is clean by function; no rung regressed.

**Stop and re-scope** (keep what landed — E0 and E1 are worth having alone):

- **S1** after E2: engine gaps on the valid corpus that two follow-up steps
  cannot close, or a disagreement rate above 1 % of decisions — the engine
  is missing an input class this inventory did not see.
- **S2** any step that can only land by making `Undecided` loud on a VALID
  program of the corpora or of own src/ (not a pre-existing Placeholder):
  park the step behind a named constant citing the producer issue (the C5
  rule), file the producer, continue with the next step only if it does not
  depend on it.
- **S3** the lowering phase (`CPPLET_PHASE_TIMING`, ladder and unit) slower
  by more than 15 % against E2's baseline after a step's own optimisation —
  the engine is on the hottest path of the lowerer (§4 call counts).
- **S4** a rung regression or a ladder function gain not fixed within the
  step's review rounds: revert the step.
- **S5** time-box: if E3 has not landed within two weeks of E0, the owner
  re-decides the milestone.

## 9. Risk

- **Performance.** The IR ctor pickers ran ~0.88 M times over the unit
  corpus and ~0.24 M over 146 std tests (§4); a semantic-type `Arg` per
  argument is costlier than an IR `TypePtr`. Mitigation: build each `Arg`
  once per call site (today the same argument is re-described for every
  stage of the cascade), memoise `Sequence` per (Arg, param type).
- **Golden churn.** ~67 unit goldens mention "ambiguous", 35 "no viable
  conversion", 26 "is explicit", 16 "only constructor of", 13 "aggregate
  route", 3 "no callable copy" (std: 13 in all). Wording changes are
  expected in E3/E6; each must be read before blessing (house rule).
- **Behaviour changes in std.** The std corpus was made to pass on today's
  picks; a correct engine will move some. The full std is in every step's
  gate; a std test that starts failing is triaged as "std/ relied on a wrong
  pick" (fix the header per the std policy) or "engine gap" (S1).
- **The [P*] policies.** callable_select.h's [P1]-[P10] encode differences
  between the old copies on purpose (e.g. [P8]'s 4-kind lvalue list, [P10]'s
  flag-blind rref peek). Each must be retired by a decision written into the
  step, not by accident.
- **Where the standard and the compilers part.** CWG2327 (a conversion
  function vs a constructor of the destination, #2731) — clang follows the
  CWG direction, the C++23 text says ambiguous. Owner rule: the standard
  decides; where it is ambiguous, gcc/clang. Decide once in E6 and pin it in
  the pair corpus.
- **Untyped beyond IR.** §4 measures IR types at the pickers; the engine
  reads SEMANTIC types, whose gaps are different (`infer_type` on instance
  clones). E2's census measures exactly that before anything switches.

## 10. Size

Nine steps (E0-E8), seven of them behavioural, each with its own review
rounds and full gate. The precedent milestone took a month for four families
whose sites were smaller and colder. Estimate **5-8 weeks** of fix-wave
time, the upper end weighted for the unknowns of E2's triage; no date is
promised past E3 (S5).
