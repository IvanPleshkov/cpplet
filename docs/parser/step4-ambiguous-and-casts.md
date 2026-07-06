# Step 4 — cast expressions and the Ambiguous node

Following [`step3-pointers-structs.md`](step3-pointers-structs.md).
Step 3 closed with a deliberate omission: the `Ambiguous` node we've
been planning since [`base.md`](base.md) hasn't been built yet. Step 4
introduces it, alongside cast expressions — the natural place where
ambiguity bubbles up in C-like code.

## Why now

Until step 3 every ambiguity in our scope was resolvable by parent
context or by simple priority. Step 4 brings in the first construct
where two *syntactically* valid parses survive after all our local
checks: `(T) * x` — could be a cast of a dereference, or a paren-
grouped multiplication. Without knowing whether `T` is a type, we
can't pick — and per our chosen model we don't try to: we record
both and defer the decision.

This is the McPeak `5.1` pattern (parse both, type-check chooses), now
expressed in our rule-rewriting framework.

## Target inputs

```c
// (1) Unambiguous cast — builtin type
int f() {
    int y = (int)x;
    return y;
}
```

```c
// (2) Parenthesised expression — `(expr)` as an Expr
int g() {
    return (a + b) * c;
}
```

```c
// (3) Ambiguous: cast or grouped-multiplication
int h() {
    return (a) * b;
}
```

For (3) we expect the AST to contain an `Ambiguous` node listing both
interpretations. Real-world resolution (deciding which alternative is
intended based on whether `a` is a type) is **deferred to step 5**,
where we'll add name lookup.

## In scope

- `ParenExpr` — single-Expr `ParenGroup` reduces to `ParenExpr`.
  Treated as an Expr by downstream rules.
- `CastExpr` with a built-in type: `(int)x` → `CastExpr(BuiltinType, x)`.
  Unambiguous because `int` can't also be a value.
- `Ambiguous` node carrying ≥ 2 child alternatives, used wherever a
  shape has more than one syntactically valid reading.
- One concrete ambiguity rule: `[ParenGroup{single NameRef}, * | &,
  Expr]` → `Ambiguous { CastExpr-of-UnaryOp, BinaryOp-of-ParenExpr }`.
- Node deep-copy helper so each Ambiguous alternative owns its
  subtree.

## Out of scope (step 5+)

- Resolution / name lookup. The `Ambiguous` node accumulates; it isn't
  collapsed by step 4 logic.
- Casts with user types as the destination (`(MyType)x`) — they have
  the same ambiguity shape and will benefit from the same machinery
  once name lookup exists.
- C-style function-pointer casts, multi-level pointer casts.
- "Most vexing parse" `T(x);` form — different shape, separate
  treatment.

## New AST kinds

- `ParenExpr` — single child (the inner Expr). Treated as Expr by
  `is_expr_kind`.
- `CastExpr` — two children: target type, expression.
- (`Ambiguous` already exists in `NodeKind`; we just start using it.)

## New rules

In priority order, inserted at appropriate places:

- `rule_paren_expr` — `ParenGroup` with **exactly one Expr child** and
  nothing else (no ArgList, no Type) → `ParenExpr` wrapping that child.
  Fires inside any expression context.
- `rule_cast_builtin` — `[ParenGroup{single BuiltinType}, Expr]` →
  `CastExpr(BuiltinType, Expr)`. The Expr is the next sibling, not
  inside the parens.
- `rule_cast_unary_ambig` — `[ParenGroup{single NameRef}, op, Expr]`
  where `op ∈ {*, &}` → `Ambiguous` with two alternatives:
  1. `CastExpr(NameRef, UnaryOp(op, Expr))` — cast interpretation
  2. `BinaryOp(op, ParenExpr(NameRef), Expr)` — binary interpretation
  Both subtrees use deep-copied children so each alternative owns its
  data.

## Rule ordering considerations

- `paren-expr` must fire **before** `func-call` would treat the
  ParenGroup as args (no `func-call` issue because `func-call` needs
  `Expr ParenGroup`, not `ParenGroup` standalone).
- `cast-builtin` must fire **before** `unary-prefix` so the `* x` in
  `(int) * x` is consumed by cast (not pre-emptively reduced to
  unary).
- `cast-unary-ambig` must fire **before** `paren-expr` and
  `unary-prefix` so neither alternative is committed unilaterally.

## Risks

**R1. Deep-copy correctness.** Each Ambiguous alternative owns its
subtree. We need a `deep_copy(Node*)` helper that recurses through
children. Mutable payload fields copy by value; children move
recursively to fresh `unique_ptr`s. Test: print the same Ambiguous
twice; both sides should render identical structure independently.

**R2. Ambiguity cascade.** If `(a) * b` produces Ambiguous, what
happens when this Ambiguous is itself a child of another rule? Two
options:
- (a) The outer rule operates on the Ambiguous as if it were the
  union of its possibilities.
- (b) We don't push Ambiguous through further rewrites; the outer
  rule sees Ambiguous as opaque (no Expr match).
We'll go with (b) initially — simpler, and downstream resolution will
collapse Ambiguous before more rules run on it. If a real cascade
appears in our target inputs we'll revisit.

**R3. Driver halting.** A rule that produces an Ambiguous keeps the
fixpoint progressing because each Ambiguous *creation* removes lower-
level tokens. Termination still holds.

## Test coverage

- `cast_builtin.in` — `int y = (int)x;`
- `paren_expr.in` — `int r = (a + b) * c;`
- `cast_unary_ambig.in` — `int z = (a) * b;` shows `Ambiguous { ... }`
  in the output.
- `target_step4.in` — small program exercising all three.

## Exit criteria

- [x] All new goldens written and passing.
- [x] The ambiguity test shows an Ambiguous node with two
      alternatives in the dump.
- [x] Existing tests still pass.
- [x] This file updated with a Step-4-results section.
- [x] Decision recorded: **extend to step 5**.

---

## Step 4 results

### What worked first try

- `deep_copy(const Node&)` as a free helper next to `wrap_token_as_node`.
  Each Ambiguous alternative ends up owning a complete, independent
  subtree — printable, mutable, and verifiable in the dump.
- `rule_cast_unary_ambig` constructing both subtrees inline before
  emitting the Ambiguous wrapper. The shape stayed compact (≈25 lines)
  and the priority ordering "ambig before paren-expr before
  unary-prefix" did exactly what was needed: `(a) * b` records both
  interpretations, while `(a + b) * c` (no ambiguity — the inner is a
  BinaryOp, not a bare NameRef) goes straight through `paren-expr` and
  `binary-op` to a clean `BinaryOp(*, ParenExpr(...), c)`.
- `rule_cast_builtin` was almost trivial once `ParenGroup{BuiltinType}`
  existed as a distinguishable shape.

### Revisions versus the plan

**R2 reversed — Ambiguous is treated as an Expr.** The plan picked
option (b) (downstream rules don't see Ambiguous as an Expr) on the
grounds that name lookup will collapse it before further rewrites
matter. But our very first test, `int h() { return (a) * b; }`, *needs*
the cascade: `return-stmt` won't form unless `Ambiguous` is acceptable
in the Expr slot. Rather than write half-broken statement rules now and
fix them in step 5, we added `Ambiguous` to `is_expr_kind`. Net effect:
the Ambiguous rides up through `ReturnStmt` / `VarDecl` / `BinaryOp`
naturally, and resolution in step 5 will distribute through the
alternatives.

**ParenExpr is mandatory for `if`/`while` headers now.** Previously
`if-stmt` and `while-stmt` reached into `ParenGroup{single Expr}`
directly. With `paren-expr` lifting that shape to `ParenExpr` *before*
the statement rules run, the cleanest fix was to update the patterns:
`[if, ParenExpr, Stmt]`, `[while, ParenExpr, Stmt]`. `rule_func_call`
got the same treatment — the single-arg form is now `ParenExpr` rather
than `ParenGroup{single Expr}`. No regressions across 244 prior tests
after this canonicalisation.

### What didn't break (and why that's interesting)

The plan worried about `paren-expr` firing inside `func-call` /
`if-stmt` contexts before the header rules could match. In practice
the priority-first driver makes this a non-issue: `paren-expr` *does*
fire first, but `if-stmt` / `while-stmt` / `func-call` simply accept
the lifted `ParenExpr`. No ordering gymnastics needed — the AST kind
itself encodes "this is a single grouped Expr", which is all the
header rules ever wanted from the ParenGroup.

### What stays opaque

Ambiguous is an Expr for the purposes of *propagation*, but no rule
inspects its alternatives or rewrites either one. Each subtree under
Ambiguous is frozen until step 5 decides which to keep.

### Verdict — extend to step 5

The Ambiguous mechanism is wired end-to-end: deep copy works, dumps
render cleanly, the cascade cost is negligible, and existing tests
all still pass (248/248). Step 5 is now well-motivated: introduce a
minimal symbol table / name lookup pass that collapses Ambiguous by
checking whether the inner NameRef is a declared type, and extend the
same machinery to cover `(MyType)x` casts and (eventually) the
"most vexing parse".
