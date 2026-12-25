#pragma once

#include <vector>

#include "semantics/declaration.h"

struct Node;
struct Scope;
class SymbolTable;

// Is the expression `e` of a requirement ill-formed because of the types of its operands
// ([expr.prim.req.simple], [temp.deduct.general]/8)? Read are the operators, built in and
// declared, but for `!`, `,` and most of `=`; subscripts, `? :`, casts, `T()`, `T(x)` and `T{x}`,
// `new`, `delete`, `throw`, `x.m` and `x->m`. The operands themselves are not judged, and a
// call is not. One-sided: `false` is "valid or not known". `definition_point`: as in
// `operator_candidates` (overload.h). `waits` is set when the answer needs a class that has
// just been asked for.
bool operands_provably_refused(const Node& e, SymbolTable& st, const Scope* scope,
                               const Node* definition_point, bool& waits);

// Is `e` no expression on its own because it names functions of which none is chosen, `f` or `&f`
// with several, or a member function that is not called?
bool names_no_one_function(const Node& e, SymbolTable& st, const Scope* scope);

// Is `type` a class, or an instance of a class template, that is declared and nowhere defined?
bool type_is_only_declared(const Node& type, SymbolTable& st, const Scope* scope);

namespace semantics {
// Defined in intrinsics.cpp ([class.abstract], [class.virtual]).
bool class_is_abstract(const Declaration& cls);
bool class_is_polymorphic(const Declaration& cls);
// A base or a member has no default constructor to be called ([class.default.ctor]/2.4).
bool class_lacks_default_init(const Node& type, SymbolTable& st, const Scope* scope, bool& waits);
}  // namespace semantics
