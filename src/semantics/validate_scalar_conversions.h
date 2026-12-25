#pragma once

struct Node;
class Diagnostics;
class SymbolTable;

// What initialises or is assigned to an object of a scalar type has to convert to it ([conv],
// [over.match.conv]): `int n = p;` for a pointer p, `int* p = 5;`, `E e = 1;` for an enumeration
// and `long n = m;` for a class without a conversion function took the bytes they found. A cast
// is judged for an object of a class, where it needs such a function too.
//
// Asked behind the lowering, whose refusals say more, where it had none, by the owner of the question, `can_construct_type`
// (overload.h), and one-sided as it is. Read is the code outside of templates: cpplet makes more
// bodies of instances than are used.
void validate_scalar_conversions(SymbolTable& st, Diagnostics& diag, const Node& root);
