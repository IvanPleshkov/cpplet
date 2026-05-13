# Step 2 — C-like subset

Following [`base.md`](base.md), the model and the spike infrastructure are
proven. Step 2 grows the rule set to cover a realistic C-style program
without yet biting off the `T *x` ambiguity, pointers, structs, or
templates.

## Target program

The smallest interesting program that exercises types, multi-param
functions, expressions with precedence, function calls, and control flow:

```c
int add(int a, int b) {
    return a + b;
}

int max(int a, int b) {
    if (a > b) {
        return a;
    } else {
        return b;
    }
}

int main() {
    int x = 3;
    int y = 5;
    int z = add(x, y);
    while (z > 0) {
        z = z - 1;
    }
    return max(x, y);
}
```

If this parses to a stable AST, step 2 is done.

## In scope

- Built-in types: `int`, `char`, `void`, `bool` (treat as four keywords
  → BuiltinType variants; no modifiers like `signed`/`short`/`long` yet).
- Multi-parameter function definitions: `T f(T a, T b) { ... }`.
- Local variable declarations inside blocks (`int z = ...;` in main).
- Variable initialization with arbitrary expressions, not just literals.
- Binary operators with proper precedence (single generic rule, see
  "New rules" below):
  `*` `/` `%`, `+` `-`, `<` `>` `<=` `>=`, `==` `!=`, `&&`, `||`, `=`.
  Right-associativity of `=` and friends: deferred — we'll get one
  assignment per statement at this stage.
- Function call expressions: `f(arg, arg)`.
- Comma-separated expression lists inside `()` (in call context).
- `if (cond) stmt`, `if (cond) stmt else stmt`.
- `while (cond) stmt`.
- Multiple top-level declarations in one file (we already handle this
  via root scanning; nothing new).

## Out of scope (next steps)

- Pointers / references — own step because of the `T *x` ambiguity
  (declaration vs multiplication-statement).
- Arrays, subscripting `a[i]`.
- `struct` / `union` / `enum` / `typedef`.
- `for` / `do-while` / `switch` / `goto` / labels.
- Cast expressions `(T)x`, `sizeof`, `&x`, `*p`.
- Compound assignment, bitwise / shift operators, ternary, `++`/`--`.
- Templates and concepts (own step after C-like is solid).

## New rules

The bullet on the left is the rule key; the right is the pattern in
plain English. Roughly 8-10 new rules, plus extensions to two existing
ones.

- `rule_char_void_bool_keywords` — leaf wrappers for the additional
  built-in types, analogous to `rule_int_keyword`.
- `rule_param_list` — inside `ParenGroup` whose first child is
  `BuiltinType`, parse it as comma-separated `BuiltinType NameRef`
  pairs into `ParamList` of `ParamDecl`s. Replaces the current
  `rule_param_decl` (which only matched a single param at a time).
- `rule_arg_list` — inside `ParenGroup` whose first child is an
  `Expr`, parse comma-separated expressions into `ArgList`.
- `rule_func_call` — `Expr ParenGroup{...args}` adjacent → `CallExpr`.
  Fires in expression contexts (Root for the spike — irrelevant here —
  and inside Block and inside `ArgList`/`ParenGroup` to enable nesting).
- `rule_binary_op` — **one generic rule** matching
  `Expr <punct-op> Expr` and folding into `BinaryOp`. Uses a
  precedence table; defers if the next sibling is a binary operator
  of strictly higher precedence. This single rule replaces the
  per-operator family.
- `rule_var_decl` — relax to allow any `Expr` for the init (already
  written that way; just verify with new tests).
- `rule_if_stmt` — `Keyword(if) ParenGroup(Expr) Stmt [Keyword(else) Stmt]`
  → `IfStmt`.
- `rule_while_stmt` — `Keyword(while) ParenGroup(Expr) Stmt` →
  `WhileStmt`.
- `rule_expr_stmt` — `Expr Punct(;)` inside `Block` → `ExprStmt`
  (already declared in `NodeKind`; activate the rule).

## Risks and how to handle them

**R1. Precedence via lookahead.** The single-rule approach works iff
"defer when next op has strictly higher precedence" produces
left-associative reductions. Test plan: `a + b * c`, `a * b + c`,
`a + b - c` (left-assoc), `a - b - c` (also left-assoc; result should
be `((a-b)-c)`). If any of these mis-parse, fall back to per-level
rules.

**R2. `ParenGroup` polysemy.** Same node kind serves params, args, and
grouping. Disambiguation by parent + by first child:
- After `BuiltinType NameRef` at Root → params (handled by `param_list`).
- After an `Expr` in expression context → args (handled by `arg_list`
  inside the ParenGroup, then `func_call` adjacent).
- Standalone in expression context → grouping (will need rule when we
  add cast/expr forms; not yet).

This is exactly McPeak's section-5.3 enriched-AST trick: the same
`ParenGroup` kind survives but the context resolves it.

**R3. First real ambiguity?** None of the target-program constructs is
ambiguous in C subset (we deliberately excluded `T *x`). If something
unexpected becomes ambiguous, we introduce `Ambiguous` properly here
rather than punting; record the encounter in this doc.

**R4. Rule firing order at root.** Our driver applies rules at each
position before moving on. With binary operators added, root-level
children are richer. Verify that `Block` and `ParenGroup` still form
before `func_def`/`while_stmt` see them — they should, since paren-group
and block fire on raw `{`/`(` regardless of left context.

## Test coverage plan

Goldens under `tests/unit/parser/`:

- `multi_param_func.in` — `int add(int a, int b) { return a + b; }`
- `local_var_decl.in` — function with local `int z = 5; return z;`
- `binary_precedence.in` — `int r = a + b * c;` confirms `(b*c)` first
- `binary_left_assoc.in` — `int r = a - b - c;` should be `((a-b)-c)`
- `func_call.in` — `int r = add(x, y);`
- `if_else.in` — `if (a > b) return a; else return b;`
- `while_loop.in` — `while (z > 0) { z = z - 1; }`
- `target_program.in` — the full program at the top of this file
- All existing tests still pass.

## Exit criteria

- [x] All goldens above written and passing.
- [x] `target_program.in` parses to a stable AST with no loose
      `TokenPunct`/`TokenKw` nodes.
- [x] All existing tests still pass (237/237 after step 2).
- [x] This file updated with a Step-2-results section.
- [x] Decision recorded: **extend to next step**.

---

## Step 2 results

### Surprises and revisions

**R1 — Driver scan strategy was wrong.** The original "scan positions
left-to-right, try rules at each position in priority order" lets a
lower-priority rule fire at position N before a higher-priority rule
gets a chance at position N-1 with a child that hasn't formed yet.
Concrete failure: inside a Block, after `id → NameRef` reduces a token
at position 1, the same iteration tries `expr-stmt` (Expr ;) at that
same position and fires — before `return-stmt` at position 0 sees the
NameRef. Result: `[return, ExprStmt]` instead of `[ReturnStmt]`.

Fix: **priority-first scan**. The driver now iterates the rule list in
priority order and sweeps all positions for *each rule* before moving
on. First rule that fires anywhere wins; `step()` returns. The outer
fixpoint loop re-runs `step()` so higher-priority rules get another
sweep after a lower-priority one set the stage.

This makes the rule list *globally* priority-ordered, which is much
easier to reason about than the local-priority-per-position scheme.
Cost: more iterations per pass; fine for our scope.

**R2 — `=` forced a special priority slot.** `int x = 42;` contains an
`=`, which is both a binary operator (assignment) and a syntactic
separator inside a VarDecl. With the generic `rule_binary_op` matching
any `Expr op Expr`, it would consume `x = 42` into a `BinaryOp(=)`
before `rule_var_decl` could match `Type Name = Expr ;`. Solution:
place `var-decl` **before** `binary-op` in the priority list. The
"expressions before statements" principle holds for everything except
declarations-with-initializer.

**R3 — `int main()` parsed as a CallExpr.** `func-call` was greedy:
`NameRef ParenGroup{...}` always fired. Look-behind guard added: if
the callee is preceded by a `BuiltinType`, the construct is a function
declarator, not a call — defer to `func-def`. Same shape of
disambiguation McPeak documents in section 5.3, but expressed as a
rule-local check rather than via extra AST nodes.

**R4 — `arg-list` over-eagerly wrapped single Expr.** `if (a > b)`
forms `ParenGroup{BinaryOp}`, but `rule_arg_list` then wrapped that
single Expr in an ArgList: `ParenGroup{ArgList{BinaryOp}}`. The
`rule_if_stmt` expects the ParenGroup to hold a single Expr directly.
Fix: `arg-list` now requires at least one comma (≥ 2 expressions).
`rule_func_call` handles all three shapes uniformly: empty parens
(0 args), single-Expr parens (1 arg), and parens with an ArgList
(≥ 2 args), normalising the result to `CallExpr(callee, ArgList(...))`.

### Patterns we adopted

Two patterns crystallised in step 2 that we'll carry forward:

**P1. Parent-kind guards on every combiner rule.** Without these the
spike already non-terminated (see `base.md` Q5). Step 2 added several
more guards (`Root`, `Block`, `ParenGroup`) — they continue to be
load-bearing for both correctness and termination.

**P2. Look-behind / look-ahead in rules.** `rule_func_call`'s look-
behind for `BuiltinType` is a small example. `rule_binary_op`'s look-
ahead for higher-precedence operators is another. These are local to
the rule and easy to read; this is the same trick McPeak uses with
his enriched-AST nodes (`Grouping()`, `Paren()`) but expressed inside
the matcher rather than via extra tree nodes.

### Performance

The target program (28 source lines, ~80 tokens) parses through the
fixpoint in a moderate number of passes. No measurable wall-clock
time. We haven't stressed the driver on larger inputs yet — that will
become interesting when we audit our own codebase.

### Verdict — extend to next step

The C-like subset works. The next file in this directory will plan
**step 3**: pointers/references and structs. The pointer-vs-
multiplication ambiguity is the first place we'll need to introduce
the `Ambiguous` node, which we've been planning but haven't yet built.
