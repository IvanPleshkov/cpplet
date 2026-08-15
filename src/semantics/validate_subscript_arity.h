#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// #706 — a multi-index subscript (`a[i, j]`) on a builtin array.
//
// C++23 removed the comma-expression reading of `a[i, j]` (P1161) and
// turned the comma inside `[ ]` into an argument separator (P2128), so a
// two-index subscript only means something for a class with a matching
// `operator[]`. On a builtin array it is ill-formed; before this pass the
// parser folded it into a 2-index SubscriptExpr that `lower_subscript_expr`
// could not lower, and the program died at RUN time with
// "expression kind not yet supported: Placeholder".
//
// One-sided like every other `validate_*` pass: it fires only when the
// base is a bare identifier that ordinary lookup pins to exactly one
// non-dependent variable/parameter whose WRITTEN type is an array.
// Aliases to array types, dependent bases, member/array-of-array
// expressions and anything with a user-defined `operator[]` are left
// alone. SILENCE IS NOT VALIDITY.
void validate_subscript_arity(SymbolTable& st, Diagnostics& diag, Node& root);
