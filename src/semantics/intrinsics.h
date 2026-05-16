#pragma once

#include "parser/ast.h"

#include <string_view>

class SymbolTable;

namespace semantics {

// Walk the AST and fold every recognised compiler intrinsic call to a
// literal (BoolLit / IntegerLit / StringLit / FloatLit) or simpler
// AST shape. Intrinsics are name-mangled with `__is_*`, `__has_*`,
// `__builtin_*`, `__underlying_type`, `__make_integer_seq` — the
// full surface required by `<type_traits>`, `<utility>`, `<memory>`,
// `<source_location>`, `<coroutine>`, etc. (tracked in
// plan/intrinsics.md).
//
// Run AFTER `mark_dependent_names` so type-argument NameRefs already
// carry `resolved_decl`, and BEFORE `fold_template_arg_constants` so
// the folded literal flows into NTTP slots (e.g.
// `bool_constant<__is_enum(T)>` becomes `bool_constant<true>`).
//
// `file_name` powers `__builtin_FILE()`; the walker tracks the
// enclosing FuncDef's name for `__builtin_FUNCTION()`. Both strings
// are interned via SymbolTable so the synthesised StringLit's `text`
// view stays valid for the AST's lifetime.
//
// Intrinsics with dependent arguments are left untouched — they will
// be re-attempted after substitution via the post-instantiate pass.
void fold_intrinsics(Node& root, SymbolTable& st,
                     std::string_view file_name = {});

// Single-call entry point: try to fold a CallExpr if its callee names
// a known intrinsic. `enclosing_function_name` powers
// `__builtin_FUNCTION()`; empty when called outside any function.
NodePtr try_fold_intrinsic_call(const Node& call_expr, SymbolTable& st,
                                  std::string_view file_name = {},
                                  std::string_view enclosing_function_name = {});

}  // namespace semantics
