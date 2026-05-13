# Step 5 — namespaces and qualified names

Following [`step4-ambiguous-and-casts.md`](step4-ambiguous-and-casts.md).
Step 4 introduced `Ambiguous`. The natural next step would have been
name lookup — the mechanism that *collapses* an Ambiguous by deciding
whether the inner `NameRef` names a type. But name lookup needs scope:
C++ names live in namespaces, and any lookup pass that doesn't know
about namespaces is doomed from the first non-trivial input.

Step 5 therefore adds **namespaces and qualified names at the parser
level only**. No lookup yet — we're growing the AST shape so that
step 6 (the renamed-from-5 lookup step) has something coherent to
walk.

## Why now

Three reasons:

1. Every real C++ codebase — including this one — uses namespaces.
   The compiler's self-host milestone is a stretch goal, but it's
   non-negotiable: we will eventually parse `namespace cpplet { … }`
   in our own sources.
2. Qualified names (`foo::bar`) are syntactically intrusive: they
   appear in expression position, type position, and declarator
   position. Bolting them on after lookup is harder than building
   them into the leaf-shape now.
3. The `Ambiguous` machinery from step 4 generalises: `foo::bar` *as a
   type* vs *as a value* has the same shape as `(a) * b` — two
   syntactic readings, decided later. Step 5 lays the foundation; step
   6 wires the resolver.

## Target inputs

```c++
// (1) Basic namespace with a definition and a function.
namespace foo {
    int x;
    int f(int y) {
        return y;
    }
}
```

```c++
// (2) Nested-namespace-definition (C++17 shorthand).
namespace a::b {
    int z;
}
```

```c++
// (3) Qualified name in an expression.
int g() {
    return foo::f(foo::x);
}
```

```c++
// (4) Qualified name in a type position.
foo::Bar make() {
    foo::Bar b;
    return b;
}
```

## In scope

- `NamespaceDecl` — `namespace NameRef NamespaceBody` (no trailing
  semicolon — distinct from `struct`).
- Nested-namespace-definition: `namespace A::B::C { … }` — desugars
  into nested `NamespaceDecl`s at parse time (innermost holds the body).
- `NamespaceBody` — the `{ … }` block of a namespace. Renamed from
  generic `Block` once the namespace header is recognised, so the
  declaration rules (`var-decl`, `func-def`, `struct-decl`,
  `namespace-decl`) can fire inside it just like they do at Root.
- `QualifiedName` — `NameRef :: NameRef [:: NameRef ...]`. Treated as
  both Expr-shaped and Type-shaped. Lives wherever a `NameRef` does.
- Extend `is_expr_kind` and `is_type_kind` to admit `QualifiedName`.
- Extend the parent-scope checks on declaration rules to also fire
  inside `NamespaceBody`.

## Out of scope (later steps)

- `using namespace foo;` and `using foo::bar;` — own step, interacts
  with lookup.
- `namespace foo = a::b;` aliases.
- `inline namespace`, `namespace { … }` (anonymous).
- Leading `::` (top-level / global scope qualification: `::foo::bar`).
  Same machinery, but the shape is different enough to defer.
- Out-of-line member-function definitions (`int foo::Bar::method() { … }`)
  — needs declarator-position qualified names; deferred until they
  appear in our self-host target.
- Name lookup / ambiguity resolution (now step 6).

## New AST kinds

- `NamespaceDecl` — children: `(NameRef, NamespaceBody)`. The NameRef
  is the namespace's own name.
- `NamespaceBody` — body of a namespace, holding declaration-shaped
  children (`VarDecl`, `FuncDef`, `StructDecl`, nested
  `NamespaceDecl`). Renamed from `Block` once we know the parent.
- `QualifiedName` — children: 2+ `NameRef` parts in order. The
  separator (`::`) is implicit in the kind; no `punct_id` payload
  needed.

## New rules

In priority order (high to low):

- `rule_qualified_name` — `[NameRef, ::, NameRef]` → `QualifiedName`
  with two parts. Also `[QualifiedName, ::, NameRef]` → extend by
  appending. This grows left-to-right naturally and handles arbitrary
  depth.
- `rule_namespace_decl` — `[Keyword(namespace), NameRef, Block]`
  → `NamespaceDecl` with a `NamespaceBody` (renamed from the `Block`).
  Note: no terminator after the closing brace.
- `rule_nested_namespace_decl` — `[Keyword(namespace), QualifiedName,
  Block]` → cascade of `NamespaceDecl`s, outer to inner, with the
  innermost owning the `NamespaceBody`.
- Extensions to existing rules:
  - `is_expr_kind` accepts `QualifiedName`.
  - `is_type_kind` accepts `QualifiedName`.
  - Declaration rules (`var-decl`, `func-def`, `struct-decl`,
    `namespace-decl` itself) accept `NamespaceBody` as a parent.

## Rule ordering considerations

- `qualified-name` runs **after** `id->nameref` (needs NameRefs) but
  **before** any rule that consumes a bare NameRef in a context where
  a QualifiedName might be intended: in particular `var-decl`,
  `func-call`, `param-list`, `binary-op`. Easiest: put it next to
  `pointer-type` / cast rules in the "shape disambiguation" group.
- `namespace-decl` fires **after** the inner block has reduced (so the
  body has fully-formed declarations). Place after `struct-decl` /
  `func-def` in priority order, since it sits at the same level
  semantically and shares the same shape recognisers.

## Risks

**R1. `::` after a `NameRef` that's later resolved as a type.** Our
parser doesn't yet distinguish "value name" from "type name" — a
NameRef is a NameRef. That's fine: `QualifiedName` is purely
syntactic. Step 6 decides what the parts mean.

**R2. Greedy `qualified-name`.** With the rule extending left-to-right,
`a::b::c` reduces in two firings: `a::b` first, then `QN(a,b) :: c`.
The driver's priority-first scan handles this naturally (each step
finds the earliest `::` to consume). No special left/right context
needed: the only competing shape is `T::x` as a non-static member
reference, which doesn't exist in our subset.

**R3. `NamespaceBody` vs `Block`.** Declaration rules currently only
fire when `p.kind == Root` (or `Block` for `var-decl`, since locals
exist there). We extend with a helper:

```cpp
bool is_decl_scope_kind(NodeKind k) {
    return k == NodeKind::Root || k == NodeKind::NamespaceBody;
}
```

…and use it where rules currently check `p.kind != Root`. Block
checks stay specific (only `var-decl` uses Block, for locals).

**R4. Termination.** `namespace-decl` consumes 3 children and produces
1 (`NamespaceDecl`). It can't recursively re-match its own output
because its pattern needs `Keyword(namespace)` as the first child;
the output is `NamespaceDecl`, not `Keyword`. Safe.

`qualified-name` consumes 3 children → 1, with the same self-non-match
property: its pattern needs `NameRef` / `QualifiedName` *followed by*
`::`. After firing, the result is a `QualifiedName` with no trailing
`::` in the parent's child list. Safe.

## Test coverage

- `namespace_basic.in` — target input (1).
- `namespace_nested_shorthand.in` — target input (2).
- `qualified_expr.in` — target input (3).
- `qualified_type.in` — target input (4).
- `target_step5.in` — small program combining all four.

## Exit criteria

- [x] All new goldens written and passing.
- [x] `NamespaceDecl` / `NamespaceBody` / `QualifiedName` appear in
      the dumps where expected.
- [x] Existing tests still pass (248 → 253).
- [x] This file updated with a Step-5-results section.
- [x] Decision recorded: **extend to step 6**.

---

## Step 5 results

### What worked first try

- The split between `qualified-name` (an early, shape-driven rule) and
  `namespace-decl` (a late, scope-forming rule) fell out cleanly. The
  qualified-name rule grows left-to-right and is fed by the existing
  `id->nameref` reductions; no special left/right context check
  needed.
- `is_decl_scope_kind` replaced three scattered `p.kind != Root`
  checks. Adding `NamespaceBody` to that helper is the only line
  step 6 will need to touch when extending scope to, say,
  `inline namespace` or unnamed namespaces.
- The C++17 shorthand `namespace a::b { … }` desugars at parse time
  into a chain of single-name `NamespaceDecl`s. The body lives only at
  the innermost level. After step 6, name lookup walks the chain
  uniformly — no second code path for the shorthand.
- Both targets (3) and (4) — qualified name in expression and type
  position — fell out of admitting `QualifiedName` into
  `is_expr_kind` / `is_type_kind`. No further rule changes were
  required; var-decl, func-call, return-stmt, arg-list all accepted
  the wider type/expr shape transparently.

### What I almost overlooked

The fixpoint-with-rename pattern is load-bearing: when the parser
first encounters `namespace foo { … }`, the inner body is a `Block`,
not yet a `NamespaceBody`. So `var-decl` (which permits `Block`) can
form `int x;` inside immediately, but `func-def` and `struct-decl`
(restricted to `is_decl_scope_kind`) wait until **after** `namespace-
decl` renames the body. The driver's outer fixpoint loop reapplies
rules to the freshly-renamed body, and they fire on the second pass.

If `func-def` were instead permitted inside any `Block`, this would
"work" eagerly but would also allow nested function *definitions*
inside ordinary function bodies — invalid in C++. Keeping the
restriction tight, and relying on the rename + re-iteration, costs
one extra pass and buys correct behaviour. Worth the trade.

### Decisions deferred

- `using namespace foo;` and `using foo::bar;` — left for the
  using-declarations step (between step 5 and step 6, or folded into
  step 6's lookup work).
- Anonymous namespaces (`namespace { … }`) — trivially supported as a
  one-line rule variant (empty NameRef child), but no current test
  motivates it. Adding when needed.
- Leading-`::` global qualification — same machinery, different
  prefix; deferred until a target input requires it.
- Out-of-line member-function definitions (`int foo::Bar::method() { … }`)
  — needs qualified declarators in func-def's pattern; deferred.

### Verdict — extend to step 6

The parser now produces `NamespaceDecl` / `NamespaceBody` /
`QualifiedName` cleanly across all four target inputs, with the
nested-namespace shorthand desugared and qualified names appearing in
both type and expression positions. 253/253 tests passing. The path
is open to **step 6**: introduce a minimal symbol-table pass that
collects names declared inside each namespace, walks `QualifiedName`
parts to resolve to a declaration, and uses the result to collapse
the `Ambiguous` nodes left over from step 4.
