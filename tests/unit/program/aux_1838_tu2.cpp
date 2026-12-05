// #1838 — TU 2 of linkage_block_header_one_tu_only: the same headers,
// included at namespace scope with no linkage-specification block.
#include "aux_1838_ct.h"
#include "aux_1838_cxx.h"

int tu2(CT t) { return t.a + t.b; }
int tu2x(CX x) { return x.c * 2; }
