#pragma once

struct Node;
class SymbolTable;

// [dcl.enum]/5 — before the closing brace of its enumeration an enumerator has
// the underlying type where that is fixed, else the type of its value; the
// enumeration's type is for the names behind the brace. The Declaration of an
// enumerator says only the latter, so a name `a` of an earlier enumerator of
// the same list becomes `static_cast<T>(a)` where its type shows: in the
// operand of `decltype` / `sizeof` and in an argument of a call. Everywhere
// else in the list only the value counts, which `enumerator_value` folds with
// the right type.
//
// Runs once over the tree when the names are bound: an instance copies the
// casts, whose `T` is substituted.
void type_listed_enumerators(SymbolTable& st, Node& root);
