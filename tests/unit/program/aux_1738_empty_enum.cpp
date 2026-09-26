// #1738 — the second TU of empty_unnamed_enum_two_tu. Its first EMPTY
// unnamed enum used to spell `__anon_enum_0` exactly like the first TU's,
// and the merge filed the two as one type with two underlying types; its
// first unnamed struct likewise shared `__anon_class_0` with the first
// TU's.
#include "aux_1738_empty_enum.h"
#include "aux_1738_empty_enum.h"

struct { char c; } s2;
enum : char {} ev2;
enum : long long {} ev3;

int take_shared(Shared1738 e) { return static_cast<int>(e) + 40; }

int tu2_sizes() {
    return static_cast<int>(sizeof(ev2)) * 100
        + static_cast<int>(sizeof(ev3));
}

int tu2_holder(Holder1738 h) {
    return h.v + static_cast<int>(sizeof(h.m)) + static_cast<int>(sizeof(hs1738));
}

int tu2_outer(Outer1738 o) { return o.in.a + o.in.b + o.c; }

int tu2_anon_struct() {
    s2.c = 7;
    return static_cast<int>(sizeof(s2)) * 10 + s2.c;
}
