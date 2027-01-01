#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "semantics/declaration.h"
#include "semantics/ref_binding.h"

struct Node;
struct Scope;
class SymbolTable;

// Is the expression `e` of a requirement ill-formed because of the types of its operands
// ([expr.prim.req.simple], [temp.deduct.general]/8)? Read are the operators, built in and
// declared, but for `!`, `,` and most of `=`; subscripts, `? :`, casts, `T()`, `T(x)` and `T{x}`,
// `new`, `delete`, `throw`, `x.m` and `x->m`. The operands themselves are not judged, and a
// call is not, but for an argument of type `void`. One-sided: `false` is "valid or not known". `definition_point`: as in
// `operator_candidates` (overload.h). `access_scope`: the place whose access counts, `scope` when null.
// `waits` is set when the answer needs a class that has just been asked for.
bool operands_provably_refused(const Node& e, SymbolTable& st, const Scope* scope, const Scope* access_scope,
                               const Node* definition_point, bool& waits);

// The operands of the operator in `e` have the types `types`. Where no operator function takes them, a class
// among them is converted by its conversion function for the built-in operator ([over.match.oper]/3.3, /7):
// its type becomes the one that the function yields, `T&` for a reference. False, and nothing is changed,
// where there is no class, where the functions yield several types, and where something is not known.
bool converted_for_built_in_operator(const Node& e, const std::vector<std::unique_ptr<Node>*>& types, SymbolTable& st,
                                     const Scope* scope);

// The parameter types of the built-in candidates of the operator expression `e` ([over.built]), one list for each, for
// operands of the types `types`: a candidate for the promoted types of what the operands are, or what their conversion
// functions give; there are more, which can only add a tie. None: they are not known.
std::optional<std::vector<std::vector<std::unique_ptr<Node>>>> built_in_candidate_types(
    const Node& e, const std::vector<std::unique_ptr<Node>>& types, SymbolTable& st, const Scope* scope);

// The conditional `e`, one operand or both of which are of a class and are converted by a conversion function: to the
// object that the function gives ([expr.cond]/4.1, /4.2), to the type of the other operand (/4.3), or for the best
// built-in candidate (/6, [over.built]). The conversion is written as a `NamedCast` without a keyword. Null where no
// function converts one, where a class is made of the operand, and where something is not known.
std::unique_ptr<Node> conditional_with_converted_operands(const Node& e, SymbolTable& st, const Scope* scope);
// Its category; `Unknown` where that is null.
refbind::Category category_of_converted_conditional(const Node& e, SymbolTable& st, const Scope* scope);

// Is `e` no expression on its own because it names functions of which none is chosen, `f` or `&f`
// with several, or a member function that is not called?
bool names_no_one_function(const Node& e, SymbolTable& st, const Scope* scope);

// Do two member functions of one name agree in the parameters and in the qualifiers of `*this`
// ([class.virtual]/2)? True also where a type is not read.
bool may_override(const Node& by, const Scope* scope, const Node& virtual_fn, const Scope* virtual_scope,
                  SymbolTable& st);

// Is `type` a class, or an instance of a class template, that is declared and nowhere defined?
bool type_is_only_declared(const Node& type, SymbolTable& st, const Scope* scope);

namespace semantics {
// Defined in intrinsics.cpp ([class.abstract], [class.virtual]).
bool class_is_abstract(const Declaration& cls, SymbolTable& st, bool& waits);
bool class_is_polymorphic(const Declaration& cls, SymbolTable& st, bool& waits);
// A base or a member has no default constructor to be called ([class.default.ctor]/2.4).
bool class_lacks_default_init(const Node& type, SymbolTable& st, const Scope* scope, bool& waits);
// The same of a part of `cls` that a constructor inherited from its base `initialized` does not initialize.
bool class_lacks_default_init(const Declaration& cls, const Declaration& initialized, SymbolTable& st, bool& waits);
// Why `T x;` and `new T` are ill-formed: a const object is left without a value ([dcl.init.general]/8),
// or a class has no default constructor, or a deleted one ([class.default.ctor]/2; one that is private
// is not judged). Null where that is not proved. `const_rule` false: `const` is ignored, as in `new T()`.
// An array and not a `const char*`, because it is compared by its address: each file may have its own copy of a literal.
inline constexpr char kNoDefaultConstructor[] = "default-initialization of a class without a default constructor";
inline constexpr char kDeletedDefaultConstructor[] = "default-initialization calls a deleted default constructor";
const char* default_initialization_error(const Node& type, bool const_rule, SymbolTable& st, const Scope* scope);
}  // namespace semantics
