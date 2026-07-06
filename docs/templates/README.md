# Templates — multi-slice plan

Templates are the largest remaining feature in C++. Real compilers
have spent decades on them. We attack incrementally, with each slice
landing as a self-contained step.

The architectural insight from our pre-templates discussion: every
form of compiler "deferred decision under multiple alternatives" can
be expressed through the same `Ambiguous`-style mechanism. The
parser already uses *eager* Ambiguous for cast-vs-binop. SFINAE /
overload resolution use the same shape but with *demand-driven*
resolution (the alternatives stay until a consumer forces a choice).

That dichotomy guides slicing: slices 1-4 reuse the existing eager
Ambiguous; the demand-driven extension lands as part of slice 5,
when there's a concrete consumer (overload resolution).

## Slices

### Slice 1 — Template syntax (parser-only)
Recognise template declarations and template-ids. The `<` ambiguity
becomes `Ambiguous { TemplateId, BinaryOpChain }`, resolved eagerly
by lookup ("is `f` a template name?"). Named casts
(`static_cast<T>(x)` and friends) fall out of the same machinery.
**Does not** mark dependent names, **does not** instantiate.

### Slice 2 — Template-parameter scope and dependent names
Build `TemplateParams` scopes when a template declaration is parsed.
Mark `NameRef`s that resolve to template parameters as dependent.
Lookup recognises the dependent marker but doesn't yet substitute.

### Slice 3 — Substitution primitive
Add `substitute(node, mapping)` — deep-copy of an AST subtree with
template parameters replaced by concrete arguments. Operates on the
already-parsed AST; never re-invokes the parser. Sharing of
non-dependent subtrees is an optional perf improvement.

### Slice 4 — Instantiation work queue
When a template-id is used with concrete arguments, queue an
instantiation request. The instantiator dequeues, runs `substitute`,
then re-resolves dependent names in the substituted subtree.
Caching by (template, args) tuple. Depth-limited (default 1024).
**No SFINAE yet** — substitution failure is a hard error.

### Slice 5 — Demand-driven Ambiguous + basic overload resolution
The `Ambiguous` mechanism gains the demand-driven mode. Overload
sets (multiple candidate functions for a call) become Ambiguous
nodes that stay in the AST until a consumer forces resolution.
Simple overload resolution: argument-count match, exact-type match.
**No SFINAE yet.**

### Slice 6 — SFINAE
Substitution-failure-is-not-an-error for template candidates in an
overload set. Implemented as an extension of demand-driven
Ambiguous: forcing an overload set tries each candidate's
substitution; failures in "immediate context" prune the candidate;
failures in "deep context" propagate as hard errors. Definition of
immediate context: function signature (parameter types, return
type), `requires` clause, default template arguments.

### Slice 7 — Template-argument deduction
Infer template parameters from function-call argument types. Needed
before `f(x)` (where `f` is `template <T> f(T)`) can be called
without explicit `<int>`. Implementation is a separate algorithm
(C++ standard's deduction rules) that produces a `mapping` for
`substitute`.

### Slices 8+ (deferred)
- Partial specialization — `template <T> struct X<T*>`. Requires
  specialization matching, which is more complex than primary-template
  selection.
- Variadic templates and parameter packs.
- Template-template parameters.
- Concepts and `requires` constraints.
- Two-phase lookup as defined by the standard (currently we do
  single-phase with dependent-name retry).

These each deserve their own multi-week slice. Approach them when a
target real-world input demands them.

## How this differs from real compilers

We're an academic project; the user has accepted Clang-level
completeness is out of scope. Practical implications:
- We don't aim for ABI-compatibility with anything.
- We don't aim for fast compile times.
- We don't aim for full C++ standard conformance.
- We *do* aim for "able to parse and reason about std::vector and
  similar templated code."

## See also

- [`slice1-syntax.md`](slice1-syntax.md) — detailed plan for Slice 1.
- [`demand-driven-ambiguous.md`](demand-driven-ambiguous.md) — design
  document for the Slice 5 extension to the Ambiguous mechanism.
  Written up-front so the slices 1-4 design stays consistent with
  what slice 5 will require.
