#include "aux_aliases_of_two_unnamed_classes.h"
namespace { struct Tok { double pad = 1; int y[3] = {3, 4, 5}; static constexpr int kind = 2; int first() const { return y[2]; } }; using Alias = Tok; }
struct OuterB { using Alias = Tok; };
int other() { Vec<Alias> v; return v.first(); }
int other_outer() { Vec<OuterB::Alias> v; return v.first() + v.kind(); }
int* other_once() { return &once; }
