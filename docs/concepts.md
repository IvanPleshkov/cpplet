# Concepts — multi-tier plan

C++20 concepts: named, reusable constraints on template parameters,
with a constraint-evaluation engine that gates overload candidates
and breaks ties between competing templates. Roadmap entry **B4**.

The good news: the parser already shepherds the syntax through.
`concept Name = constraint;` folds via [`concept_decl.cpp`](../src/parser/rules/concept_decl.cpp)
(40 lines), and `requires(params) { body }` folds via
[`requires_expr.cpp`](../src/parser/rules/requires_expr.cpp) (44 lines)
as an opaque Expr-shape. `TemplateDecl` already accepts `ConceptDecl`
as a wrapped inner. `DeclKind::Concept` exists in the enum.

**Status: all five tiers below have landed.** Concepts register in the
symbol table, [`constraint.cpp`](../src/semantics/constraint.cpp)
(~1400 lines) evaluates constraints, and `requires`-clauses,
type-constrained parameters (`template<MyConcept T>`), concept-ids in
value position (`Small<T>`) and subsumption-based partial ordering all
gate overload resolution. What follows is the original tier plan, kept
as the design record; individual evaluator gaps that remain are tracked
as `area:semantics` GitHub issues rather than as unfinished tiers.

Approach (as planned): peel off five tiers. Tier 1 closes the parse-side
gaps and gets every concept-flavoured shape through scope-builder with
constraints treated as "always true". From there, each tier turns on
more of the evaluator.

## Tier 1 — Scope-binding + remaining parse shapes

Goal: every concept-flavoured C++20 source compiles cleanly through
parse + scope-bind. Constraints are recorded but evaluated as
"always-satisfied". No overload-resolution change yet.

### Parser

Three new shapes; all small extensions to existing rules.

1. **Trailing `requires`-clause on template parameters**:
   `template<typename T> requires P<T> void f(T);`
   Lives between the `TemplateParamList` and the wrapped decl.
   Extend `template-decl` to absorb an optional Expr between the
   two existing children, recorded as a third child
   `TemplateRequires`.

2. **Trailing `requires`-clause on function declarators**:
   `template<typename T> void f(T) requires P<T>;`
   Sits after the function's `ParamList` (and after `noexcept`,
   trailing-return). Cleanest spot: extend `func-decl` / `func-def`
   to absorb a trailing `requires Expr` segment, attached to the
   FuncDecl/FuncDef under a fresh child.

3. **Type-constrained template parameter**:
   `template<MyConcept T>` — a `NameRef` of a concept appears where
   `typename`/`class` lives. The simplest model: in
   `template-param-list`, accept a leading NameRef instead of `class`
   /`typename`; record the constraint on the resulting
   `TemplateTypeParam` (new child or new field). Equivalent to
   desugaring to `requires MyConcept<T>`.

### Scope-builder

- Register `ConceptDecl` as a `Declaration` with `DeclKind::Concept`.
  Body = the constraint Expr (children[1] of ConceptDecl). Template
  parameter list from the wrapping `TemplateDecl` becomes its
  template-params slot (reuse the existing template-param attachment
  path).
- Concept declarations are name-lookup-able (`MyConcept<int>` resolves
  through the regular lookup path to a Concept-kind Declaration).
- Trailing `requires`-clauses on templates: stash on the Declaration
  via a new optional `constraint_expr` slot (owning `unique_ptr<Node>`).

### Picker

No behavioural change yet. The constraint slot exists but a stub
`evaluate_constraint(...) -> bool` returns `true`. This keeps Tier 1
strictly non-breaking — every existing test passes, and constrained
templates simply don't yet filter overload sets.

### Out of scope this tier

- Constraint evaluation (Tier 2+).
- Subsumption tie-breaking (Tier 5).
- Atomic-constraint normalisation (Tier 2 sketches a minimum form).

## Tier 2 — Atomic constraint evaluation

Goal: `Concept<Args>` as a constraint expression actually checks. A
template parameter `T` constrained by `MyConcept<T>` filters
candidates in the picker.

### Constraint evaluator

Add `semantics/constraint.cpp` with:

```cpp
struct ConstraintResult {
    bool satisfied;
    // Diagnostics-only: which atomic sub-constraint failed.
    const Node* failed_at = nullptr;
};

ConstraintResult evaluate_constraint(
    const Node& expr,
    const SubstitutionMap& mapping,
    const SubstitutionPackMap* packs,
    SymbolTable& st);
```

Atomic constraint shapes recognised by Tier 2:

1. **Concept-id**: `NameRef → Concept` resolved through lookup, with
   a `TemplateId` of concept-args. Substitute mapping into args, look
   up the concept's body, recursively evaluate.
2. **Boolean literal**: `true`/`false` (constant-folded).
3. **Logical AND/OR/NOT** of the above, i.e. `BinaryOp(&&)`,
   `BinaryOp(||)`, `UnaryOp(!)`. Short-circuit.

Anything else falls back to "satisfied" with a TODO marker — we'll
turn those on in Tiers 3-4.

### Picker hookup

In [`overload_candidates.cpp`](../src/semantics/overload_candidates.cpp) `pick_best`:

- After argument-count match and deduction, but before ranking,
  call `evaluate_constraint` on each candidate's
  `constraint_expr` (if present). Candidates whose constraint is
  not satisfied are pruned.
- This is the SFINAE-adjacent path. Substitution failure inside the
  constraint expression's evaluation is treated as
  `satisfied = false` (not a hard error), matching how
  [`slice6-sfinae.md`](templates/slice6-sfinae.md) handles failure
  in immediate context.

### Worked example end-to-end

```cpp
template<typename T> concept Integral = __is_integral(T);  // builtin
template<Integral T> T square(T x) { return x * x; }
square(3);    // picks: T = int satisfies Integral
square(3.0);  // candidate filtered: T = double, Integral fails
```

This minimum is enough to round-trip the `std::same_as`-style
concepts that std-lib headers care most about, *as long as* the
concept's body is purely `__is_integral`-style atomic.

## Tier 3 — Simple requirements inside `requires { … }`

Goal: `requires { expr; }` actually checks whether `expr` is
well-formed under substitution. This is the meat of concept
ergonomics.

### Grammar refinement

Today `RequiresExpr` stores its body as an opaque `Block`. Tier 3
revisits the body as a sequence of **requirement** entries:

- `expr;` — simple requirement.
- `typename Type;` — type requirement.
- `{ expr } [-> Concept];` — compound requirement.
- `requires bool-expr;` — nested requirement.

Each entry parses as its own `Requirement` node-kind. We can extend
`requires-expr` to re-walk its body and classify entries (or do it
in scope-builder at registration time — opportunistic, depending on
ordering pain).

### Evaluator

For a **simple requirement** `expr;`, the check is "after
substitution, is `expr` syntactically well-formed?". This piggy-backs
on the SFINAE `SubstitutionResult` flag from slice 6: call
`substitute(expr, mapping)` and inspect `ok`. If `ok == false`, the
requirement fails.

Tier 3 ships simple requirements only. Type / compound / nested
requirements are stubbed to "satisfied" with TODO markers.

## Tier 4 — Compound + type + nested requirements

Goal: full `requires`-body coverage.

- **Type requirement** (`typename T::iterator;`): check that the
  named type substitutes to a well-formed type — same
  `SubstitutionResult` flag, but the post-substitute shape must be a
  Type-kind node.
- **Compound requirement** (`{ expr } -> Concept;`): substitute and
  well-formedness-check the expression (Tier 3 path), then
  additionally check that the result type satisfies the trailing
  concept (Tier 2 path). Optional `noexcept` modifier deferred —
  cpplet doesn't track noexcept-ness in expression types.
- **Nested requirement** (`requires P<T>;`): recurse directly into
  `evaluate_constraint`.

### What gets harder

The "result type" of a compound requirement needs cpplet to compute
the type of an arbitrary expression after substitution. We already
have this via `infer_type` for the call sites that ask. Concepts
extends the surface: more shapes will reach `infer_type` than
before. Expect to fix a handful of "type of X not inferred" gaps as
real concept bodies hit them; treat as side work that lights up
incrementally.

## Tier 5 — Subsumption / partial ordering by constraints

Goal: when two candidate templates both satisfy their constraints,
the **more-constrained** one wins. Builds on M1's
`is_more_specialized` partial-ordering tie-breaker (deduce.h:72).

### What "more constrained" means

The standard's subsumption rule: candidate A subsumes B iff every
atomic constraint of B is implied by some atomic constraint of A,
after normalising both into conjunctive-disjunctive normal form. A
"wins" the tie-break iff A subsumes B but B does not subsume A.

### Implementation choice

Two options, pick by appetite:

1. **Proper subsumption** (faithful): normalise constraint
   expressions to CNF/DNF over atomic constraints (concept-ids +
   nested), then implement the implication check. Standard-conformant
   but ≥100 lines of normalisation + matching code.

2. **"Constrained beats unconstrained" tie-break** (pragmatic): a
   candidate with any constraint beats a candidate with none. Two
   constrained candidates tie unless one strictly extends the other
   (textual superset of atomic constraint conjuncts). Misses
   pathological cases the standard catches, but covers the dominant
   real-world pattern.

Recommendation: ship option 2 as Tier 5, defer option 1 as Tier 5.5
behind the `subsumption-strict` flag. The roadmap's
[`feedback_cheap_standards_features`](../README.md) energy says
land the cheap form, escalate only when a real std-lib header
forces our hand.

### Picker integration

Tie-break sits **after** M1's `is_more_specialized` template-pattern
check. Order matters: a more-specialised primary template wins
outright; only when patterns are equally specialised do we consult
constraints.

## Cross-tier scaffolding (Tier 1 lands these)

- `Declaration::constraint_expr` — `std::unique_ptr<Node>` slot for
  trailing `requires`-clauses and type-constrained-param desugars.
- `DeclKind::Concept` already exists; scope-builder finally uses it.
- Concept declarations stored in the symbol table; lookup unchanged.
- New stub `evaluate_constraint` returns `true`. Each subsequent
  tier turns on a constraint shape.

## Touchpoints by file

| File | Tier(s) | Change |
|------|---------|--------|
| [`parser/rules/template_decl.cpp`](../src/parser/rules/template_decl.cpp) | 1 | Accept trailing `requires Expr` between TemplateParamList and decl; thread NameRef-as-constraint in TemplateParamListRule. |
| [`parser/rules/func_decl.cpp`](../src/parser/rules/func_decl.cpp) / `func_def.cpp` | 1 | Accept trailing `requires Expr` after declarator. |
| [`parser/rules/requires_expr.cpp`](../src/parser/rules/requires_expr.cpp) | 3 | Re-classify body entries into Requirement nodes. |
| [`semantics/scope_builder.cpp`](../src/semantics/scope_builder.cpp) | 1 | Register ConceptDecl; attach constraint_expr to template-wrapped decls. |
| [`semantics/declaration.h`](../src/semantics/declaration.h) | 1 | Add `constraint_expr` slot. |
| `semantics/constraint.cpp` (new) | 2-4 | `evaluate_constraint` + atomic / requirement handlers. |
| [`semantics/overload_signature.cpp`](../src/semantics/overload_signature.cpp), [`semantics/overload_candidates.cpp`](../src/semantics/overload_candidates.cpp) | 2, 5 | Prune candidates whose constraints fail; subsumption tie-break. |
| [`semantics/substitute.cpp`](../src/semantics/substitute.cpp) | 3, 4 | (Likely unchanged — Tier 3+ piggy-back on existing SFINAE `ok` flag.) |

## What we deliberately defer

- **Compound requirement's result-type-satisfies-Concept check**
  (`{ expr } -> Concept;`): **closed.** `synthesise_req_param_scope`
  registers the requires-expr's parameters as Variable Declarations
  on a synthetic `Function` scope (param's substituted type lives in
  `Declaration::synthesized_type`); `check_compound_result_type`
  substitutes the expression against the outer mapping, infers its
  type against that synthetic scope, synthesises
  `Concept<inferred_type, …>`, and routes the result through
  `eval_concept_id`. Test: `concepts_compound_result_type.in`.
- **Abbreviated function templates** (`void f(Concept auto x)` /
  plain `void f(auto x)`): **closed under M5** via
  `abbreviate_function_templates` — `auto` params synthesize fresh
  template parameters, concept-prefixed `auto` injects an implicit
  `C<__auto_N>` atom into the wrapping `TemplateDecl`'s constraint.
- **Strict standard subsumption with concept-id mapping-tagged
  identity** (the "Tier 5.5" extension). **Concept-id inlining is
  closed (#367)**; the remaining gap is narrower than it was.
  `normalize` now recurses into a concept's body under a mapping from
  its parameters to the concept-id's arguments, so
  `SignedIntegral<T>` (= `Integral<T> && __is_signed(T)`) subsumes
  `Integral<T>` — the dominant real-world concept pattern. Each
  inlined atom carries provenance (the address of its defining node
  inside the concept), which is what stops two same-bodied concepts
  (`concept A = true;` / `concept B = true;`) collapsing into one
  atom. Atoms written directly in a requires-clause keep null
  provenance and still compare structurally, so two declarations that
  spell the same atom by hand continue to subsume each other — that
  leniency is a deliberate cpplet deviation from the standard's
  per-declaration atom identity. Test:
  `constraint_concept_id_subsumption.in`. **Still deferred:** the
  standard's full parameter-mapping-tagged identity (two references to
  the same concept with *different* argument mappings must compare as
  distinct atoms); today the substituted atom trees are compared
  structurally instead.
- **Variable-template trait evaluation in concept bodies**
  (`concept Foo = is_X_v<T>;`): the trait reference is a TemplateId
  that lookup_concept doesn't recognise, so `eval_concept_id` returns
  conservatively `satisfied=true`. Truly-discriminating evaluation
  would need constexpr instantiation + `::value` fold on the
  substituted trait. Practical impact: bodies that delegate
  exclusively to `is_*_v` traits gate as conservatively-satisfied.
  The compound result-type check is unaffected — that path runs the
  concept-id through eval_concept_id directly on a known concept.
- **Concept refinement / requires-clause on partial specialisations**
  beyond what falls out for free. M1's specialisation machinery
  doesn't need constraints to work today; adding them is a fold-in
  later if needed.
- **Diagnostic quality**: cpplet's concept-failure messages will be
  the bare minimum ("constraint not satisfied at ..."). Real
  compilers spent years on this; we don't.
- **Concept literal `bool` constant**: the standard allows
  `concept Foo = bool-constant;` — already covered by Tier 2's
  bool-literal atom.

## Out of scope: standard concept library

This plan covers the **language mechanism** for concepts. It does
*not* cover making `<concepts>` (or its `<type_traits>` substrate)
actually parse and evaluate. That work is comparable in size to B4
itself and lives under its own roadmap entry **B4.5 — Standard
concept library**.

State today:
- [std/concepts](../std/concepts) (171 lines) and
  [std/type_traits](../std/type_traits) (554 lines) are skeleton
  headers with the right signatures and dependency graph.
- [intrinsics.md](intrinsics.md) catalogues ~25
  type-trait intrinsics (`__is_integral`, `__is_base_of`,
  `__is_constructible`, `__is_convertible_to`, …) plus `declval`,
  `__builtin_addressof`, `va_*` family.
- Parsing either header today **segfaults** (SIGSEGV on
  `--dump-ast`). None of the `__is_*` intrinsics is implemented.

What B4.5 needs to deliver — none of it is in this plan:
- A type-trait intrinsic mechanism (NodeKind + builtin evaluator
  that consults the type of its argument). Each of the ~25
  intrinsics from `intrinsics.md` gets a small dedicated handler.
- A `declval<T>()` special-case (returns `T&&` as an unevaluated
  value-category-bearing expression — required for compound
  requirements like `requires { static_cast<To>(declval<From>()); }`).
- Parse-cleanliness across the full [std/type_traits](../std/type_traits)
  header (member-pointer partial specs, cv-qualifier propagation,
  `T C::*` shapes, variadic `is_constructible<T, Args...>`,
  `T[N]` array-with-size partial specs). Today's segfault is the
  first thing to fix.
- Integration tests that exercise real `std::same_as<int, int>`,
  `std::integral<T>`, `std::convertible_to<From, To>` through the
  Tier 2-4 evaluator from B4.

The split keeps B4 bounded — synthetic test concepts like
`MyIntegral`, `MyConvertible` exercise every Tier without dragging
stdlib intrinsics in. B4.5 turns on the std layer once B4 is done,
and at that point the evaluator engine doesn't need new code — it
just gets a wider source of constraints to chew on.

## Sequencing inside the project

Tiers ship as separate commits / PRs. Order matters:

1. Tier 1 — no test regressions, no behaviour change. Pure
   scaffolding. Safe to merge anytime.
2. Tier 2 — first behavioural change; new golden tests for
   `Integral`-style concepts.
3. Tier 3 — unlocks the bulk of real-world concept usage; expect to
   touch `infer_type` callers along the way.
4. Tier 4 — closes the requires-body grammar.
5. Tier 5 — overload-resolution tie-break by constraints.

Each tier should ship with a golden test exercising at least one new
constraint shape, plus regression on prior tiers. Roadmap's M-table
entry for B4 flips to ✅ when Tiers 1-4 land; subsumption sits as a
separate row if Tier 5 escalates to the strict form.

## See also

- [`templates/slice6-sfinae.md`](templates/slice6-sfinae.md) — the
  `SubstitutionResult.ok` flag that Tier 3 piggy-backs on.
- [`templates/slice5-overload-resolution.md`](templates/slice5-overload-resolution.md)
  — the picker that Tier 2 hooks into.
- [`roadmap.md`](roadmap.md) entry B4 (Concepts) and S14 (concept
  declarations subset).
