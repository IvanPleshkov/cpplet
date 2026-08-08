#pragma once

struct Node;
class SymbolTable;
class Diagnostics;

// Void-misuse semantic validation (#261). Walks the AST after
// build_scopes and rejects the two shapes the standard forbids but
// cpplet used to accept silently:
//
//   - `return <expr>;` inside a function whose declared return type is
//     `void` ([stmt.return]/2). Only fires when `<expr>` is provably
//     NOT void-typed — a literal, a reference to a variable, or a call
//     to a function with a concrete non-void return type. `return
//     g();` where `g()` is itself void, `return (void)x;` and every
//     dependent/unresolvable shape stay silent.
//
//   - initializing a variable from a void-typed call
//     (`int y = f();` with `void f()`), [dcl.init].
//
// The pass is deliberately one-sided: it never guesses. Anything it
// cannot resolve to a concrete non-template declaration is left alone,
// so a false positive requires a genuinely ill-formed program.
void validate_void_usage(SymbolTable& st, Diagnostics& diag, Node& root);
