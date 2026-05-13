# Step 3 — pointers, structs, unary ops, member access

Following [`step2-c-subset.md`](step2-c-subset.md). The C subset parses
without pointers or aggregates; step 3 brings them in, plus the
prefix-unary operators and member-access syntax that go with them.

## Target program

```c
struct Point {
    int x;
    int y;
};

int read_int(int *ptr) {
    return *ptr;
}

int main() {
    Point p;
    p.x = 1;
    p.y = 2;
    int v = p.x + p.y;
    int sum = 0;
    sum = read_int(&sum) + v;
    return sum;
}
```

This exercises: struct declaration with fields; pointer parameter typed
with a built-in (`int *ptr`); unary dereference and address-of inside
expressions; struct-typed variable (`Point p;`); dotted member access
both as a read (`p.x + p.y`) and as an assignment target (`p.x = 1`);
function call with `&sum` as an argument.

## In scope

- **Pointer types built on a built-in** — `int *p`, `int *p = expr;`,
  pointer params, pointer return types. Lexer-class `*` between a
  `BuiltinType` and a `NameRef` reduces to `PointerType(BuiltinType)`.
- **Unary `*` (dereference) and `&` (address-of)** in expressions.
  Distinguished from binary `*` / `&` by left context: a unary form
  has no `Expr` immediately to its left (start of the children list,
  or after `=`, `,`, `(`, `return`, ...).
- **Member access `.` and `->`** as expressions:
  `Expr . NameRef` → `MemberAccess`, `Expr -> NameRef` → `MemberAccess`
  with a flag/op indicating arrow form. Tighter binding than any
  binary op.
- **Struct declarations**: `struct NameRef { FieldDecl* } ;`, where
  each field is `Type NameRef ;`. Fields don't have initializers in
  this step.
- **Struct-typed variables** (no pointer): `Point p;`. `NameRef` is
  accepted as the "type" position in `VarDecl` and `ParamDecl`. The
  ambiguity here (could `Point` be a variable?) is resolved by
  preferring the declaration interpretation, per [stmt.ambig]/1.
- **VarDecl without initializer**: `Type Name ;`.
- The existing rule set continues to work unchanged.

## Out of scope (defer to a later step)

- **`Point *p`** — pointer to a user type. The `NameRef * NameRef ;`
  shape conflicts with `Expr * Expr ;` (multiplication-statement)
  without further information. We'll address this either when we
  finally introduce the `Ambiguous` node, or via a lightweight symbol
  table that knows which `NameRef`s are types.
- Arrays and subscript `a[i]`.
- Multiple-pointer declarators (`int **q`).
- Function pointers, pointer-to-member.
- References (`int &r`).
- `union`, `enum`, `typedef`.
- Compound member access chains involving casts.

## New AST kinds

- `PointerType` — wraps a child Type (currently always `BuiltinType`;
  later `NameRef`-as-type).
- `UnaryOp` — single child (the operand), `punct_id` carries the
  operator (`&`, `*`, plus future `-`, `+`, `!`).
- `MemberAccess` — children = `(Expr, NameRef)`, `punct_id` is `.` or
  `->`.
- `StructDecl` — children = `(NameRef, Block-of-FieldDecls)`.
- `FieldDecl` — children = `(Type, NameRef)`.

## New rules

In priority order (high to low):

- `rule_pointer_type` — `[BuiltinType, *, ...Name-ish]` → consume the
  first two children, wrap into `PointerType`. The third child is
  inspected (must be a NameRef or another type-like) to avoid firing
  in pure-expression contexts.
- `rule_unary_addr_of` / `rule_unary_deref` — `[&|*, Expr]` where the
  preceding child (if any) is not an `Expr`. Fires for `*ptr` in
  `return *ptr;` and for `&sum` in `read_int(&sum)`.
- `rule_member_access_dot` / `rule_member_access_arrow` —
  `[Expr, ., NameRef]` / `[Expr, ->, NameRef]` → `MemberAccess`.
  Higher precedence than any binary op.
- `rule_struct_decl` — `[Keyword(struct), NameRef, Block, ;]` →
  `StructDecl`. Block contents are then refined into `FieldDecl`s by
  a parent-guarded variant of `rule_field_decl`.
- `rule_field_decl` — `[Type, NameRef, ;]` inside the StructDecl's
  Block → `FieldDecl`. (We may end up reusing `var-decl` here with a
  parent-kind hint; pick whichever is cleaner once writing.)
- Extend `rule_var_decl` — accept `NameRef` (used as type) in the
  type position; allow no-init form `Type Name ;`.
- Extend `rule_param_list` — accept `NameRef` and `PointerType` as
  the type position in each pair.

## Risks

**R1. `Point *p`.** Acknowledged and explicitly deferred — see "Out of
scope". The target program avoids the construct.

**R2. Unary vs binary `*`/`&`.** Resolved by left-context check:
unary fires only when there's no `Expr` immediately to the left. The
risk is missing a context: e.g. after `?` in a ternary, after `:` in
a label, etc. None of those are in scope, but we keep the rule
defensive: "preceding child is none, or is a Punctuator, or is a
Keyword". Anything that's an `Expr` blocks the unary form.

**R3. Member access precedence.** `.` and `->` must reduce before any
binary operator so that `a.x + b.y` becomes `+(.x .y)` and not
`(a (.x+b) .y)`. Achieved by placing member-access rules ahead of
`binary-op` in the priority list.

**R4. Struct body parsing.** The struct's `Block` is parsed as a
generic `Block` first (because `{...}` always becomes `Block`).
`rule_field_decl` then activates only when its parent is the
Block-of-a-StructDecl. We need a way to recognise that — easiest is
to introduce a sentinel: after `Keyword(struct) NameRef Block`, the
combiner rule produces `StructDecl` with a *renamed* member block
(e.g. `StructBody`), and `rule_field_decl` keys on
`parent.kind == StructBody`.

## Test coverage

- `pointer_param.in` — `int read_int(int *ptr) { return *ptr; }`
- `unary_addr_of.in` — `int f(int x) { return &x; }` (treats `&x` as
  the return expr)
- `member_access_dot.in` — `int main() { Point p; int v = p.x; return v; }`
- `member_access_arrow.in` — return value from an `int *` (skip,
  needs subscript or deref via `->` on a struct pointer which we
  said is deferred). Cover via a small synthetic: `int main()
  { return ptr->x; }` (where `ptr` is undeclared but syntactically
  fine).
- `struct_decl.in` — bare `struct Point { int x; int y; };`
- `var_no_init.in` — `int main() { int x; return x; }`
- `target_program.in` — the program at the top of this file.

## Exit criteria

- [x] All new goldens written and passing.
- [x] `target_program.in` parses to a stable AST with no loose
      `TokenPunct`/`TokenKw` nodes.
- [x] Existing tests still pass (244/244 after step 3).
- [x] This file updated with a Step-3-results section.
- [x] Decision recorded: **extend to step 4**.

---

## Step 3 results

### What worked first try

- `pointer-type` rule with right-context terminator check.
- `unary-prefix` rule with left-context "no Expr to the left" check.
- `member-access` rule sitting between structural wrappers and
  `binary-op` in priority.
- `struct-decl` transforming the Block into a `StructBody`.
- The `is_type_kind` helper (BuiltinType / NameRef / PointerType)
  cleaned up `var-decl` and `param-list` without ad-hoc branches.

### What broke and what we learned

**One regression**: `binary_precedence` (from step 2) failed initially
because `pointer-type` was over-eager. With only a right-context check
(terminator after Name), the rule fired on the `b * c` inside
`int r = a + b * c;` — the trailing `;` looked like a valid declarator
terminator. The fix was **left-context**: refuse to fire when the
preceding sibling is an `Expr` or a binary operator. That single guard
keeps the rule from grabbing the inside of a longer expression while
preserving the C++ ambiguity resolution for standalone `a * b;`
(still parsed as a pointer declaration, per [stmt.ambig]/1).

Same shape as the `func-call` look-behind added in step 2: combiner
rules need both left and right context to be sure they're at a
syntactically meaningful position.

### Decisions deferred

- `FieldDecl` not introduced. Struct body fields are plain `VarDecl`
  inside a `StructBody`. The structural parent tells the semantic
  phase later that these are fields. Saves one node kind.
- The `Point *p;` (user-typed pointer) ambiguity remains explicitly
  deferred. We only accept the unambiguous pointer-decl shape where
  the type is a built-in keyword. User-typed pointer declarations are
  the natural target of step 4.

### Verdict — extend to step 4

The parser handles structs, pointers (with built-in element types),
unary `*`/`&`, member access via both `.` and `->`, and the small
target program. 244/244 tests passing. The remaining `Point *p;`
ambiguity is the natural opening for **step 4**, where we finally
introduce the `Ambiguous` node we've been planning since `base.md`.
