# Lambda captures — status & remaining gaps

cpplet supports every C++ capture shape from `[]` through C++20
pack-init-capture and the captureless-lambda → function-pointer
conversion. The shapes that don't yet work are listed at the bottom
— each blocks on a deeper gap elsewhere in the compiler (member
templates, parse-ambiguity, abbreviated-templates + variadic), so
chasing them in isolation isn't productive.

**Legend**:
- ✅ implemented per the standard
- 🟡 partial / works in common cases
- ❌ not implemented; blocked by listed dependency

---

## Implemented shapes

| Status | Shape | Test |
|--------|-------|------|
| ✅ | `[]` no capture | many |
| ✅ | `[x]` by-value | [lambda_captures_matrix.in](../tests/unit/tree_interp/lambda_captures_matrix.in) |
| ✅ | `[&x]` by-reference | same |
| ✅ | `[=]` default by-value | same |
| ✅ | `[&]` default by-reference (free fn) | same |
| ✅ | `[=, &b]` mixed default + explicit | [lambda_captures_full.in](../tests/unit/tree_interp/lambda_captures_full.in) |
| ✅ | `[&, x]` mixed default + explicit | same |
| ✅ | `[v = expr]` init-capture by-value | [lambda_captures_matrix.in](../tests/unit/tree_interp/lambda_captures_matrix.in) |
| ✅ | `[&v = expr]` init-capture by-reference | same |
| ✅ | `[v = std::move(int)]` move on non-class | [lambda_init_capture_with_move.in](../tests/unit/tree_interp/lambda_init_capture_with_move.in) |
| ✅ | `[v = std::move(obj)]` move on class type | [lambda_init_capture_class_move.in](../tests/unit/tree_interp/lambda_init_capture_class_move.in) |
| ✅ | `[this]` (pointer to outer) | [lambda_this_capture.in](../tests/unit/tree_interp/lambda_this_capture.in) |
| ✅ | `[*this]` (by-value copy of outer object, C++17) | [lambda_captures_full.in](../tests/unit/tree_interp/lambda_captures_full.in) |
| ✅ | Nested lambdas, mixed captures across closure boundary | same |
| ✅ | `[xs...]` C++20 pack-capture | [lambda_pack_capture.in](../tests/unit/tree_interp/lambda_pack_capture.in) |
| ✅ | `[args = vs...]` C++20 pack init-capture | [lambda_pack_init_capture.in](../tests/unit/tree_interp/lambda_pack_init_capture.in) |
| ✅ | Lambda → function-pointer (captureless) | [lambda_to_function_pointer.in](../tests/unit/tree_interp/lambda_to_function_pointer.in) |
| ✅ | `[]() noexcept { … }` | basic |
| ✅ | `[]() -> R { … }` explicit return type | basic |
| ✅ | `[](int x, int y = 10) { … }` default-arg | basic |
| ✅ | `[]() mutable { … }` mutable | [lambda_captures_matrix.in](../tests/unit/tree_interp/lambda_captures_matrix.in) |
| ✅ | `[]<class T>(T x) { … }` C++20 explicit template params | [lambdas_explicit_template_params.in](../tests/unit/instantiations/lambdas_explicit_template_params.in) |
| ✅ | Captureless `[](auto x){…}` generic lambdas | [generic_lambda_dispatch.in](../tests/unit/tree_interp/generic_lambda_dispatch.in) |

---

## Remaining gaps (blocked by deeper issues)

Each row notes what fails and **what would have to be fixed first**.
None of these are isolated lambda bugs — they tap broader holes in
the language implementation.

### 1. `[&]` in a method body that uses class members

```cpp
struct C {
    int v;
    int f() const { auto g = [&]{ return v; }; return g(); }
};
```

`v` doesn't resolve from inside the default-ref-capturing lambda.
The `expand_default_captures` pass currently collects only outer
**locals**, not enclosing-class members. To handle this correctly,
the pass would need to:
- Detect that the enclosing context is a method
- For each body-NameRef that matches a member of the enclosing class
  AND no outer local shadows it, synthesize an implicit `[this]`
  capture and route through the existing `[this]` body-rewrite path.

Workaround: write `[this]` (or `[&, this]`) explicitly. Test that
exercises the workaround: [lambda_this_capture.in](../tests/unit/tree_interp/lambda_this_capture.in).

### 2. Capturing-and-generic lambda: `[v](auto x){ … v … }`

```cpp
int multiplier = 3;
auto f = [multiplier](auto x) { return x * multiplier; };
```

The closure's `operator()` is templated on `auto x` → `T`. When the
picker instantiates `operator()<int>`, the instance's body loses
`multiplier`'s `resolved_decl` (substitute drops Variable pins) and
the instance Function lacks an `owning_class` link (so the
callable-object dispatch can't prepend `this`).

**Blocker**: cpplet's member-templates-with-class-state path doesn't
work at all — even outside lambdas:
```cpp
struct C { int v; template<class T> int mul(T x) const { return v*x; } };
```
This fails with "method not found". Fixing it requires:
- The instantiator to thread the enclosing class onto the materialised
  member-template instance (so `collect_one_function` sees an `owning`
  class and synthesizes `this`)
- substitute to keep the class-field pins on Variable references in
  the body (or have the post-substitute resolver re-bind them through
  the implicit `this->` path)

Not lambda-specific — once the underlying member-template work lands,
this should fall out for free.

### 3. `[&xs...]` pack-capture by reference

```cpp
template<class... Ts>
constexpr int sum(Ts&... vs) {
    auto f = [&vs...]() { return (vs + ...); };
    ...
}
```

The lambda-expr parser walks `BracketGroup` entries and dispatches
on the first node's kind (`NameRef`, `PackExpansion`, `BinaryOp(=)`,
…). The `[&vs...]` form folds as `UnaryOp(&, PackExpansion(NameRef))`
— a shape no branch matches, so the lambda silently fails to parse.

Fix scope: add a parser branch for `UnaryOp(&, PackExpansion(NameRef))`
that records both the by-ref marker (`is_pack = true`) and the
pack-source marker (`punct_id = Ellipsis`). The IR-side machinery
(field synthesis + per-instance closure) already supports ref-typed
pack fields once the parser produces the right shape. (The function
signature `Ts&... vs` in this same example also exposes a parser
gap in template-pack reference-typed params — see
[parser-gaps.md](parser-gaps.md).)

### 4. `[args = std::forward<Ts>(vs)...]`

```cpp
template<class... Ts>
auto f = [args = std::forward<Ts>(vs)...](){ … };
```

The init expression `std::forward<Ts>(vs)...` parses with an
`Ambiguous` wrapper around the `CallExpr` because the `<Ts>` inside
an init-capture position confuses the template-id-vs-comparison
disambiguator. The init-capture pack machinery never sees a clean
`PackExpansion(CallExpr)`.

**Blocker**: parse-time `<…>` ambiguity around an init expression
that itself contains a template-id. The same shape arises outside
lambdas — it's a general parse-ambiguity gap.

Workaround: write `[args = vs...]` instead; the standard's
forwarding-cast semantics only matter when `Ts` includes a reference
type, and we don't model rvalue-ness at lambda capture in the
interpreter (everything copies). Covered by
[lambda_pack_init_capture.in](../tests/unit/tree_interp/lambda_pack_init_capture.in).

### 5. Variadic generic lambdas — `[](auto... xs)`

```cpp
auto f = [](auto... xs) { return (xs + ...); };
f(1, 2, 3, 4);
```

Errors with "call target unresolved".

**Blocker**: the abbreviated-templates pass turns `[](auto x){…}`
into `template<class __auto_0> operator()(__auto_0 x){…}`. The
variadic shape `[](auto... xs){…}` would need to land as
`template<class... __auto_0> operator()(__auto_0... xs){…}` — i.e.
a variadic abbreviated template. The pass doesn't yet recognise
`auto...` as a pack-shaped param. Fix is local to
`abbreviated_templates.cpp` (synthesize a pack `TemplateTypeParam`
when the param-type is `auto` followed by `...`).

### 6. Pack capture + `mutable` + statement-level fold-expression

```cpp
template<class... Ts> int mut_pack(Ts... vs) {
    auto f = [vs...]() mutable {
        int s = 0;
        ((s += vs), ...);   // ← statement-level fold
        return s;
    };
    ...
}
```

The `((s += vs), ...)` fold-expression in statement position trips
"unsupported statement kind".

**Blocker**: the IR's `lower_stmt` path doesn't recognise an
expression-statement whose expression is a fold over a discarded
result (the comma-separated form). The expression-evaluator handles
fold-expressions inside other Exprs; only the statement-level entry
point is missing. Fix is a small `lower_expr_stmt` extension to
walk into a `FoldExpr` whose operator is `,` and emit a sequence
of `ExprStmt` nodes (one per pack element).

Pack-capture and mutable are both fine in isolation — the failure is
specifically the discarded fold-expression at statement scope.

---

## Pipeline pieces (for future reference)

Capture machinery is spread across these files:

- [`src/parser/rules/lambda_expr.cpp`](../src/parser/rules/lambda_expr.cpp)
  — recognises capture-list shapes, sets `cap.punct_id = Ellipsis` for
  pack captures and `cap.text` for pack-init field names.
- [`src/semantics/lower_lambdas.cpp`](../src/semantics/lower_lambdas.cpp)
  — synthesizes the closure class, copies the lambda body into the
  synth `operator()`. Walks children-first so nested lambdas get
  tagged before the outer's body is deep-copied.
- [`src/semantics/bind_capture_types.cpp`](../src/semantics/bind_capture_types.cpp)
  — fills `auto` capture-field types from the outer source; expands
  `[=]` / `[&]` default markers into explicit captures; rewrites the
  body of a `[this]` / `[*this]`-capturing lambda to route outer-
  class member references through the synth `__this` field, and —
  for a STATIC member, which needs no object and therefore never
  gets a `__this` field to ride on — qualifies the reference as
  `Cls::member` instead (#857; the two rewrites split the name space
  between them, the static one running first and leaving a
  QualifiedName the `__this` one skips);
  `sync_closure_init_resolutions` mirrors `resolved_decl` pins from
  the LambdaExpr's CaptureList init onto the closure-field's deep-
  copied init slot (needed for class-typed `std::move` inits).
- [`src/semantics/instantiate_closures.cpp`](../src/semantics/instantiate_closures.cpp)
  `synthesize_pack_capture_closures` — post-substitute synthesis of a
  per-instance closure class for pack captures and pack-init captures.
  Builds the class scope + field/operator() Declarations so name
  lookup works during IR lowering.
- [`src/ir/lower.cpp`](../src/ir/lower.cpp) — `LambdaExpr` Construct,
  pack-Capture argument expansion, captureless lambda → function-
  pointer FuncAddr conversion in both `lower_var_decl` (assign-to-
  fnptr-var) and `lower_call_args` (pass closure as fnptr arg);
  `class_subscript_operator` for `obj[i]` member dispatch.
- [`src/backends/cps_interp/cps_interp.cpp`](../src/backends/cps_interp/cps_interp.cpp)
  — indirect-call path prepends a null `this` Value when the
  underlying Function is a method (for captureless-lambda-as-fnptr);
  `FieldAccess` auto-deref for reference-typed fields (`[&x]`
  capture).
