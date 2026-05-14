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
void resolve_auto_types(SymbolTable& st, Node& root);
