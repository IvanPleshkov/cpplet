# Step 8 — grammar gaps

Following [`step7-c-with-classes.md`](step7-c-with-classes.md). After
step 7 we parse a credible C-with-classes subset. Step 8 is the
*horizontal* expansion: fill in the everyday grammar that step 7
deliberately skipped — control-flow statements, literal expressions
beyond integers, and the dozens of operators C++ takes for granted.
No new architectural ideas; lots of small rules.

## Why now

- The class-handling architecture is solid (rule-rewriting, ambiguity
  as data, scope tree). Adding more leaf and combinator rules is
  cheap.
- Almost any non-trivial real C++ uses `for` / `++` / `"string"` /
  `?:` — the parser today doesn't. Fixing this widens the test corpus
  immediately.
- Templates (step 9) need a richer expression grammar to be useful:
  `vector<int>(n, 0)` involves call-shape, args, ints, semicolons —
  all already there — but `static_cast<T>(x)` and `sizeof(T)` and the
  named casts need extra work. Doing the simple ones first lets us
  reuse them.

## Target inputs

```cpp
// (1) Classic for, do-while.
int sum(int n) {
    int total = 0;
    for (int i = 0; i < n; ++i) {
        total = total + i;
    }
    int j = 0;
    do {
        j = j + 1;
    } while (j < n);
    return total;
}
```

```cpp
// (2) Switch, case, default, break.
int classify(int x) {
    switch (x) {
        case 0:
            return 0;
        case 1:
        case 2:
            return x + 10;
        default:
            return -1;
    }
}
```

```cpp
// (3) String / char / bool / nullptr literals as Exprs.
const char* greet() {
    return "hello";
}

bool is_alpha(char c) {
    return c >= 'a';
}

int* origin() {
    return nullptr;
}

bool always() {
    return true;
}
```

```cpp
// (4) Increment / decrement / unary !, -.
int neighbours(int a, int b) {
    a = -a;
    if (!a) return 0;
    int x = a++;
    int y = ++b;
    return x + y;
}
```

```cpp
// (5) Compound assignment, ternary, bitwise.
int merge(int a, int b) {
    a += b;
    a |= 1;
    a <<= 2;
    return a > b ? a : b;
}
```

```cpp
// (6) sizeof + array subscript.
int sub(int* a, int n) {
    int total = a[0];
    int width = sizeof(int);
    return total + width + n;
}
```

## In scope

### Control flow
- `for (init; cond; iter) body` — `ForStmt`. Init is a Stmt-shape
  (VarDecl or ExprStmt — we already form both). Cond and iter are
  Expr (or empty). Body is a Stmt.
- `do body while (cond);` — `DoStmt`.
- `switch (e) { … }` — `SwitchStmt`. Body is a `Block` (no rename
  needed — control-flow rules inside it work as in any block).
- `case <Expr> :` and `default :` — `CaseLabel`, `DefaultLabel`. Plain
  nodes carrying the constant expression (case) or nothing (default).
  Both are Stmt-shaped so they sit happily as Block children.
- `break ;` — `BreakStmt`.
- `continue ;` — `ContinueStmt`.

### Literals as expressions
- `StringLit` from `TokenStringLit` — carries decoded content + prefix
  (already on the lexer side; just wrap as an Expr leaf).
- `CharLit` from `TokenCharLit` — carries the code-point + prefix.
- `BoolLit` from `Keyword(true|false)` — `is_expr_kind`. `keyword_id`
  records which one.
- `NullPtrLit` from `Keyword(nullptr)` — same shape.

### Unary operators
Add a leaner unary-prefix family. The existing `unary-prefix` covers
only `*` and `&` because they're the ambiguous-with-binary ones. Add:
- `++x` / `--x` → `UnaryOp(PlusPlus|MinusMinus, Expr)` — pre-increment.
- `!x` → `UnaryOp(LogicalNot, Expr)`.
- `~x` → `UnaryOp(Tilde, Expr)`. Watch the dtor shape: dtor is
  `~ Name ( )` with a specific 3-prefix; unary `~Expr` is `~ Expr`
  generally. Disambiguate by left-context AND by the kind of the
  next sibling (Expr → unary; NameRef-followed-by-`(` → dtor wins
  via its own rule's higher priority).
- `-x` / `+x` → `UnaryOp(Minus|Plus, Expr)` — sign. Disambiguates
  from binary `-`/`+` by left-context (no Expr to the left).

### Postfix operators
- `x++` / `x--` → `UnaryOp(PlusPlus|MinusMinus, Expr)` with a payload
  flag `is_postfix`. Storing the flag on the UnaryOp (via a separate
  field or a new NodeKind `PostfixUnaryOp`) keeps the AST clear.

### Binary operators
Extend the existing precedence table. We currently have `* / %`,
`+ -`, comparison, equality, `&&`, `||`, `=`. Add:
- `<<` `>>` — between `+/-` and comparison (per C++).
- Bitwise `&`, `^`, `|` — below comparison but above `&&` (per C++:
  `&`(110ish), `^`, `|`, then `&&`, `||`).
- Compound assignment `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`,
  `<<=`, `>>=` — at the same precedence as `=`.

C++ precedence table (lower = looser; numbers are *our* internal
scale, not the standard's level numbers):
- `*` `/` `%` — 70
- `+` `-` — 60
- `<<` `>>` — 55
- `<` `>` `<=` `>=` — 50
- `==` `!=` — 40
- `&` (binary) — 38
- `^` — 36
- `|` — 34
- `&&` — 30
- `||` — 20
- `?:` — 15 (ternary, but lives in its own rule)
- `=` and compound — 10 (right-assoc, but we already left-fold via
  defer-when-next-higher — works fine for `=` too because nothing
  sits *strictly* above it in our table at the same operand kind).

### Ternary
- `Expr ? Expr : Expr` → `TernaryExpr` with three children. Priority
  lower than `||`, higher than `=`.
- The `:` here collides with mem-init-list / inheritance / access-
  spec / case-label. Disambiguation: ternary needs an `Expr ?` to the
  *left* of the `:`, so the left-context check rules out the others
  (none of which have `?` before).

### sizeof
- `sizeof ( Expr )` → `SizeofExpr` (single Expr child).
- `sizeof ( Type )` → `SizeofType` (single Type child).
- Distinguish by what's inside the parens (Expr vs is_type_kind).
  Empty parens are an error in real C++; we tolerate as no-match.

### Array subscript
- `Expr [ Expr ]` → `SubscriptExpr`. Brackets are tokens we never
  built a rule for: introduce `rule_bracket_group` analogous to
  `rule_paren_group` (produces `BracketGroup`), then
  `rule_subscript_expr` consuming `[Expr, BracketGroup{single Expr}]`.

## Out of scope (later steps)

- **Templates and template-id parsing** — `static_cast<T>(x)`,
  `dynamic_cast`, `vector<int>` and friends. Own step.
- **`new` / `delete` (and `new T[n]`)** — together with placement-new
  syntax. Own step.
- **Range-based `for (auto x : c)`** — needs `auto` + iterator
  resolution. Defer with rest of `auto`.
- **`try` / `catch` / `throw` / `noexcept`** — exceptions. Own step.
- **`goto` + labels** — almost never used; drop until we hit code that
  needs it.
- **The C-style `,` operator in non-call contexts** — too uncommon to
  justify ambiguity with function-arg commas. Defer.
- **C-style cast `(T)x` with user `T`** — already deferred since
  step 4 (Ambiguous-only path).
- **Bit-field `int x : 4;`** — collides with our `:` rules. Defer.
- **Suffix-`T const`** — still cosmetic-only.

## New AST kinds

- `ForStmt`, `DoStmt`, `SwitchStmt`, `CaseLabel`, `DefaultLabel`,
  `BreakStmt`, `ContinueStmt`.
- `StringLit`, `CharLit`, `BoolLit`, `NullPtrLit`.
- `TernaryExpr`, `SizeofExpr`, `SizeofType`.
- `BracketGroup`, `SubscriptExpr`.
- `PostfixUnaryOp` — chosen over a flag on `UnaryOp` to keep the
  AST shape obvious to the dumper and to lookup-stage walkers.

## New rules (priority sketch; final order in `spike_rules.cpp`)

Leaf family:
- `rule_string_literal` — `TokenStringLit` → `StringLit`.
- `rule_char_literal` — `TokenCharLit` → `CharLit`.
- `rule_bool_literal` — `TokenKw(true|false)` → `BoolLit`.
- `rule_nullptr_literal` — `TokenKw(nullptr)` → `NullPtrLit`.

Structural:
- `rule_bracket_group` — `[, …, ]` → `BracketGroup` (mirrors
  `paren-group`).

Expression rules (mostly after `cast-*` and before `binary-op`):
- `rule_postfix_inc_dec` — `[Expr, ++|--]` → `PostfixUnaryOp`.
- `rule_subscript_expr` — `[Expr, BracketGroup{Expr}]` → `SubscriptExpr`.
- `rule_unary_inc_dec` — `[++|--, Expr]` (no Expr to the left) →
  `UnaryOp`.
- `rule_unary_logical_not` — `[!, Expr]` (no Expr to the left).
- `rule_unary_tilde` — `[~, Expr]` (no Expr to the left, no NameRef
  follow-up that's a dtor shape).
- `rule_unary_sign` — `[-|+, Expr]` (no Expr to the left).
- `rule_sizeof_expr` / `rule_sizeof_type` — `[sizeof, ParenGroup{…}]`.
- `rule_ternary_expr` — `[Expr, ?, Expr, :, Expr]` with left-context
  guard requiring no other rule has claimed any of the operands.

Binary op family stays as one generic rule; we just widen its
precedence table. Compound assignments are folded into the same
op_precedence switch (same priority as `=`).

Statement rules (inside Block):
- `rule_for_stmt` — `[for, ParenGroup{header}, Stmt]`. Header is
  three semicolon-separated parts (init, cond, iter), each may be
  empty or any expression / declaration.
- `rule_do_stmt` — `[do, Block, while, ParenExpr, ;]`.
- `rule_switch_stmt` — `[switch, ParenExpr, Block]`.
- `rule_case_label` — inside a `Block` that's a switch body:
  `[case, Expr, :]` → `CaseLabel` (Expr is the constant).
- `rule_default_label` — `[default, :]` → `DefaultLabel`.
- `rule_break_stmt` — `[break, ;]`.
- `rule_continue_stmt` — `[continue, ;]`.

## Rule ordering considerations

- **Postfix `x++` vs binary `x + +y`.** No real conflict because
  `+ +` is two separate punctuators, not the `++` token. The lexer
  already emits `++` as one token (verified in step 1). Postfix
  fires when the right neighbour is the `++` punctuator with no Expr
  on its right.
- **Prefix `++x` / `!x` / `~x` / `-x` / `+x` vs binary.** Left-context
  check: only fire when the slot to the left is not an Expr. Same
  trick as today's `*`/`&` unary.
- **Ternary `:` vs other colons.** Ternary needs `? Expr` to the
  left of `:`; only ternary has that.
- **`case <const> :` vs ternary.** Inside a switch body, `case k :`
  has `case k` left of `:`, not `? Expr`. No conflict.
- **`for` header parsing.** The init position can be either a VarDecl
  (`int i = 0`) or an ExprStmt (`i = 0`). Both already form by
  the time the for-stmt rule fires inside its ParenGroup-of-the-
  header. We treat the header's ParenGroup as a special wrapper:
  `for (init; cond; iter)` parses as `[for, ParenGroup{Stmt, ;, Expr,
  ;, Expr}, Stmt]`. The inner ParenGroup keeps its raw shape until
  the for-stmt rule extracts the three slots. This means **we must
  not let `arg-list` or `paren-expr` reshape the for-header
  ParenGroup**. Concrete approach: the for-stmt rule scans the
  ParenGroup itself and breaks it on the two `;`s.

## Risks

**R1. ParenGroup polysemy expands again.** Today: params, args,
condition, grouping, ctor-init. Adding: for-header. Each consumer
keys on the parent kind and on the ParenGroup's contents. As long as
the for-stmt rule's pattern-match on `[for, ParenGroup, Stmt]` only
fires inside `Block` and the ParenGroup hasn't been collapsed by
`paren-expr`, we're fine. The collapse risk: paren-expr fires on
ParenGroup-with-single-Expr. The for-header always has `;` punctuators
inside (so it's never single-Expr after paren-group fires) — safe.

**R2. `case` body parsing.** The classic `switch` body has labels
followed by statements, with `break` separating cases. Our model
keeps them as ordered children of the Block; no nesting. That's
syntactically right; the semantic phase handles fall-through.

**R3. Compound assignment as binary-op.** They're right-associative
in C++ (`a = b = c` is `a = (b = c)`). Our generic rule folds left-
to-right via the next-op-higher-precedence look-ahead. At the same
precedence, the leftmost match wins, producing left-fold. For `a =
b = c` this would build `BinaryOp(=, BinaryOp(=, a, b), c)` —
wrong association. Step-8 acceptance: live with it. Semantics for
assignment cares about lvalue-ness, not associativity tree-shape;
we'll revisit if a real input depends on it. (Note: for `+=`
specifically, the issue is identical and equally tolerable for now.)

**R4. Ternary precedence.** Lower than `||`, higher than `=`. The
generic `binary-op` rule could swallow `Expr ? Expr` as a binary op
on `?` (precedence 15ish) if we added it to the table. We won't —
ternary lives in its own rule that pattern-matches
`Expr ? Expr : Expr` directly.

**R5. The `:` proliferation continues.** Now we have: ternary,
inheritance, mem-init-list, access-spec, case-label, label-stmt
(future). Each rule keys on a different left context. We need to be
disciplined about left-context checks.

**R6. Unary sign vs binary.** `int x = -3;` should be unary minus.
`int y = a - 3;` should be binary minus. Discriminator: no Expr to
the left. Same as today's `*`/`&` discipline. Works straightforwardly.

## Test coverage

Under `tests/unit/parser/`, one focused test per group plus an
integration:

- `for_stmt.in` — target (1) for part.
- `do_while.in` — target (1) do part.
- `switch_basic.in` — target (2).
- `string_char_lit.in` — string + char literals in return position.
- `bool_nullptr_lit.in` — bool/nullptr in return position.
- `unary_inc_dec.in` — prefix and postfix `++/--`, also `-` and `!`.
- `compound_assign.in` — `+=`, `<<=`, `|=`.
- `ternary.in` — `a > b ? a : b`.
- `bitwise_shift.in` — `<<`, `>>`, `&`, `|`, `^`.
- `sizeof.in` — `sizeof(int)` and `sizeof(x)`.
- `subscript.in` — `a[0]`, `a[i + 1]`.
- `target_step8.in` — small program combining everything.

## Exit criteria

- [x] All new goldens written and passing.
- [x] No regressions: 273 → 286 (+13 new tests).
- [x] `target_step8.in` parses with zero loose `TokenPunct` / `TokenKw`
      nodes.
- [x] This file updated with a Step-8-results section.
- [x] Decision recorded: **stress-test next** — with control flow +
      operators + classes in place, real-code testing should drive
      step 9 selection.

---

## Step 8 results

13 new tests, 286/286 passing, 0 regressions. Binary grew ~25 KB
(417 → 442 KB), well under budget. All six checkpoints landed in
the order the plan suggested.

### Bugs caught (and what they teach)

**R7 (un-planned): `func-call` greedily eats inside `BinaryOp`.**
Surfaced on `int z = (1) + (2);`. After binary-op folds the operands,
`BinaryOp(+, ParenExpr, ParenExpr)` lives momentarily with two
`ParenExpr` children. func-call's pattern `[Expr, ParenExpr-or-
ParenGroup]` saw them as adjacent and folded into `CallExpr`,
leaving the BinaryOp with only one child.

Fix: introduced `is_sequence_kind` (Root / Block / NamespaceBody /
ParenGroup / BracketGroup / ArgList). Rules that key on "Expr
followed by some group" — currently `func-call` and the new
`subscript-expr` — restrict to sequence parents. Expression-
composition nodes (BinaryOp, …) have child slots whose adjacency
isn't source adjacency, so those rules skip them.

General lesson: any future "Expr ⊕ X" combinator must opt in to
`is_sequence_kind` to stay safe.

**R8: pointer-/reference-type's inside-`ParenGroup` rule was too
aggressive.** `(a & b)` and `(a * b)` were being parsed as
`(reference-to-a b)` / `(pointer-to-a *b)` because the right-context
check accepted "no terminator inside a ParenGroup" as a single-param
declarator. Fix: inside ParenGroup, require the Type to be NOT a
bare `NameRef`. Built-in / qualified / pointer / reference / qualified-
name types still parse cleanly (`(int *p)` and `(const int *p)`);
user-typed `NameRef *NameRef` inside parens stays unresolved.

User-typed pointer-params (`(MyType *p)`) genuinely are ambiguous in
C++ (cast-vs-param). Logged as a step-9 candidate for the Ambiguous
mechanism.

### What worked first try

- Literals (string / char / bool / nullptr): one-rule leaf each,
  plus a small `wrap_token_as_node` update for `TokenStringLit` /
  `TokenCharLit`.
- Compound assignment + bitwise / shift fell out of widening the
  precedence table.
- Postfix `++` / `--` mirror prefix shape with `Expr` on the left
  instead of the right. Distinct AST node (`PostfixUnaryOp`) keeps
  the dump unambiguous.
- Right-associative ternary via "defer when next is `?`" — same
  pattern as binary-op's higher-precedence defer. `a ? b : c ? d : e`
  lands as `a ? b : (c ? d : e)`.
- Switch / case / default / break / continue — independent and
  mechanical; the `:` after `case <Expr>` doesn't collide with
  ternary because it's preceded by `Expr` not `Expr ?`.
- `sizeof(T)` vs `sizeof(expr)`: `paren-expr` lifts `(name)` to
  `ParenExpr` eagerly, so by the time `sizeof` runs the Expr case is
  obvious; the Type case fires only when the inner is a non-`NameRef`
  Type.
- `for` header parsing: extending `var-decl` and `expr-stmt` to also
  fire inside `ParenGroup` lets the init/cond slots form as
  `VarDecl` / `ExprStmt` naturally. The for-stmt rule then matches
  `[VarDecl|ExprStmt, ExprStmt, Expr]` inside the ParenGroup, plus
  the body Stmt outside.

### Deliberately deferred

- **Empty slots in `for` headers** — `for (;;)`, `for (;; ++i)`,
  etc. Today the for-stmt rule requires all three slots populated.
- **`~x` unary** — bitwise NOT on a plain Expr; shares `~` with
  dtor-prefix.
- **`->*` and `.*`** — member-pointer operators, no real-code need
  yet.
- **`new` / `delete`** — own step, ties to memory and templates.
- **`static_cast<T>(x)` and named casts** — needs `<` / `>` for
  template-id parsing, part of the templates step.

### Verdict — stress-test next

We now have control flow (if / while / for / do / switch), most
operators, references, classes with methods / ctors / dtors /
inheritance, namespaces, qualified names, casts, lookup over a scope
tree, and Ambiguous resolution. That's a credible-enough subset to
point cpplet at a real ~500-line C++ file and measure the gap.

User had said "stress-test пока рано" before step 7 and 8 landed.
With the grammar this much wider, it's the right time. Step 9 should
follow from what the stress test reveals.

## Suggested order of attack

If we want to slice the implementation into checkpoints rather than
landing everything at once:

1. **Literals + simple unary** (string/char/bool/nullptr; `!`,
   prefix `-`/`+`). No control flow yet. Quick wins, lots of new
   tests.
2. **Compound & bitwise binary ops** (`+=` family, `<<`, `>>`, `&`,
   `|`, `^`). Mechanical extension of the precedence table.
3. **Increment / decrement** prefix and postfix.
4. **Ternary** + **sizeof** + **subscript** (with `BracketGroup`).
5. **Switch / case / default / break / continue**.
6. **For / do-while**.
7. **Integration test + plan update**.

Each checkpoint can land as its own commit if we want fine-grained
history; or batch the lot if it's coming together cleanly.
