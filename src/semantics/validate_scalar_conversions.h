#pragma once

#include <string>

struct Node;
struct Scope;
class Diagnostics;
class SymbolTable;

// What initialises or is assigned to an object of a scalar type has to convert to it ([conv],
// [over.match.conv]): `int n = p;` for a pointer p, `int* p = 5;`, `int** q = pp;` for a `const int**`,
// `E e = 1;` for an enumeration, `void* p = lambda;` and `long n = m;` for a class without a conversion
// function took the bytes they found. A cast is judged for an object of a class, where it needs such a
// function too, and a `static_cast` by its own rules ([expr.static.cast]).
// And what a reference is bound to has to be of its type, of a class derived from it, or convert to it
// ([dcl.init.ref]/5): `V<long>& r = v;` for a `V<int>` read one object as another.
//
// Asked behind the lowering, whose refusals say more, where it had none, by the owner of the question, `can_construct_type`
// (overload.h), and one-sided as it is. Read is the code outside of templates: cpplet makes more
// bodies of instances than are used.
void validate_scalar_conversions(SymbolTable& st, Diagnostics& diag, const Node& root);

// What is wrong with the reference that `var` declares, in an instance too; empty when it may bind.
std::string reference_binds_nothing(const Node& var, SymbolTable& st, const Scope* scope, Diagnostics& diag);
