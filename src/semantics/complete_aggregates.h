#pragma once

class SymbolTable;
struct Node;

namespace semantics {

// C++26 reflection Tier 13 — scan the AST for
// `std::meta::define_aggregate(^^Cls, { data_member_spec(^^T, "n"), … })`
// calls and apply each one as a fold-time AST mutation:
//
//   * synth a `VarDecl{Type, NameRef}` field per spec onto the
//     target class's `ClassBody` (creating one if the class was
//     declared incomplete),
//   * graft each new Declaration into the class's
//     `introduced_scope` via [`register_declaration`], and
//   * rewrite the original `define_aggregate(...)` CallExpr to an
//     `IntegerLit 0` so downstream lowering doesn't trip over a
//     consteval-with-no-body Call.
//
// Returns true when any class was completed; the caller is then
// expected to re-run `mark_dependent_names` (and any name-binding
// passes that depend on the freshly-visible members) before
// continuing to overload resolution / lowering.
//
// Pre-conditions: `fold_reflection_operator` has run, so each
// `ReflectionExpr` carries a resolved `Declaration*`. Operand
// shapes that don't carry a Declaration (`^^int`, `^^::`) are
// handled by reading the operand subtree directly.
bool complete_aggregates(SymbolTable& st, Node& root);

}  // namespace semantics
