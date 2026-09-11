// TU 1 of tests/unit/program/tu_local_member_call_two_tu (#1136).
#include "aux_tu_local_member_call_shared.h"

namespace {
struct Tok {
    int x;
    int val() { return x; }
};
}  // namespace

int side() {
    Tok t;
    t.x = 4;
    Box<Tok> b;
    b.m.x = 5;
    if (getval(t) != 4) return 60;
    if (b.run() != 50) return 61;
    if (counted(t) != 104) return 62;  // this instance's own static
    if (counted(t) != 204) return 63;
    return 4;
}
