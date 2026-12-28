#pragma once

#include "parser/ast.h"

class InstanceRegistry;
class SymbolTable;

// A type can hang on the value of a call that the constant folder cannot compute, `conditional_t<(g(1) < 0), int*, A>`
// where `g` has a local reference. Only the backend can: the second wave of the driver (compiler.cpp) puts the value in
// the place of the call, and asks everything again that waited for it.
namespace semantics {

// `P<5>` with `template <int N> using P = conditional_t<(g(N) > 3), A, int>;` has no call for the backend to find. Puts
// what such an id stands for, `conditional<(g(5) > 3), A, int>::type`, in its place in the program and in the instances.
void show_calls_behind_aliases(Node& root, InstanceRegistry& registry, SymbolTable& st);

// Does `type` hang on such a call? What an alias in it names is a guess then, and no class may be made of it.
bool type_hangs_on_a_call(const Node& type, SymbolTable& st);

// Is there a value to compute from constants among the template arguments written in `type`, or in what an alias
// template or a member type in it stands for: `D<A::l + B::l>` behind `Mul<D<1>, D<3>>`? That a type is asked about,
// `conditional_t<random_access_iterator<I>, A, B>`, is none: the answer can change while the classes are completed.
bool shows_a_computed_value(const Node& type, int hops = 0);

}  // namespace semantics
