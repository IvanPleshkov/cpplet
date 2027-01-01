#pragma once
// The decl-specifiers of a declaration stand in any order
// ([dcl.spec.general]/1): `int static x;`, `struct S {} constexpr s;`,
// `T inline f();`. The rules know them in front of the type, so a storage
// class, `constexpr`, `inline`, `friend`, `typedef`, … behind one is moved
// there while the program is still a flat list of tokens. So is one behind a
// cv-qualifier (`const static int n;`), and the words of a type that a
// cv-qualifier splits (`unsigned const long n;`) are put together. An attribute
// of the layout or an `alignas` goes to the front as well (`int v alignas(8);`).
//
// Runs after `angle::mark_angle_roles`: in `B<int> static b;` the `<` of the
// type is known by its mark.

#include "parser/ast.h"

#include <vector>

void order_decl_specifiers(std::vector<NodePtr>& tokens);
