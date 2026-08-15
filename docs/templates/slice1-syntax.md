# Slice 1 — Template syntax (parser-only)

Recognise template declarations and template-ids syntactically.
Resolve the `<` ambiguity through eager `Ambiguous` (existing
mechanism). Named casts (`static_cast<T>(x)` family) fall out of the
template-id machinery. **No semantics**: dependent-name marking,
substitution, instantiation, and SFINAE are all out of scope.

## Why slice 1 alone

- The parser must not choke on real-world template-heavy headers.
  Step 7+ left ~99.5% of the graphlib stress file covered (now
  `tests/unit/tree_interp/stress_graphlib.in`, moved by #296), but
  the moment we point cpplet at anything using `vector` or
  `std::unique_ptr`, the loose-token rate skyrockets.
- The `<` ambiguity is the only deeply context-sensitive piece of
  template parsing; ambiguity-as-data dissolves it cleanly.
- Subsequent slices (semantics, instantiation, SFINAE) need a
  syntactic foundation in place. Slice 1 is the foundation.

## Target inputs

```cpp
// (1) Class template + function template — declarations and
//     definitions, both forms (typename and class).
template <typename T>
class Box {
public:
    Box(T v);
    T get() const;
private:
    T value_;
};

template <class T>
T identity(T x) {
    return x;
}
```

```cpp
// (2) Multi-parameter template, default arg, non-type param.
template <typename K, typename V>
class Pair {
public:
    K first;
    V second;
};

template <typename T, int N = 0>
class FixedArray {
public:
    int size() const;
};
```

```cpp
// (3) Template-id in type position — straightforward (type-shaped
//     content inside <…>).
int build() {
    Box<int> b(7);
    Pair<int, int> p;
    return b.get();
}
```

```cpp
// (4) Template-id in expression position with type args (still
//     unambiguous because contents are types).
int compute(int x) {
    Box<int> b(x);
    return b.get();
}
```

```cpp
// (5) `<` ambiguity: `f<a>(b)` — Ambiguous { template-call,
//     comparison-chain }. Resolved by lookup of `f`.
template <typename T>
int g(T x) {
    return 0;
}

int call_g(int z) {
    return g<int>(z);    // template call — type arg makes this
                          // unambiguous.
}

int compare(int a, int b) {
    return a < b;        // simple comparison.
}
```

```cpp
// (6) Nested template-id — exercises >> handling.
int nested() {
    Box<Box<int>> bb(Box<int>(1));
    return 0;
}
```

```cpp
// (7) Named casts.
int cast_examples(int x) {
    int y = static_cast<int>(x);
    int z = reinterpret_cast<int>(x);
    return y + z;
}
```

## In scope

### Template declarations
- `template <typename T> <decl>` for any `<decl>` already supported
  (class/struct, function, function declaration).
- `template <class T> <decl>` — `class` here is an alias for
  `typename` in the parameter context.
- Multiple parameters: `template <typename A, typename B, int N>`.
- Default arguments: `template <typename T = int>` (any Expr/Type as
  default).
- Non-type parameters: `template <int N>`, `template <bool B>`.

### Template-ids
- `Name <args>` in type or expression position.
- Qualified: `std::vector<int>`, `outer::inner<T, U>`.
- Nested: `vector<vector<int>>` via `>>` split.
- Arguments can be: Types (BuiltinType, NameRef-as-type, etc.) or
  expressions (`Box<int + 1>` is theoretically valid but we treat
  the `int + 1` as a single non-type arg — punted to "any Expr").

### Named casts
- `static_cast<T>(x)`, `dynamic_cast<T>(x)`, `const_cast<T>(x)`,
  `reinterpret_cast<T>(x)` — uniform shape
  `[cast-keyword, <, Type, >, ParenExpr-of-Expr]`.

### Ambiguity-as-data for `<`
- `f<a>(b)` — `Ambiguous { CallExpr(TemplateId(f, a), ArgList(b)),
  BinaryOp(>, BinaryOp(<, f, a), ParenExpr(b)) }`.
- Resolver: look up `f`. If it's a template
  (`Declaration::is_template == true`), pick the template
  interpretation; otherwise pick the binary-op chain.

## Out of scope

- **Specialization** `template <> struct X<int> { … };`.
- **Partial specialization** `template <typename T> struct X<T*> { … };`.
- **Member templates** inside a class body.
- **Variadic templates** `template <typename... Ts>`.
- **Template-template parameters** `template <template <typename> class T>`.
- **`requires` clauses** and concepts.
- **`typename` disambiguator** inside dependent contexts.
- **`template` disambiguator** `obj.template foo<T>()`.
- **Substitution / instantiation** — those are slice 3+.
- **Two-phase lookup** — slice 2.
- **SFINAE** — slice 6.

## New AST kinds

- `TemplateDecl` — wraps a declaration. Children:
  `(TemplateParamList, <decl>)` where `<decl>` is the wrapped
  ClassDecl / FuncDecl / FuncDef.
- `TemplateParamList` — comma-separated parameters. Children are
  `TemplateTypeParam` / `TemplateNonTypeParam` nodes.
- `TemplateTypeParam` — represents `typename T` or `class T`.
  `keyword_id` records which keyword. Children:
  `(NameRef [, default-Type-or-Expr])`.
- `TemplateNonTypeParam` — `int N`, `bool B`. Children:
  `(Type, NameRef [, default-Expr])`.
- `TemplateId` — `Name<args>`. Children:
  `(NameRef|QualifiedName, TemplateArgList)`.
- `TemplateArgList` — comma-separated args. Each arg is a Type, an
  Expr, or another TemplateId.
- `NamedCast` — `cast-keyword <Type> (Expr)`. `keyword_id` records
  which kind (StaticCast / DynamicCast / ConstCast / ReinterpretCast).
  Children: `(Type, Expr)`.

## New rules

In priority order (high → low; specific positions decided when
writing `spike_rules.cpp`).

### Leaf / structural
None — `<`, `>`, `>>` are already tokens.

### Template parameters (fire inside a `<...>` after `template`)
- `rule_template_type_param` — `[Keyword(typename|class), NameRef [, =, Type]]`.
- `rule_template_non_type_param` — `[Type, NameRef [, =, Expr]]`.
  Distinguishes by first child kind: if it's a type-shaped node
  (BuiltinType, etc.), this fires.

### Template declarations
- `rule_template_decl` — `[Keyword(template), <, params, >, decl]`
  at `is_decl_scope_kind` parent. `decl` is any already-formed
  ClassDecl / FuncDecl / FuncDef.

### Template-ids (in type/expression position)
- `rule_template_id_typed` — `[NameRef|QualifiedName, <, type-args, >]`
  where every arg inside is type-shaped (BuiltinType, NameRef in
  type position, qualified, pointer, ref, qualified-type, nested
  TemplateId). No Ambiguous needed.
- `rule_template_id_ambig` — `[NameRef|QualifiedName, <, expr-args, >]`
  where args are value-shaped or single ambiguous NameRef. Emits
  `Ambiguous { TemplateId, binary-op-chain }`.
- `>>` handling: see Risks section.

### Named casts
- `rule_static_cast` — `[Keyword(static_cast), <, Type, >, ParenExpr]`
  → `NamedCast`.
- `rule_dynamic_cast`, `rule_const_cast`, `rule_reinterpret_cast` —
  same shape, different keyword. Single combined rule with the
  keyword dispatched internally is cleaner.

### Resolution (extends existing eager resolver)
- Pattern matcher for `Ambiguous { CallExpr(TemplateId, …),
  BinaryOp(>, …) }`. Look up the leftmost NameRef of the TemplateId
  candidate. If `Declaration::is_template` is true → pick template;
  else pick binary-op chain.

## Rule ordering considerations

- **`rule_template_decl` runs at top-level priority** alongside
  `func-def` / `class-decl` / `namespace-decl`. The wrapped `decl`
  must form first (template-decl consumes a fully-formed decl as
  its last child).
- **Template-id rules run early**, before binary-op. Otherwise
  `vector<int>` parses as `(vector < int) > …` via binary-op
  precedence and is unrecoverable.
  - Template-id-typed is unambiguous — runs first.
  - Template-id-ambig produces Ambiguous and must run before
    binary-op too.
- **Named casts run alongside cast-builtin** — the `<>` between
  cast-keyword and `(args)` makes them unambiguous.
- **`>>` split is a special concern.** See Risks R1.

## Risks

**R1. `>>` token split inside nested template-ids.** The lexer emits
`>>` as a single `RightShift` punctuator. For `vector<vector<int>>`
we need to treat that `>>` as two `>` closers — one per template-id.

Approaches considered:
- *Lexer-level pre-pass* unconditionally splitting `>>` to `>` `>`:
  breaks bit-shift expressions `a >> b`.
- *Trailing-replacement RuleResult*: extend `RuleResult` with an
  optional second node to leave after the consumed range. Then
  `rule_template_id_typed` can match `[…, >>]`, emit `TemplateId` as
  primary, and a synthesised `TokenPunct(>)` as trailing — to be
  consumed by the outer template-id rule on the next pass.
- *Pattern-match `>>` directly*: have a separate
  `rule_template_id_double_close` for nested cases. Doubles
  surface area but avoids the RuleResult change.

**Decision: extend `RuleResult` with a trailing slot.** It's a
small, well-contained change to the driver and rule API, and the
same mechanism may be useful elsewhere (we have no concrete second
use yet, but the cost is tiny).

**R2. `f<a>(b)` ambiguity priority.** Both the template-id-ambig
rule and the binary-op rule could fire on parts of this shape.
Specifically, binary-op would happily eat `f < a` as a BinaryOp
before template-id-ambig sees the full `[f, <, a, >, (b)]`
sequence. Mitigation: template-id-ambig runs at a higher priority
than binary-op. When it matches, it consumes `[f, <, a, >]`
(four children) — leaving `(b)` for func-call to combine with the
new Ambiguous's CallExpr alternative.

But — wait. template-id-ambig produces an Ambiguous with both
alternatives baked in (one is `CallExpr(TemplateId, ArgList(b))`,
the other is `BinaryOp(>, BinaryOp(<, f, a), ParenExpr(b))`). So
the rule needs to consume `[f, <, a, >, (b)]` (five children) and
produce the Ambiguous already wrapping both interpretations. Then
func-call doesn't fire on the result — it's already a CallExpr
inside Ambiguous.

**R3. Deep template-args ambiguity.** Inside `<…>`, args can be
themselves ambiguous. `f<g<a>>(b)` — the inner `g<a>` is template-
id-ambig. We rely on bottom-up: inner reduces first, then outer
sees `g<a>` as a TemplateId (or Ambiguous). The outer template-id
rule has to accept arg-positions that are themselves Ambiguous or
TemplateId. Concrete: arg list accepts any `is_expr_kind` or
`is_type_kind` value, including TemplateId and Ambiguous.

**R4. Templates inside class bodies.** `class Vec { template <T>
void push(T x); };` — member templates. **Deferred** to a follow-up
slice (the parser-decl path inside ClassBody is different from the
top-level path, and we have enough on our plate). Slice 1's
template-decl rule fires only at `is_decl_scope_kind` (Root /
NamespaceBody).

**R5. `typename`-vs-`class` in template params.** Both are accepted
as the same kind (`TemplateTypeParam`). `keyword_id` records which
one for round-trip output but semantics treats them identically.

**R6. Default-argument expressions inside template params.** For
type params: `template <typename T = int>` — default is any
Type-shape. For non-type params: `template <int N = 0>` — default
is any Expr. Both are accepted via `is_type_kind` /
`is_expr_kind`.

**R7. Eager Ambiguous vs demand-driven.** The wider plan
([`demand-driven-ambiguous.md`](demand-driven-ambiguous.md))
documents the future extension. Slice 1 uses today's eager model
exclusively — Ambiguous nodes from template-id-ambig are mutated
in place by the existing resolver path, after we teach it to
recognise the new pattern.

## Resolver changes

The existing resolver handles only `Ambiguous { CastExpr(NameRef,
…), BinaryOp(*|&, ParenExpr(NameRef), …) }`. Slice 1 adds a second
pattern:

```
Ambiguous {
  CallExpr(TemplateId(<name>, …), ArgList(…)),     // alt 0
  BinaryOp(>, BinaryOp(<, <name>, …), …)           // alt 1
}
```

The resolver extracts `<name>` from the TemplateId, looks it up via
the existing `lookup()` API, and picks alt 0 if `is_template` is
true, alt 1 otherwise. If unresolved (or `<name>` doesn't have a
declaration), Ambiguous stays — same lenient policy.

`Declaration::is_template` is set by the scope builder when
processing a `TemplateDecl` — it walks into the wrapped declaration
and marks the corresponding `Declaration` with `is_template = true`.

## Scope-builder changes

- `TemplateDecl` is a *declaration container*. Walk into its
  wrapped `decl` to register the inner Declaration, then set
  `is_template = true` on it. **Do not** build a separate scope for
  the wrapped decl just because of the template wrapper.
- `TemplateParams` scope creation: deferred to slice 2 (it's only
  useful for marking dependent names, which slice 2 introduces).
  Slice 1 ignores the params during scope build.

## Test coverage

Under `tests/unit/parser/`:

- `template_class_decl.in` — target (1) class form.
- `template_func_decl.in` — target (1) function form.
- `template_multi_param.in` — target (2).
- `template_id_type.in` — target (3).
- `template_id_call.in` — `f<int>(arg)` — unambiguous because of
  type arg.
- `template_id_ambig.in` — `f<a>(b)` parsed to Ambiguous. Resolved
  forms tested via `tests/unit/resolved_ast/`.
- `template_id_nested.in` — `Box<Box<int>>` exercises `>>` split.
- `named_casts.in` — target (7).
- `target_slice1.in` — small program combining the above.

Under `tests/unit/resolved_ast/`:

- `template_resolve_template.in` — `f<a>(b)` where `f` is declared
  as a template → resolves to template-call alternative.
- `template_resolve_compare.in` — `f<a>(b)` where `f` is a variable
  → resolves to the binary-op chain.
- `template_resolve_unknown.in` — `f<a>(b)` where `f` is undeclared
  → stays Ambiguous.

## Exit criteria

- [x] All new goldens written and passing.
- [x] No regressions in the 286 existing tests (286 → 298, +12 new).
- [x] `target_slice1.in` parses with zero loose `TokenPunct` /
      `TokenKw` nodes.
- [x] Stress-test parses with ≤ 25 loose tokens — unchanged at 25.
- [x] This file updated with a Slice-1-results section.
- [x] Decision recorded: **proceed to slice 2**.

---

## Slice 1 results

12 new tests, 298/298 passing, 0 regressions. Binary 462 KB (+30 KB
from 442). Parse time on the 1112-line stress test ~0.75s.

### What worked first try

- **Named casts** — single rule, accepts `ParenGroup{single Expr}`
  or `ParenExpr` for the arg; keyword_id carries the cast kind.
- **`>>` split via `RuleResult::trailing`**. Extended the driver to
  insert a trailing node after the consumed range — 4 lines.
  `vector<vector<int>>` parses on the first try, `a >> b`
  unaffected.
- **Template-id-typed trailing-context heuristic**. NameRef-arg
  declarations like `vector<MyType> v` fire as TemplateId based on
  the trailing NameRef. Trailing `*` / `&` / `::` / `;` / `=` /
  `,` / `)` all count. Trailing `(...)` is the only deferring case
  (covered by `template-id-ambig`).
- **Template-id-ambig** for `f<a>(b)` — produces `Ambiguous {
  CallExpr(TemplateId, ArgList), BinaryOp(>, BinaryOp(<, …), …) }`.
  When alt 1 isn't constructable (empty parens, multi-arg parens),
  emits the CallExpr directly without Ambiguous.
- **Resolver dispatch** — refactored `resolve_one` to try each
  Ambiguous shape pattern in turn. Cast-vs-binop kept its existing
  logic, template-id pattern added. Lookup determines whether the
  name is a template (`Declaration::is_template`); picks alt 0
  (template-call) or alt 1 (binary-op chain) accordingly.
- **Scope-builder `is_template` marker**. The wrapped declaration
  is visited normally; afterwards we look up the just-added
  Declaration by name and flip `is_template`. Two-step but clean.

### What needed mid-slice fixing

**`binary-op` ate template-param-list contents.** First version
folded `[template, <, params, >, decl]` in one rule. For
`template <class T> T identity(T x)`, the `T > T` between param-
list close and the return type got swallowed by `binary-op` into
`BinaryOp(>, T, T)` before `template-decl` ran.

Fix: split into two rules. `template-param-list` runs in the
high-priority cluster (alongside template-id rules, before
binary-op) and consumes `[template, <, params, >]` →
TemplateParamList. The follow-up `template-decl` then matches
`[TemplateParamList, decl]` at the top-level decl cluster, after
the inner decl has formed. Clean separation, no priority
gymnastics.

### What slice 2+ picks up

- **Member templates** inside class bodies (`class C { template<T>
  void f(); };`). Today the rule is parent-guarded to decl scope.
- **Specializations** and **partial specializations**.
- **Variadic templates**, **template-template parameters**,
  **concepts**.
- **Dependent-name marking** — slice 2.
- **Substitution and instantiation** — slices 3-4.
- **Demand-driven Ambiguous + SFINAE** — slices 5-6.

### Verdict — proceed to slice 2

The C++ template-parsing architecture fits our rule-rewriting +
ambiguity-as-data model cleanly. The `<` ambiguity, `>>` split,
typed-vs-ambiguous discrimination, and resolver dispatch all
landed without needing the demand-driven Ambiguous infrastructure
documented in `demand-driven-ambiguous.md` — that remains a
future-slice concern. The architecture continues to scale.

## Suggested order of attack

1. **Lay AST kinds** (TemplateDecl, TemplateParamList,
   TemplateTypeParam, TemplateNonTypeParam, TemplateId,
   TemplateArgList, NamedCast). All in `ast.h` / `ast.cpp` with
   `node_kind_name` entries.
2. **`is_expr_kind` / `is_type_kind` updates** — TemplateId is both
   type-kind and expr-kind.
3. **Named-cast rules** first — they're the simplest unambiguous
   case and validate `<...>` matching mechanics.
4. **Template-id-typed rule** — handles `vector<int>` etc.
5. **`>>` split via RuleResult.trailing extension**.
6. **Template-id-ambig rule** — handles `f<a>(b)` Ambiguous.
7. **Template-param + template-decl rules** — for declarations.
8. **Scope-builder updates** — set `is_template` on inner decls.
9. **Resolver updates** — recognise the new Ambiguous pattern.
10. **Tests + integration**.

Each step is small and testable independently. Land them as
separate commits if the history matters.
