# C2 Contracts — phased plan

C++26's runtime-checked function-precondition / -postcondition
machinery ([P2900R14](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2025/p2900r14.pdf),
adopted into C++26 at the March 2026 Croydon meeting; rationale
in [P2899R1](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2025/p2899r1.pdf)).
Roadmap entry **C2**. M-tier in size: small parser surface,
medium semantic threading, small library shim. No codegen impact.

The mechanism comes in three syntactic pieces:

- **`pre(cond)`** — function-level precondition. Attached to
  the function declarator after the parameter list. Evaluated at
  function entry; on `false`, invokes the violation handler.
- **`post(cond)`** / **`post(r: cond)`** — postcondition. Same
  attachment point. The optional `r:` binds the function's
  return value as a name visible inside `cond`. Evaluated
  immediately before every return / fall-through.
- **`contract_assert(cond);`** — function-body statement. The
  runtime cousin of `static_assert`: same `if (!cond) violation`
  shape, but evaluated whenever the statement is reached.

Each contract carries an **evaluation semantic**:

| Enumerator | Behavior |
|------------|----------|
| `ignore` | Skip evaluation entirely. |
| `observe` | Evaluate; on failure, call the handler; continue execution. |
| `enforce` | Evaluate; on failure, call the handler; terminate. |
| `quick_enforce` | Evaluate; on failure, terminate (no handler call). |

Semantic selection is **implementation-defined**; the standard
does not mandate a default. cpplet v1 ships `enforce`.

**Keyword vs. context-sensitive identifier:**

- `contract_assert` — a **true keyword** added by C++26 (P2900
  reserves it). Cannot collide with user names.
- `pre`, `post` — **context-sensitive identifiers**, recognised
  only after the parameter list of a function declarator. Code
  that uses `pre` / `post` as variable names keeps working.

## Why cpplet is well-placed

- **Attributes already flow into `Declaration::annotations`.** The
  `[[…]]` C++11-style attribute syntax was the original contracts
  spelling (pre-P2900); cpplet's attribute pipeline ([scope_builder
  attribute handling](../src/semantics/scope_builder.cpp)) is a
  template for hoisting `pre`/`post`/`assert` onto Declarations.
  P2900 moved to bare-keyword syntax, but the AST-hoist mechanism
  carries over directly.
- **`static_assert` is the analogue.** C14 wired
  `ConstantEvaluator::evaluate_to_string` and message-expression handling;
  C2's `contract_assert` is the same shape (evaluate cond at
  runtime, format the violation). The IR path for `static_assert`
  is the model.
- **Return-stmt scope-exit machinery from C11 already walks every
  exit path.** C11 added the `lower_return` classifier (forbid
  returning ref-to-temp). The same site is where we inject `post`
  checks before the return value is committed.
- **No codegen needed.** Contracts are runtime semantics expressed
  in IR; the existing tree-interp executes them as ordinary
  conditional branches.

The new pieces are:

- Parser surface for `pre(...)`, `post(name: cond)`, and the
  `contract_assert(cond)` statement (in `expr-stmt` position).
- An AST `ContractClause` node with kind + result-name + cond.
- A synthetic scope for `post(r: ...)` so `r` resolves to the
  function's return value.
- IR emission of `if (!cond) __cpp_contract_violation(...)` at
  function entry (`pre`) and at every `return` / fall-through
  (`post`).
- A tiny `std/contracts` header with `contract_violation`,
  `assertion_kind`, `evaluation_semantic`, and a default handler
  that aborts.

## Prerequisite — `-fcontracts=` flag (deferred)

The standard says the evaluation semantic is implementation-defined
and may differ per assertion. For v1 cpplet ships single-mode:
**`enforce`** is the default and the only option. A future
`-fcontracts=ignore|observe|enforce|quick-enforce` is a one-line
extension once the IR-lowering branch becomes a switch on a
TU-level config field. Tracked in the **Deferred** section.

## Phase breakdown

| | Phase | Surface | Notes |
|--|-------|---------|-------|
| ✅ | P1 | Parser — `pre`/`post`/`contract_assert` grammar | New AST node kinds; absorb on func-decl trailer and as stmt. **Done.** |
| ✅ | P2 | Scope-builder — hoist clauses, register `post(r: …)` | Per-clause result-name scope; mirrors how lambda param scope is built. **Done** — `Declaration::contract_clauses` mirrors source clauses; `Declaration::contract_post_scope` carries a synthetic Block-kind scope chained off the function scope that hosts the `r` Declaration so the cond resolves through the existing resolver pass without further work. |
| ✅ | P3 | Semantics — type-check + mark_dependent_names | No new code needed: clauses are regular Expr children, scope-builder placed them in the correct lookup window in P2, and the existing `mark_dependent_names` / resolver walk picks them up. Type-checking the cond against `bool` happens implicitly in IR-lowering where the value flows into `if (!cond) ...`. |
| ✅ | P4 | IR lowering — emit checks at entry / before each return | **Done.** New `IrKind::ContractCheck` (children: cond; payload: kind tag 0/1/2 + source spelling). `lower_bodies` prepends `pre` checks before any user statement and appends `post` checks at the body tail for void-returning functions (fall-through coverage). [`wrap_return_with_post_checks`](../src/ir/lower_stmt.cpp) wraps every explicit `IrKind::Return`: captures the return value into a synthetic `Function::contract_result_local` (`__post_result`), maps `r`'s scope-builder Declaration to that local via `var_map_` before lowering the cond, emits one ContractCheck per `post` clause in source order, then commits the Return. Tree-interp's `IrKind::ContractCheck` handler evaluates the cond and calls `fail()` with a `[P2900]`-tagged diagnostic on `false` — single-mode `enforce` for v1. |
| ✅ | P5 | Library — `std/contracts` header | **Done.** New [`std/contracts`](../std/contracts) carries `assertion_kind` (1 = pre, 2 = post, 3 = assert), `evaluation_semantic`, `detection_mode`, the non-copyable `contract_violation` class with all P2900R14 accessors (`comment()`, `kind()`, `semantic()`, `detection()`, `location()` returning `std::source_location`, `is_terminating()`, `evaluation_exception()` returning `std::exception_ptr`), and `invoke_default_contract_violation_handler` that prints to stderr via `__cpplet_write_stderr` then `std::abort()`s for terminating semantics. Wired end-to-end with P7 below. |
| ✅ | P6 | Tests + roadmap entry | **Done.** 7 tree_interp goldens — `contract_pre_pass`/`_fail`, `contract_post_pass`/`_fail`, `contract_post_void` (fall-through case for void returns), `contract_assert_pass`/`_fail` — plus [`contract_clauses.in`](../tests/unit/parser/contract_clauses.in) for the AST shape. Roadmap entry C2 marked ✅. |
| ✅ | P7 | Handler indirection — make `<contracts>` non-decorative | **Done.** Tree-interp's `ContractCheck` looks up `std::contracts::__cpp_contracts_invoke` on every failing predicate and dispatches through it. User code can override `__cpp_contracts_invoke` before including `<contracts>` to intercept violations. |
| ✅ | P8 | `-fcontracts=` CLI flag + TU-level semantic | **Done.** `ContractsSemantic` enum in [`compile_options.h`](../src/compile_options.h); `Compiler::set_contracts_semantic` threads onto `Module::contracts_semantic`. Tree-interp's `ContractCheck` consults it: `ignore` skips the predicate, `observe` evaluates + handler + continues, `enforce` (default) evaluates + handler + terminates, `quick_enforce` evaluates + terminates without the handler. The selector flows into `__cpp_contracts_invoke` as `semantic_tag`. Test: [`contract_semantic_ignore.in`](../tests/unit/tree_interp/contract_semantic_ignore.in). |
| ✅ | P9 | Clean termination via `__cpplet_terminate` intrinsic | **Done.** New `__cpplet_terminate` intrinsic raises a host-side `TerminateRequested` that `TreeInterpBackend::evaluate` catches and surfaces as `std::runtime_error("")`. `Compiler::execute` sees the empty `what()` and skips the "cpplet:" line. The `<contracts>` default handler now calls `std::__cpplet_terminate()` instead of `std::abort()` so the noexcept envelope holds — single-line clean diagnostic. |
| ✅ | P10 | `evaluation_exception` detection mode | **Done.** `ContractCheck` wraps `rvalue(cond)` in a host try/catch; a caught throw routes through the handler with `detection_tag = 2` (`evaluation_exception`). v1 doesn't capture the in-flight exception into `evaluation_exception_` (field stays default-constructed). Test: [`contract_eval_exception.in`](../tests/unit/tree_interp/contract_eval_exception.in). |
| ✅ | P11 | Source file path in `contract_violation::location()` | **Done.** `Module::source_file_path` threaded from the compiler driver; tree-interp materialises a C-string per violation and hands it to `__cpp_contracts_invoke` as the `file` arg. Accessible via `v.location().file_name()`. |
| ✅ | P12 | Predicate source text in `comment()` | **Done.** New [`Lowerer::render_contract_predicate`](../src/ir/lower_stmt.cpp) walks the cond AST and emits a C++-source-shaped string for the common Expr shapes (literals, names, member access, binary / unary / call / subscript / paren). Cached on `ContractCheck::text` via `SymbolTable::intern`. Deeply-nested shapes fall back to `<predicate>`. |

### P1 status

Landed. New AST kinds [`ContractAssertStmt`](../src/parser/ast.h) and
[`ContractClause`](../src/parser/ast.h) with the documented child
layout (clause carries 1 or 2 children — Expr cond, optional NameRef
result-name prefix). `contract_assert` was already a keyword token;
new rule [`contract_assert_stmt.cpp`](../src/parser/rules/contract_assert_stmt.cpp)
wires it into both `kw_decl_rules` (for skeleton walk) and the spike
dispatcher. Clause absorption lives in two helpers in
[`rule_helpers.h`](../src/parser/rule_helpers.h):
`scan_contract_clauses` (pure peek — used during try_match's prefix
walk) and `take_contract_clauses` (mutates `parent`, called only
once func_def/func_decl has committed to its match). Splitting the
two avoids the nullopt-unsafe mutation bug where a sibling rule like
`func_decl` would absorb clauses and then return nullopt because of
a missing `;`, leaving permanent tombstones for the eventual
`func_def` attempt to trip over. v1 also recognises the post-fold
`CallExpr(NameRef pre|post, ArgList(Expr))` shape — the func-call
rule normally folds `name(cond)` before the decl trailer sees it.
Test: [`contract_clauses.in`](../tests/unit/parser/contract_clauses.in)
locks the FuncDef + FuncDecl + ContractAssertStmt AST shape.

## Phase-by-phase plan

### P1 — Parser

New AST node kinds in [`src/parser/ast.h`](../src/parser/ast.h):

```
NodeKind::ContractClauseList   // attached to FuncDecl / FuncDef
NodeKind::ContractClause       // child: cond Expr; optional result-name
                               // text + kind (Pre/Post/Assert)
```

Three insertion points in the grammar:

1. **`pre(expr)` / `post(expr)` / `post(name: expr)` after the
   parameter list** of a function declarator. Existing modifiers
   that occupy this slot: `const`, `noexcept`, `override`,
   `final`, attribute lists. New rule (`make_contract_clause_rule`)
   sits alongside [`qualified_type_const`](../src/parser/rules/qualified_type_const.cpp),
   etc.
2. **`contract_assert(expr);` as a statement** — a new rule next
   to [`static_assert_decl`](../src/parser/rules/static_assert_decl.cpp).
   Same `keyword '(' expr ')' ;` shape; the result is a
   `ContractAssertStmt` node (or a `ContractClause` of kind
   `Assert` wrapped in a Block-level slot).
3. **`post(name: expr)` result-name parsing.** The `name:` prefix
   is unambiguous because `expr` can't start with `identifier ':'`
   without crossing the `?:` ternary's longer-match. Lift it
   inside the `(` `)` pair before handing the body off to the
   expression parser.

`pre`, `post`, `contract_assert` are not real keywords in P2900
(they're context-sensitive identifiers — `int pre = 1;` must
keep working). The rule fires only when the identifier is
followed by `(` AND the parent is a function-declarator slot
(for `pre/post`) or a statement slot (for `contract_assert`).
Pattern: same recognition trick as `final` / `override`.

Gating: `-std=c++26` (once the flag lands). Pre-26 these
identifiers stay as ordinary names.

### P2 — Scope-builder

In [`src/semantics/scope_builder.cpp`](../src/semantics/scope_builder.cpp),
for each `FuncDef` / `FuncDecl` carrying a `ContractClauseList`:

- Mirror each `ContractClause` onto the `Declaration` via a new
  field `std::vector<const Node*> contract_clauses;` (parallel to
  `annotations`).
- For every `post(r: cond)`, register `r` as a `Declaration` of
  `DeclKind::Variable` in a fresh `Scope` whose parent is the
  function's body scope. Type is set to the function's return
  type. The post's cond expression resolves inside this scope.

Tricky case: `auto`-return functions. The result type isn't
known until return-type-deduction runs. v1 skips this — `post`
on a placeholder-return-type function emits a diagnostic
"`post(r: …)` on a deduced-return function is not yet supported".

### P3 — Semantics

`mark_dependent_names` already walks every expression in a
function body. Threading contract clause conditions through it:

- In `mark_dependent_names`, after handling the body, iterate
  `decl->contract_clauses` and recurse into each `cond`.
- The `r` NameRef inside a `post(r: ...)` resolves via the
  synthetic scope built in P2. Resolution shape: identical to
  resolving a parameter — `resolved_decl` points at the `r`
  Declaration; the IR-lower step then loads the function's
  return-value slot through it.
- `contract_assert(...)`'s cond is just an expression in body
  position — already handled by the existing body walk.

Concept / type-checking: cond must be contextually convertible
to `bool`. `static_assert` already exercises this path through
`ConstantEvaluator::evaluate_expr` → `value_to_bool`. We reuse the same
coercion logic at IR-lower time rather than building a new
type-check pass.

### P4 — IR lowering

Three injection points:

**(a) `pre` at function entry.**
[`src/ir/lower_bodies.cpp`](../src/ir/lower_bodies.cpp) emits the
function's IR Block. After parameter bindings, before the first
user statement: for each `pre(cond)` clause on the Declaration,
emit:

```
if (! cond) __cpp_contract_violation_pre("<spelling>",
                                          "<file>", <line>);
```

**(b) `post` before each return / fall-through.**
[`lower_return`](../src/ir/lower_stmt.cpp) already runs at every
`return` for C11. Extension: before the existing return-value
classifier, evaluate every `post(cond)` clause in source order.
For `post(r: cond)`, bind a synthetic local `r` to a deep-copy
of the return expression first, evaluate the cond against it,
then commit the return.

Fall-through (void-returning function reaching the closing
brace): the lowerer already inserts an implicit `return;` at
end-of-block — same injection point applies.

**(c) `contract_assert` as a statement.**
A new IR kind isn't needed — `IrKind::If` + a Call to the
violation handler is enough. The statement-lowerer rewrites
`ContractAssertStmt(cond)` to:

```
if (! cond) __cpp_contract_violation_assert("<spelling>",
                                              "<file>", <line>);
```

The handler invocation for v1 is `enforce` semantics only:
print the violation and call `std::abort()`. Future semantic
modes are a runtime switch on the TU-level config.

### P5 — Library

New header [`std/contracts`](../std/contracts) tracking the
P2900R14 wording:

```cpp
namespace std::contracts {

enum class assertion_kind : int {
    pre    = 1,
    post   = 2,
    assert = 3,   // collides namelessly with <cassert>'s `assert`
                  // macro at unqualified-id position only; the
                  // qualified form `std::contracts::assertion_kind::assert`
                  // works because macros don't expand inside
                  // qualified-ids past the leading scope.
};

enum class evaluation_semantic : int {
    ignore        = 1,
    observe       = 2,
    enforce       = 3,
    quick_enforce = 4,
};

enum class detection_mode : int {
    predicate_false      = 1,
    evaluation_exception = 2,
};

class contract_violation {
public:
    contract_violation(const contract_violation&) = delete;
    contract_violation& operator=(const contract_violation&) = delete;

    const char* comment() const noexcept;
    assertion_kind kind() const noexcept;
    evaluation_semantic semantic() const noexcept;
    detection_mode detection() const noexcept;
    bool is_terminating() const noexcept;
    source_location location() const noexcept;
    exception_ptr evaluation_exception() const noexcept;
};

void invoke_default_contract_violation_handler(
    const contract_violation&);

}  // namespace std::contracts
```

Notes:

- The standard uses **`location()` returning `std::source_location`**,
  not separate `file()` / `line()` accessors.
- `evaluation_exception()` returns the in-flight `exception_ptr`
  when the predicate itself threw (otherwise null). cpplet's
  v1 short-circuits this path — predicates that throw inherit
  the host throw semantics; the handler sees `nullptr`.
- v1's emitted IR calls
  `__cpp_contract_violation_{pre,post,assert}` intrinsics directly
  (taking primitive `const char*` / `int` args). The full
  `contract_violation` object + user-replaceable handler
  (`std::contracts::invoke_default_contract_violation_handler`) is
  wired in P7 to keep the initial cut narrow.

### P6 — Tests

Under `tests/unit/tree_interp/`:

- `contract_pre_pass.in` — `pre(x > 0)` holds → function runs.
- `contract_pre_fail.in` — `pre(x > 0)` violated → abort with
  the expected stderr text (exit code 1, message goldened).
- `contract_post_pass.in` — `post(r: r > 0)` holds.
- `contract_post_fail.in` — `post(r: r > 0)` violated.
- `contract_assert_pass.in` / `contract_assert_fail.in` — body
  statement, both paths.
- `contract_multiple.in` — multiple `pre`s / multiple `post`s on
  one function; left-to-right evaluation; first-violation wins.

Parser-side: `tests/unit/parser/contract_clauses.in` locks the
AST shape (one declaration with each clause type).

## P7 — Handler indirection (landed)

When `<contracts>` is in scope, IR ContractCheck routes every
failing predicate through `std::contracts::__cpp_contracts_invoke(int
kind, const char* comment, const char* file, int line)`. The default
body (inline in `<contracts>`) builds a `contract_violation` object,
fills it in, and calls `invoke_default_contract_violation_handler(v)`
— which prints to stderr via the same `__cpplet_write_stderr`
intrinsic `<iostream>` uses, then `std::abort()`s.

The interpreter's [`IrKind::ContractCheck`](../src/backends/cps_interp/cps_interp.cpp)
handler walks `module_->functions` once to find `__cpp_contracts_invoke`;
on hit, materialises NUL-terminated byte buffers (pinned on the
Process-shared `heap` so the pointers survive the call) and dispatches
through a nested `Machine` (`finish_contract`). On miss (TU didn't
include the header), the existing P4 `fail()` fallback fires.

**User replacement.** Defining
`std::contracts::__cpp_contracts_invoke` in the user's TU **before**
including `<contracts>` shadows the inline default (first-definition
wins). The override receives every violation and chooses whether to
abort or continue. Test: [`contract_handler_override.in`](../tests/unit/tree_interp/contract_handler_override.in)
proves a no-op override lets execution flow past a violated `pre`.

**Why a primitive-args entry point** (rather than the P2900-spec
shape with a `contract_violation_handler` typedef and a
`set_contract_violation_handler` setter): cpplet's resolver currently
fails to look up a function-pointer argument when the param's typedef
sits inside a nested namespace (`std::contracts::handler_t`). The
slick C++26 design works in single-namespace toy code but not under
`std::contracts::`. Primitive args sidestep the bug entirely while
delivering equivalent expressivity (shadow the entry point instead of
registering a function pointer). The `set_handler` API stays
deferred.

## Blockers — all fixed

Originally I listed three "real" blockers preventing the ✅. All
turned out to be either *underlying compiler bugs* (which we
fixed in the parser / tree-interp, with payoff well beyond
contracts) or *already-working* (mis-attributed to C2):

1. **Runtime-registered handler API (`set_contract_violation_handler`).**
   The original block was that `std::contracts::set_handler(my_handler)`
   wouldn't compile — the resolver couldn't find `my_handler` when
   passed as a function-pointer argument across nested namespaces.
   Root cause: a parser bug in
   [`qualified_type_const`](../src/parser/rules/qualified_type_const.cpp)
   that mis-parsed `const N::S::T` when N::S was already folded into
   a `QualifiedName`. Fix: extend the existing "defer when followed
   by `::`" guard to cover `QualifiedName` nodes (it was only
   covering raw `NameRef`). One-line conceptual fix, two tests in
   std unlocked by it. Plus two follow-on tree-interp bugs surfaced
   along the way: `Function*` payload equality (`fp == nullptr` was
   raising a non-pointer compare diagnostic) and indirect-call
   reference-arg binding (call_args read the static `callee->params`
   instead of the function-pointer's type, so `void(*)(const S&)`
   indirect calls passed class refs by value).

2. **`post(r: …)` on auto-deduced-return functions.**
   This actually worked all along. cpplet's return-type deduction
   runs before scope-builder processes the contract clauses, so `r`
   resolves correctly even when used to call methods on a struct
   result. Test [`contract_post_auto_return.in`](../tests/unit/tree_interp/contract_post_auto_return.in)
   locks it.

3. **Constexpr-time contract violations.** Per P2900R14, violations
   during constant evaluation make the evaluation non-constant.
   cpplet's `evaluate_static_asserts` already caught the
   contract-violation exception; the diagnostic just read
   "static_assert could not be evaluated: tree-interp: contract
   violation: …" rather than the spec's "non-constant" framing.
   Fixed by detecting the contract-violation prefix in the catch
   handler and reformatting as "static_assert: condition is not a
   constant expression — …". Test [`contract_constexpr_nonconst.in`](../tests/unit/tree_interp/contract_constexpr_nonconst.in).

## Cosmetic gaps (truly small, not blockers)

- **`exception_ptr` capture in `contract_violation::evaluation_exception_`.**
  The detection mode is correctly reported as `evaluation_exception`,
  but the in-flight exception object itself isn't materialised into
  the violation's `evaluation_exception_` field — it stays default-
  constructed. Requires the host runtime's catch block to capture
  the value through `std::current_exception()`-equivalent, which
  cpplet's exception model doesn't expose yet.
- **`assert` macro / `assertion_kind::assert` interaction.** The
  enumerator spelling matches the standard but collides with
  `<cassert>`'s macro at unqualified-id position. v1 leaves this
  to user code (qualified spelling or `#undef assert`).

## Sequencing inside C2

P1 → P2 → P3 → P4 → P5 → P6 — strict order. Each phase produces a
buildable state with the prior phases' tests still green. The
parser surface is the riskiest (existing identifier names are
context-sensitive); land it behind the standard flag with no
semantic effect first, confirm zero regression, then turn on the
semantics.

## References

- [P2900R14 (Contracts for C++)](https://wg21.link/P2900)
- [P3100 (Undefined-behavior tightening for contracts)](https://wg21.link/P3100)
- cpplet analogues:
  - [reflection.md](reflection.md) — phased-tracker template
  - [`src/parser/rules/static_assert_decl.cpp`](../src/parser/rules/static_assert_decl.cpp) — C14 / P2741 (closest sibling)
  - [`src/ir/constexpr_eval.cpp`](../src/ir/constexpr_eval.cpp) — `evaluate_to_string`
  - [`src/ir/lower_stmt.cpp`](../src/ir/lower_stmt.cpp) — C11's `lower_return` site for `post` injection
