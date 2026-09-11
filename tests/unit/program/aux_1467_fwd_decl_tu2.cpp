#include "aux_1467_fwd_decl_shared.h"

void bump_node(FwdNode& n) { n.n += 10; }
void bump_box(FwdBox<int>& b) { b.v += 10; }

struct Derived : FwdBase {
    int kind() { return 2; }
};

FwdBase* make_derived() { return new Derived(); }
