#pragma once

struct Node;
class SymbolTable;

// AST pass — desugars tuple-like `auto [a, b] = expr;` into the
// canonical `auto __sb_K = expr; auto& a = get<0>(__sb_K);
// auto& b = get<1>(__sb_K);` form, per [dcl.struct.bind]/4.1.
//
// Detection: the rewrite fires when ordinary lookup of
// `std::tuple_size` from the binding's enclosing scope finds a
// primary template whose specialisation list contains a spec
// matching the init's inferred type. Aggregate / array sources
// fall through unchanged — the lowerer handles them via its
// FieldAccess / Subscript paths.
//
// Why this lives between `bind_capture_types` and
// `mark_dependent_names`: the synthesised VarDecls / NameRefs need
// to participate in normal name resolution + auto deduction, so
// the rewrite must land before those passes run.
//
// The pass keeps the binding's existing `Declaration` objects
// (registered by `register_structured_binding`) and re-points each
// to its new VarDecl. A fresh Declaration is registered for the
// hidden `__sb_K` local. Bindings stay in the enclosing block's
// scope — the rewrite splices statements at parent level rather
// than wrapping in a new Block.
void desugar_tuple_like_bindings(SymbolTable& st, Node& root);
