# Parser — base design and first step

This directory is the parser's counterpart to [`docs/lexer.md`](../lexer.md).
Unlike the lexer, where the standard prescribes phases 1-9 and we just
mapped them, the parser doesn't have such a recipe. We're building a
non-traditional design — see Section "Model" below — so the documents here
are exploratory before they're prescriptive.

This file (`base.md`) captures: the model we're committing to, the first
step (a validating spike), and the open questions the spike should answer.
Subsequent files in this directory will cover the resulting design once the
spike is in.

---

## Model — tree rewriting with first-class ambiguity

We are **not** building a recursive-descent parser. Our model:

1. **Every token is a tree node.** The initial "syntax tree" is a flat
   sequence of token-nodes (single-rooted under a placeholder root).
2. **Parsing = iterated rewriting.** A library of *rewrite rules* runs to
   a fixed point. Each rule matches a local pattern in the tree and
   replaces it with a higher-level node.
3. **Ambiguity is data.** When two rules could fire at the same locus, or
   when a single locus has multiple plausible structural readings, the
   conflict is recorded as an explicit `Ambiguous { alt1, alt2, ... }`
   node. Later rules — including semantic-level rules — collapse the
   ambiguity once they have enough context.
4. **Termination conditions are explicit.** The driver stops when (a)
   every node has reached a "final" shape, or (b) an iteration applied
   zero rules. The latter is the parser's "I couldn't make progress"
   signal — a syntax-error report site.

This is the same shape Scott McPeak's [Elsa](https://scottmcpeak.com/elkhound/)
uses for C++: parse → forest with ambiguity nodes → type checker
disambiguates. We differ in how the forest is *built*: Elsa uses GLR
(table-driven shift/reduce), we use term-rewriting (declarative local
rules). The resulting tree shape is similar; the construction differs.

**Why this model:**
- Ambiguities are local in real C++ code (McPeak section 5.5 — "Ambiguities
  tend to be local, non-interacting phenomena"). Combinatorial blowup that
  one might fear from naive fixpoint iteration doesn't happen in practice.
- Our existing codebase already has a multi-pass style (preprocessor's
  defined-then-has_include-then-expand passes; phase-5's escape resolution
  followed by phase-6 concat). Rewrite-rules fit that idiom.
- Each rule is independently testable and adjustable. There is no central
  state machine to break.
- Adding a new C++ construct = adding rules. The cost is incremental and
  contained per feature, which matches our project's growth pattern.
- Disambiguation by name lookup, by structural pattern, or by parent
  context can all be expressed as different categories of rule. The
  framework is uniform.

**Why not classic recursive descent:**
- C++ ambiguities (`T(x);`, `a<b>c`, declarator-vs-expression) require
  either tentative parsing with rollback, or intertwined symbol lookup
  during the parse. Both work but spread complexity across many functions.
- Adding C++ features incrementally to a recursive-descent parser pulls
  in changes across many call sites because the parse-order is fixed.
- We are an academic-quality project, not a "must beat clang" project.
  We can afford the cleaner separation that a tree-rewriting approach
  provides, even if it costs constant factors in raw speed.

---

## Step 1 — validating spike

Before committing the full design, we build the smallest meaningful
parser that exercises the model end-to-end. The goal isn't coverage —
it's to **find out whether the model actually works in our hands**.

### Scope of the spike

Inputs the spike must handle correctly:

```cpp
int x = 42;
```

```cpp
int f(int y) {
    return y;
}
```

That's it. No control flow, no classes, no templates, no operators
beyond `=`, no type aliases, no name lookup. Just two well-formed
top-level forms.

Inputs the spike must reject with a useful diagnostic (any reasonable
"could not finish parsing" will do for now):

```cpp
int = 42;          // missing name
int f(int y { }    // missing ')'
```

### Architecture sketch (subject to change after the spike)

- `src/parser/ast.h` — sealed set of node types for the spike:
  `TokenNode`, `BuiltinType`, `NameRef`, `IntegerLit`, `VarDecl`,
  `FuncDef`, `ParamDecl`, `Block`, `ReturnStmt`, `ExprStmt`,
  `Ambiguous`. Variant-based, consistent with our token/`std::variant`
  style.
- `src/parser/rule.h` — a `Rule` is a C++ function with signature
  roughly `optional<NodePtr> match(span<Node*> window)` returning the
  replacement node (or `nullopt`). Rules expose their *fan-in* (how
  many adjacent children they consume).
- `src/parser/driver.cpp` — iterates rules over the tree until a
  fixpoint. Simple to start: linear scan of children per iteration,
  apply first matching rule, repeat. No worklist optimisation yet.
- `src/parser/parser.cpp` — glue: takes `vector<Token>` from the
  lexer, wraps each in a `TokenNode`, runs the driver, returns the
  resulting tree.
- `Compiler::dump_ast()` entry point with `--dump-ast` flag, prints
  the tree in S-expression form for golden tests.

### Rule set for the spike (≈10 rules)

Each line is one rule's English description; actual implementation
will be concrete C++ functions. The point is to demonstrate the *shape*
of the system, not to be exhaustive.

1. `Keyword(Int)` → `BuiltinType(int)`
2. `IntegerLiteral` (token) → `IntegerLit` (expr)
3. `Identifier` (token) → `NameRef` (potential name)
4. `BuiltinType NameRef Punct(=) Expr Punct(;)` → `VarDecl`
5. `BuiltinType NameRef Punct(()` … `Punct())` `Block` → `FuncDef`
6. Inside paren-list: `BuiltinType NameRef` → `ParamDecl`
7. `Punct({) Stmt* Punct(})` → `Block`
8. `Keyword(Return) Expr Punct(;)` → `ReturnStmt`
9. Inside `Block`: bare `Expr Punct(;)` → `ExprStmt` (won't fire for our
   spike inputs but documents the pattern)
10. `NameRef` in expression position → `Expr` (lift, so rule 4 sees an
    expr where it expects one)

### Exit criteria

The spike "passes" when **all** of the following hold:

1. Two well-formed inputs above produce a single-rooted, ambiguity-free
   AST that matches a hand-written expected S-expression.
2. The two malformed inputs cause the driver to halt mid-iteration with
   un-rewritten low-level nodes still present, and a diagnostic is emitted
   (precision optional at this stage; "could not parse near `int = 42`"
   is fine).
3. Iteration converges in O(input-length) passes for the well-formed
   cases. (We measure this; if it's noticeably worse, that's a flag.)
4. We have a clear written opinion on each open question in the next
   section, based on hands-on experience.

If any criterion is violated for non-trivial reasons, we **revisit the
model**, not just the implementation. The spike is meant to fail loud
if our hypothesis is wrong.

---

## Open questions the spike must answer

These are decisions we are **not making in advance** of the spike,
because the spike is precisely how we form opinions on them.

**Q1. Rule API ergonomics.** Are rules C++ free functions taking a
slice of children and returning an optional replacement? Or member
functions on a `Rule` class? Or a small DSL? Pick after writing 10 by
hand and seeing which is least painful.

**Q2. AST node representation.** `std::variant<...>` of node structs is
the default candidate (matches our token model). Polymorphic class
hierarchy is the alternative. Decide after seeing what visitor-style
traversal looks like for both.

**Q3. Tree mutability and node ownership.** Arena per parse? Per
translation unit? Shared `unique_ptr`? `vector<NodePtr> children`?
Important because later passes will keep references into the tree.

**Q4. Driver strategy.** Naive "scan and rewrite" each iteration is
O(N×R) per pass. Probably acceptable for the spike. Worklist-based
incremental driver can wait until we measure pain.

**Q5. Termination guarantee — proven or empirical?** Easiest to prove
when every successful rule strictly increases "node level" (sum of
node-kind ranks). Do all our spike rules obey that? Check after
writing them.

**Q6. Position information.** Each new node aggregates its children's
source range. Verify the resulting nodes have correct
`{file, start_line, start_col, end_line, end_col}` for diagnostics.

**Q7. Diagnostic format on stuck-iteration.** "Couldn't parse near
X" — what exactly do we point at? The leftmost remaining un-rewritten
node? The whole un-rewritten span? Decide by trying both on malformed
inputs.

**Q8. Test format.** Golden S-expression dump is the obvious choice
(matches our existing `--dump-*` test infrastructure). Hand-write 2-3
expected ASTs to see if the format is readable.

---

## What is explicitly NOT in step 1

To avoid scope creep, the following are off the table for the spike
and get their own future docs. The `plan/…` filenames below are
spike-era placeholders from the retired `plan/` tree; where the doc
actually got written, today's path is given instead, and everything
still outstanding is tracked in GitHub issues:

- Symbol table, name lookup, scope handling —
  [`docs/semantics/step6-name-lookup.md`](../semantics/step6-name-lookup.md)
  and [`docs/maps/scope-lookup.md`](../maps/scope-lookup.md)
- Real ambiguity resolution (none of our spike inputs are ambiguous) —
  `plan/parser/ambiguities.md` (never written; the ambiguity-as-data
  model is described under "Model" above)
- Self-host scope audit (what subset of C++ our own code uses) —
  `plan/parser/selfhost-scope.md` (never written)
- Control flow (`if`/`while`/`for`) — later layer
- Classes, structs, member access — later layer
- Templates — much later layer
- Error recovery beyond "halt and print remainder" —
  `plan/parser/recovery.md` (never written; the parser still emits
  only the two fatals described in the project guide)
- Memory ownership for tokens / interner / SourceManager — separate doc
- Whether to expose pre-final ASTs (e.g., for refactoring tools)

We will *only* come back to add these after the spike confirms the
fundamental model is workable.

---

## Done-criteria summary for step 1

Step 1 is done when:
- [x] `src/parser/` directory exists with the spike implementation.
- [x] `--dump-ast` flag works for the two well-formed inputs.
- [x] Two golden `.expected` files for those inputs pass.
- [x] Negative-case goldens confirm recognizable stuck-iteration shape
      (loose `TokenPunct`/`TokenKw` nodes still in the tree, driver
      halts cleanly).
- [x] Writeup below answering Q1-Q8 with concrete opinions, not
      promises.
- [x] Decision recorded: **continue with this model**.

---

## Spike results — Q1-Q8 answers

**Q1. Rule API ergonomics.** Decision: C++ free function with signature
`RuleResult(Node& parent, std::size_t start)` returning
`{consumed, NodePtr}`. Painless for 10 rules; each is 4-15 lines and
reads like the production it implements. **Verdict:** no DSL needed yet.

**Q2. AST representation.** Decision: a single `Node` struct with a
`NodeKind` enum and a small per-kind payload bag (`keyword_id`,
`punct_id`, `text`, `int_value`). **Verdict:** `std::variant<...>` of
per-kind structs would have been more typed but added visitor
boilerplate without a payoff at this scale.

**Q3. Tree mutability and node ownership.** Decision:
`vector<unique_ptr<Node>>` children, root owned by the parser entry
point. Rules `std::move()` children as they consume them. **Verdict:**
adequate for the spike. Arena allocator is a future concern (when AST
lives longer than the compile step or sub-tree sharing matters).

**Q4. Driver strategy.** Decision: naïve "post-order DFS, scan children
left-to-right, retry on success". Spike converges in a handful of passes
on toy inputs. **Verdict:** good enough; worklist optimisation
postponed until measured pain.

**Q5. Termination guarantee.** **Discovered the hard way:** the initial
spike non-terminated! `rule_func_def` matched its own first three
children (`BuiltinType NameRef ParenGroup Block`) recursively because
post-order traversal applies rules **inside** the freshly built
`FuncDef`. Fix: every combiner rule must have an explicit **parent
kind guard** (`if (p.kind != NodeKind::Root) return {}`). For VarDecl:
Root or Block. For FuncDef: Root only. ParamDecl: ParenGroup.
ReturnStmt: Block.

This is exactly McPeak's section-5.3 observation that
declarator-vs-expression disambiguates by structural context. We adopt
**"parent-context is part of every rule's pattern"** as a hard rule.

Termination then follows from: every successful rewrite strictly
increases the depth of the affected subtree (a token gets wrapped,
never unwrapped). Combined with parent guards (so no rule re-applies
to its own output), the system has a finite measure to shrink against.

**Q6. Position information.** Each new node copies `start_loc` from
its leftmost child and `end_loc` from its rightmost child. Verified by
eye. Will become load-bearing when parser diagnostics point at nodes.

**Q7. Diagnostic format on stuck-iteration.** **Deferred.** The spike
halts cleanly with loose `TokenPunct`/`TokenKw` nodes visible in the
tree (see `tests/unit/parser/error_missing_name.expected`). The error
is the *shape* of the tree; we need a separate pass that walks the
final AST, locates the leftmost remaining low-level node, and emits
"could not parse near X". Logged for next step.

**Q8. Test format.** S-expression with 2-space indent works well.
Easy to write expected files by hand, easy to diff, easy to extend.
Sticking with it.

### Surprises and lessons

- **Driver output ballooned to 95 MB** when the FuncDef rule
  non-terminated. The safety cap (`kSafetyCap = 10000`) absolutely
  saved us. Lesson: cap iteration count and *report hitting the cap
  as a fatal bug*, not just a silent stop (currently silent — logged).
- **Ambiguity didn't come up at this scope.** The two spike inputs
  have no syntactic ambiguity, so we haven't built or exercised the
  `Ambiguous` node. That is the **next test we owe ourselves** before
  claiming the promised model. Concrete first ambiguity test target:
  `a < b > (c);` (template-id call vs comparison chain).

### Verdict — continue with this model

The spike worked, rules are local and inspectable, test infrastructure
plugged in cleanly, and the non-termination bug taught us something
concrete and fixable. **Next file** planned at the time: self-host
scope audit (`selfhost-scope.md`) to size the rest of the work, plus
follow-up addressing the ambiguity test and the parser-diagnostic
pass identified above.

---

## Future direction — hybrid skeleton

The rule-rewriting model has scaled to all of C++26 and reached its
performance floor through the optimisations documented in
[`../roadmap.md`](../roadmap.md). The remaining architectural risk —
that the rule-rewriting design is **uniquely cpplet's** and might not
scale to industrial-grade perf — is addressed by a **hybrid
skeleton + rule-rewriting** approach validated by pilot.

See [`hybrid-parser.md`](hybrid-parser.md) for the full design. Short
version: a hand-written recursive-descent walks the unambiguous
top-level structure and delegates to the **existing rule logic**
(extracted as `*_logic::try_match` functions) for shape recognition.
Ambiguous fragments still route through the rule-engine. No code
duplication between the two paths.

Pilot has extracted 12 heavy rules with average +7% line overhead,
zero test regressions, wall-clock neutral. Skeleton spine itself is
not yet built — pending a concrete trigger (self-host wall, IDE
intent, or a C++27 fix that requires parse-time declaration-context
awareness).
