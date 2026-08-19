# Self-interpretation recon — first honest map (F5, 2026-08-19)

Goal: measure the gap between cpplet's front end and cpplet's OWN
sources. Five small-to-medium TUs spanning subsystems were fed to the
compiler with the real include paths:

```
./cpplet --dump-<stage> -I std -I src <tu>.cpp
```

pushed through the dump stages in pipeline order (`--dump-ast` →
`--dump-symbols` → `--dump-resolved-ast` → `--dump-tree-ir`), recording
the FIRST failure per TU. Because silence is not validity, "exit 0" was
additionally audited two ways: the TU's own functions in the tree-ir
dump were scanned for `Placeholder` nodes (whole-dump counts are
useless — a trivial `#include <vector>` baseline already carries 322
Placeholders of std/ background noise), and symbol dumps were
spot-checked for declarations registered under the wrong kind.

## The 5-TU table

| TU | lines | verdict | first failure | issue |
|---|---|---|---|---|
| src/lexer/string_literal_concatenator.cpp | 159 | **clean through tree-ir** | none found: all dumps exit 0, own functions Placeholder-free | — |
| src/preprocessor/expression_evaluator.cpp | 722 | **lowering gap (silent)** | `if (const std::string_view tail = lexeme.substr(i); !is_integer_suffix(tail))` (line 670, `parse_pp_number`) lowers to 6 Placeholders — dumps exit 0, `--execute` would trap | [#714](https://github.com/IvanPleshkov/cpplet/issues/714) |
| src/parser/rules/paren_expr.cpp | 30 | **parse error (diagnosed)** | `void stamp_tu_order(Node& root);` (ast.h:724) misparses as a VarDecl initialized with `(Node & root)`; `validate_undeclared_names` flags `root`, exit 1 | [#713](https://github.com/IvanPleshkov/cpplet/issues/713) |
| src/semantics/validate_subscript_arity.cpp | 90 | **parse error (SILENT)** | same ast.h:724 misparse, undiagnosed in this stream: `--dump-symbols` exits 0 but registers `(Decl Variable stamp_tu_order)` — a function living in the symbol table as a variable | [#713](https://github.com/IvanPleshkov/cpplet/issues/713) |
| src/ir/constexpr_eval.cpp | 87 | **lowering gap (silent)** | `if (auto text = backend.evaluate_to_string(*sa.message_expr))` (line 55, `evaluate_static_asserts`) lowers to 2 Placeholders | [#714](https://github.com/IvanPleshkov/cpplet/issues/714) |

No TU was blocked by a missing system header — std/ resolved every
include of all five TUs (their std surface: `<cstdint>`, `<utility>`,
`<string>`, `<string_view>`, `<vector>`, `<variant>`, `<exception>`,
`<cstddef>`, `<memory>`, `<optional>` via the project headers).

## The two root causes

1. **#713 — parse:** a bodyless namespace-scope function declaration
   whose single parameter is a NAMED ref/ptr declarator (`void f(Node&
   root);`, `void f(Node* root);`) parses as a variable `f` initialized
   with the paren-expression `(Node & root)`. Three-line repro, no
   includes. With a body the same signature parses fine. The diagnostic
   is stream-dependent (#712-style: only paren_expr.cpp's stream fired
   it) but the misparse is universal — **every TU that includes
   parser/ast.h carries a corrupted symbol table today**, since ast.h
   declares `stamp_tu_order(Node& root)` at namespace scope. Same
   ambiguity family as the fixed #230/#533 expression-statement
   misparse, in declaration position.

2. **#714 — IR lowering:** `if` with a declaration — both the C++17
   init-statement `if (init; cond)` and the C++03 condition-declaration
   `if (auto x = f())` — parses and resolves CORRECTLY, then
   `Lowerer::lower_if` (lower_stmt.cpp:571) treats `children[0]` as the
   condition expression unconditionally and emits Placeholders (in the
   init-statement form the then/else children also shift into the wrong
   slots). Five-line repros. All dump modes exit 0; only `--execute`
   traps. Both idioms are pervasive in src/ (the recon hit them in 2 of
   5 TUs), so #714 is likely the single highest-leverage blocker this
   recon found.

## Method notes for the next sweep

- `--dump-symbols` exit 0 means little: audit the TU's OWN functions in
  `--dump-tree-ir` for Placeholders (awk over `(Function <name>` spans)
  and diff against the ~322-Placeholder std/ baseline noise floor.
- Symbol-kind spot checks catch what diagnostics miss (the #713 silent
  variant was found by grepping the symbol dump for a known function
  name and finding it filed as a Variable).
- Cost is low: ~1s per TU per dump stage at current std/ scale. A
  full-src/ sweep (~200 TUs × 4 stages) is a ~15-minute batch job once
  #713/#714 stop dominating every stream.
