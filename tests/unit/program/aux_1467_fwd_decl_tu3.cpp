#include "aux_1467_fwd_decl_shared.h"

int read_node(FwdNode& n) { return n.n; }
int read_box(FwdBox<int>& b) { return b.v; }
int read_kind(FwdBase& b) { return b.kind(); }
