#pragma once

struct Node;
class SymbolTable;

// AST pass — [dcl.fct.def.general]/8: in a function body `__func__` is a
// `static const char[]` that holds the function's name. Every use becomes a
// string literal of that text, which has the same type and value category;
// `__FUNCTION__` is the GNU spelling. The text is the unqualified name, as
// g++ and clang++ give it: `f` for `n::S::f<int>`, `~S`, `operator+`, and
// `operator()` for a lambda.
//
// Runs before `lower_lambdas`: a lambda is still a LambdaExpr there. A use
// outside every function body stays an undeclared name.
void replace_predefined_function_names(SymbolTable& st, Node& root);
