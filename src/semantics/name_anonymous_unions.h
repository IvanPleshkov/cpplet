#pragma once

struct Node;
class SymbolTable;

// [class.union.anon]/1-2: `union { int i; float f; };` in a block or a namespace is
// an object whose members are named as if they were variables of that scope. The
// pass gives the union and the object names,
//
//     union __anon_union_K { int i; float f; };
//     __anon_union_K __anon_union_object_K;
//
// (the second with the `static` that was written), and turns each `i` into
// `__anon_union_object_K.i`. It asks what a name is of nobody but
// `mark_dependent_names`, so it runs right behind that pass. The anonymous
// unions of a class are the class's own members and stay as they are.
void name_anonymous_unions(SymbolTable& st, Node& root);
