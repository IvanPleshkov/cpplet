#pragma once
// The decl-specifiers of a declaration stand in any order
// ([dcl.spec.general]/1): `int static x;`, `struct S {} constexpr s;`,
// `T inline f();`. The rules know them in front of the type, so a storage
// class, `constexpr`, `inline`, `friend`, `typedef`, … behind one is moved
// there while the program is still a flat list of tokens.
//
// Runs after `angle::mark_angle_roles`: in `B<int> static b;` the `<` of the
// type is known by its mark.

#include "parser/ast.h"

#include <vector>

void order_decl_specifiers(std::vector<NodePtr>& tokens);
