// #1738 — shared by both TUs of empty_unnamed_enum_two_tu. Every unnamed
// tag written HERE is one declaration in both TUs, so it must spell the
// same in each (a class member's type is part of the class's ODR
// definition); the two .cpp files' own unnamed tags must stay distinct.
#ifndef AUX_1738_EMPTY_ENUM_H
#define AUX_1738_EMPTY_ENUM_H
typedef enum : short {} Shared1738;
struct Holder1738 { enum : char {} m; int v; };
static enum : char {} hs1738;
struct Outer1738 { struct { int a; int b; } in; int c; };
int take_shared(Shared1738 e);
int tu2_sizes();
int tu2_holder(Holder1738 h);
int tu2_outer(Outer1738 o);
int tu2_anon_struct();
#endif
