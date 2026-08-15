#pragma once

struct Node;
class SymbolTable;

// M5 (narrow): infer `auto` types from initializers and rewrite the
// type slots in place. Runs after overload resolution so call sites
// have their `resolved_decl` populated and `infer_type` can see
// through `CallExpr` shapes.
//
// Two cases handled:
//   - VarDecl whose type slot is `BuiltinType auto` and that has an
//     initializer: type slot is replaced with `infer_type(init)`.
//   - FuncDef whose return-type slot is `BuiltinType auto`: scans
//     the body for the first `ReturnStmt` with an operand and infers
//     from that, then replaces the return-type slot.
//
// Single-pass top-down — chains of `auto` decls where one
// initializer references another work as long as the referenced
// decl appears earlier in source order. Mutually recursive `auto`
// would require fixed-point iteration; deferred until a real case
// asks for it.
// Both walks return the number of declarations they actually deduced
// this pass (#577) — the CB-200 residual loop counts that as progress
// in its break condition, or a round whose ONLY signal was an
// auto-deduction stopped the fixpoint one round early. A deduced slot
// no longer contains an auto anchor, so the count is monotone and
// cannot keep the loop alive spuriously.
int resolve_auto_types(SymbolTable& st, Node& root);

// CB-63 — same auto-deduction walk, plus a second pass over every
// instance tree in the registry. Required for `auto`-typed locals
// inside template-function instances: the substituted instance
// bodies live in the registry, not in the root AST that
// `resolve_auto_types` walks, so a `template<class It> void g(It,
// It) { auto n = b - a; f(first, n - n, n - 1); }` instance kept
// `n` untyped — every downstream call-site deduction through `n`
// rejected its candidates and the call lowered to "call target
// unresolved". Mirrors the `mark_dependent_names_with_instances`
// pattern that already exists for the same reason.
class InstanceRegistry;
int resolve_auto_types_with_instances(SymbolTable& st, Node& root,
                                       InstanceRegistry& registry);
