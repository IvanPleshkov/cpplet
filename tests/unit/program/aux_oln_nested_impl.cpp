// TU 1 of program/out_of_line_nested_class (#844). This TU owns the
// out-of-line definition of the nested class the shared header only
// forward-declares, and is the only TU allowed to touch its members.
#include "aux_oln_nested_shared.h"

struct R::Ctx {
    int x;
};

int R::f(Ctx& c) { return c.x + seed; }

int tu1_via_ctx(int v) {
    R r;
    r.seed = 100;
    R::Ctx c;
    c.x = v;
    return r.f(c);
}
