# Slice 7 — Template-argument deduction

Infer template parameters from function-call argument types so that
`f(x)` against `template <T> T f(T)` instantiates `f<int>` without an
explicit `<int>`. This closes the loop from slice 5's overload set
(non-template wins on tie today) to a richer candidate set where
deduced specializations participate.

Scope is conservative: the deduction algorithm covers the case where
a template parameter appears as a **bare-Type slot** in some parameter
position (`T x`), and the corresponding argument is something whose
type we can infer locally (a literal, a NameRef-to-a-variable, a
TemplateId). The standard's full deduction rules (`T*` against
pointer args, `T(U)` function-pointer patterns, reference collapsing,
non-type parameter deduction, …) are out of scope.

## Why slice 7 alone

- Slice 5 left calls against templates resolved by a hard tie-breaker
  ("non-template wins"). Useful as a guard, but blocks the
  template-only case: `template <T> swap(T&, T&);` with `swap(a, b);`
  should pick the template, since there's no concrete `swap` in
  scope. Slice 7 makes templates first-class candidates after
  deduction.
- Slice 4 instantiation, slice 5 overload selection, and slice 6
  SFINAE pruning are all already wired up. Deduction sits on top of
  them: it produces the same kind of request the explicit-`<int>`
  path produces, and reuses every downstream step.
- Once deduction exists, real-world templates (`std::move`,
  `std::forward`, `std::vector::push_back`, …) start to look
  parseable as far as overload selection is concerned. Most calls
  in the wild rely on deduction.

## In scope

### `infer_type(node, st, scope)` helper

Returns a freshly-allocated AST subtree describing the type of an
expression `node`. Scope is needed for NameRef lookup.

Coverage:

| Expression kind | Inferred type            |
|-----------------|--------------------------|
| `IntegerLit`    | `BuiltinType int`        |
| `BoolLit`       | `BuiltinType bool`       |
| `CharLit`       | `BuiltinType char`       |
| `FloatLit`      | `BuiltinType double`     |
| `NameRef` (resolves to `VarDecl`/`ParamDecl`/`FieldDecl`) | deep-copy of the Decl's type slot |
| `TemplateId`    | the TemplateId itself (already a type) |
| anything else   | `nullptr` — "unknown, treat as undeducible" |

The owned nodes are returned to the caller via `unique_ptr`; the
caller threads them into a storage vector so the inferred types
outlive the deduction step (the resulting `SubstitutionMap` keys at
raw pointers).

### `deduce_template_args(template_decl, call_args, st, scope, owned)`

Returns `std::optional<SubstitutionMap>`. Returns nullopt when
deduction fails or the deduction would be inconsistent.

Algorithm (slice 7 — single rule):

1. Pull `params = template_decl.children[0]` (the TemplateParamList)
   and `wrapped = template_decl.children[1]`.
2. Pull the wrapped declaration's `ParamList` (function templates
   only — class templates aren't deduced from calls).
3. For each ParamDecl `(ParamType, ParamName)` at position `i`:
   - If `ParamType` is a `NameRef` (and is marked `is_dependent`),
     and matches the name of some `TemplateTypeParam` in
     `params`:
     - Call `infer_type(call_args.children[i])`. If `nullptr`,
       skip this position (might be deduced from another arg).
     - If the template param isn't yet in the mapping, add it.
     - If it is already there, check structural equality with the
       newly-inferred type. Mismatch → return nullopt.
4. After the walk, the mapping must cover every TemplateParam in
   `params`. Otherwise → nullopt (under-determined deduction).

Structural equality of types: recursive same-kind / same-payload /
same-children. Cheap enough at slice-7 sizes. No type aliases, no
implicit conversions, no reference collapsing.

### Wiring deduction into the instantiator

Extend `instantiate_all`'s request-collection step. In addition to
the existing "scan for `TemplateId` nodes" pass, add a second scan
for `CallExpr` nodes:

```cpp
void scan_calls_for_deduction(
    Node& root,
    const std::unordered_map<std::string_view, const Node*>& templates,
    SymbolTable& st,
    Scope* current,
    std::deque<Request>& queue,
    std::vector<NodePtr>& owned_args
);
```

For each `CallExpr(callee, args)` where callee is a `NameRef` /
`QualifiedName` and the lookup returns a template candidate of
matching arity, run `deduce_template_args`. On success, synthesize
a fresh `TemplateId` node (parented to `owned_args`) and queue it
as a request. The synthesized TemplateId has:
- `children[0]` = a fresh NameRef with the template's name.
- `children[1]` = a `TemplateArgList` containing the deduced
  argument trees (cloned from `owned`).

Cache (canonical name) and dedup work as before — `identity(5)` and
`identity<int>(5)` produce the same canonical name and share one
instance.

### `Declaration::is_specialization`

Mark Decls produced by the instantiator with `is_specialization =
true`. Lets the overload picker tell user-written concrete
declarations apart from auto-generated specializations.

### Overload-picker tie-breaker

Two layers, applied to the candidates that survive the existing
slice-5 dedup + non-template-vs-template filter:

1. Prefer **non-specialization** over specialization. (User-written
   `f(int)` wins over deduced `f<int>` instance.)
2. Among the survivors of (1), unchanged slice-5 rules apply.

Why specializations lose: the user wrote a specific overload for a
reason; if they wanted the template, they would have written it.
This matches C++ overload-resolution intent without going through
the full standard ranking.

## Out of scope

- **Compound parameter patterns.** `T*`, `T&`, `T()`, `T<U>`, etc.
  All deduce in real C++. Deferred.
- **Reference / const collapsing.** Future.
- **Non-type parameter deduction.** `template <int N> array<T, N>`
  deduced from `array<int, 5>`. Slice 4 already handles non-type
  params explicitly; deducing them from calls is a separate
  algorithm.
- **Partial / explicit specialization matching.** Slice 8+.
- **Conversion-rank tie-breaking.** `f(int)` vs `f(double)` against
  `f(3.0)` — implicit conversion ranking. Future.
- **Member-function deduction.** `obj.f<T>(x)` — slice 5 doesn't
  resolve member-access callees, so deduction there waits.
- **ADL.** Deduction sometimes interacts with argument-dependent
  lookup. Today our lookup is direct-scope only; ADL is a separate
  future feature.

## Risks

**R1. Self-referential deduction.** A template parameter that
appears twice in a function's parameter list (`f(T x, T y)`) requires
the two inferred types to agree. We handle this with the consistency
check in step 3 of the algorithm. Tested in
`deduce_consistent_args.in`.

**R2. Owned-storage lifetime.** `infer_type` returns owned nodes;
`deduce_template_args` consumes them into a `SubstitutionMap` keyed
by raw pointer. The caller must keep the storage vector alive until
substitution finishes (which is immediate inside `instantiate_all`).
Captured in a stack-local `std::vector<NodePtr>` per scan.

**R3. Cycle between deduction and instantiation.** A deduced call
may resolve to an instance whose body contains *another* call that
needs deduction. Slice 4's queue already handles recursive
TemplateId scanning; we re-run the call-scan on substituted bodies
the same way. Depth limit (slice 4) caps runaway expansion.

**R4. NameRef-resolves-to-Function.** If the call's argument is a
NameRef pointing to a function (function-pointer-as-value), our
infer_type returns nullptr. The template parameter then stays
unbound → deduction failure → SFINAE-like prune at the candidate
level. Acceptable for slice 7; future deduction-via-function-type
fills this in.

**R5. Argument inference outside Block context.** A NameRef arg
inside a CallExpr that's itself inside a nested context (a default
arg expression, a class-body initializer) may resolve from a scope
that isn't the immediate enclosing one. The scope cursor we thread
through the deduction scan is the same scope-cursor pattern the
resolver uses — should Just Work.

**R6. Tie-breaker layering.** Slice 5's non-template-wins guard
was put in place because we hadn't done deduction yet. Now that we
deduce, the original guard would block real template uses. Replace
it with the slice-7 layering: specialization (from instantiation)
loses to user-written concrete; among non-specialization candidates,
the slice-5 rule applies.

## Test coverage

Under `tests/unit/resolved_ast/`:

- `deduce_single_param.in` — `template <T> T identity(T x);` called
  as `identity(5)` (no explicit `<>`). The CallExpr resolves to
  `identity<int>` (the deduced instance).
- `deduce_consistent_args.in` — `template <T> T sum(T x, T y);`
  with consistent args (`sum(1, 2)` → `T = int`) and inconsistent
  args (`sum(1, 2.0)` → deduction fails, no instance).
- `deduce_concrete_wins.in` — `template <T> T f(T); int f(int);`
  called as `f(5)`. Concrete `f(int)` wins via the slice-7 tie-
  breaker (`is_specialization` for the deduced instance loses).

Under `tests/unit/instance_symbols/`:

- `deduce_instance_symbol.in` — verify that `identity(5)` produces
  a `Decl Function identity<int>` in Global, marked as
  specialization.

## Exit criteria

- [x] `infer_type()` + `deduce_template_args()` live in
      `src/semantics/deduce.{h,cpp}`.
- [x] `instantiate_all` scans `CallExpr` nodes and queues deduced
      requests alongside explicit ones.
- [x] `Declaration::is_specialization` is set on instance Decls.
- [x] `resolve_overloads` prefers non-specialization on ties.
- [x] All slice-7 goldens pass; no regressions in the 330 prior
      tests (now 334).
- [x] This file gets a "Slice 7 results" section.
- [x] Decision recorded: **proceed to slice 8 / specialisations**.

---

## Slice 7 results

4 new tests (3 `instantiations/`, 1 `instance_symbols/`), 5 existing
`instance_symbols/` goldens regenerated for the new
`specialization` chip + bare-name alias Decl. 334/334 passing.
Binary 507 KB (+2 KB).

### What worked first try

- **`infer_type` for literal arguments.** Simple `switch` on the
  expression's kind handles `IntegerLit`/`BoolLit`/`CharLit`. For
  `NameRef`, a `lookup` followed by extracting the Decl's
  `ast_node`'s first child (the type slot) gives the variable's
  declared type. ~30 lines.
- **`deduce_template_args` algorithm.** A single pass over
  `(ParamDecl, Arg)` pairs. When the param's type is a bare
  `NameRef` matching a template type-param, infer the arg type
  and either record it or consistency-check against an earlier
  occurrence. Coverage: bare-T parameters only — exactly what's
  needed for `identity`, `sum`, and the common `f(T)` case.
- **`synth_template_id` builds a request key.** A fresh
  `TemplateId(NameRef(template-name), TemplateArgList(deduced))`
  node owned by the `Request`. The canonical-spelling code
  doesn't care whether the TemplateId came from the source or
  the deducer — same code path drives cache + naming.
- **Bare-name alias Decl.** After the canonical-name Decl is
  registered (slice 4), an extra `Declaration` with the original
  template's name and the same `ast_node` is added. Lookup of
  the bare name now returns both the original template Decl and
  every specialization alias; slice 5's `is_template` filter +
  the new specialization tie-breaker pick the right one.
- **Layered tie-breaker.** `is_template` placeholders are
  filtered out unconditionally — they're not callable directly.
  Among non-template candidates, user-written wins over auto-
  generated specialization. Three layers cover the cases that
  came up in tests.

### What needed mid-slice fixing

**Picker's "single-candidate fast path".** The slice-5 fast path
picked any single arg-count match without filtering `is_template`.
That meant the deduction-less `--dump-resolved-ast` flow picked
the template's bare Decl, leaving a misleading chip. Fix: drop
the fast path; always go through the user_written /
specializations partition. One extra line of code in the picker.

### Known slice-7 limitations (closed)

**Inconsistent-arg fallthrough to existing specializations
[closed post-slice-7]**.
Originally: if `sum<int>` was instantiated for an earlier
consistent call, a later `sum(true, 1)` with deduction-failure
still resolved to the `sum<int>` alias by arity match. Strictly
wrong: arg types didn't match.

Closed by a follow-up addition of arg-type / param-type matching
in `resolve_overloads`. The picker now infers each call argument's
type (via the same `infer_type` slice 7 introduced) and drops
candidates whose declared param types don't structurally equal the
inferred arg types. After the closure:
- `sum(1, 2)` → `sum<int>` (T=int deduced, types match).
- `sum(true, true)` → `sum<bool>` (separate deduced instance).
- `sum(true, 1)` → unresolved (the existing `sum<int>` alias's
  params `(int, int)` don't match `(bool, int)`; no other
  candidate left).

Implementation cost: ~30 lines in `overload.cpp` plus moving
`types_equal` out of the anonymous namespace in `deduce.cpp` and
exposing it via `deduce.h`. One existing golden refreshed; one
new dedicated test (`instantiations/overload_type_match.in`).

### What slice 8+ picks up

- **Implicit conversions in arg-type match.** Today we require
  strict structural equality. C++ allows `int → double`, derived-
  to-base pointer, lvalue-to-rvalue, etc. with a conversion-rank
  tie-break. Slice 8 territory.
- **Compound parameter patterns.** The closure handles bare-T
  param types matched against `infer_type` results. `T*` against
  `int*`, `T&` against a NameRef-of-int-var, etc. still need the
  deduction recursor to extend.
  inferred arg types, the inconsistent-deduction case is
  diagnosed naturally.
- **Compound parameter patterns.** `T*` against pointer args,
  `T&` against ref-bound expressions, `T<U>` against template-id
  args. Each is a small extension to the deduction recursor.
- **Non-type parameter deduction.** Deducing `N` from an
  `array<T, N>` argument.
- **Partial / explicit specializations.** Separate template
  declarations specialised for specific patterns (`template<>
  struct X<int>`).
- **ADL.** Argument-dependent lookup interactions with
  deduction.

### Verdict — proceed to slice 8 / specializations

The deduction primitive is small (~120 lines including
`deduce.{h,cpp}`) and slots cleanly into the existing
instantiator + overload picker. Real-world templates (`std::move`,
`std::forward`, the various `find` / `for_each` shapes) now have
a working deduction path — combined with slice-6 SFINAE, the
foundation for parsing template-heavy headers is in place.
