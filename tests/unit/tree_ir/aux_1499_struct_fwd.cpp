// #1499 item 1 — TU 2 of class_and_struct_fwd_two_tu_one_ir_class:
// forward-declares the class with `struct`, TU 1 with `class`.
struct X;
struct X { int v; };
int f(X* p) { return p->v; }
