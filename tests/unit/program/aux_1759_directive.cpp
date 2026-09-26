// #1759 — TU 1 of using_directive_beats_other_tu_global: `::g` is NOT
// declared in this TU, so `g()` can only mean the directive's `a::g`.
#include "aux_1759_ns_g.h"
using namespace a;
int t1() { return g(); }
