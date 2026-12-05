// Never includes aux_hdrvis_hdr.h: none of its names is declared here, so
// every unqualified name below must find THIS TU's own entity — the
// header's shared copy is another TU's declaration ([basic.lookup]/1).
namespace { enum { HV_RED = 9 }; }
namespace { int hv_f() { return 9; } }
static int hv_v = 9;
namespace { struct HvS { int x = 9; }; }
namespace { typedef long HvT; }
namespace { int hv_h(long) { return 9; } }   // header's hv_h(int) would win
int hv_q() { return 9; }
namespace hvn { int hv_own_q() { return hv_q(); } }  // ::hv_q, not hvn::hv_q
namespace { int hv_tf(long) { return 9; } }  // header's hv_tf<int> would win
// [basic.link]: the header's `int hv_ext();` names THIS function.
int hv_ext() { return 7; }
int hv_own() {
    HvS s;
    int r = 0;
    if (HV_RED != 9) r += 1;
    if (hv_f() != 9) r += 2;
    if (hv_v != 9) r += 4;
    if (s.x != 9) r += 8;
    if (sizeof(HvT) != sizeof(long)) r += 16;
    if (hv_h(1) != 9) r += 32;
    if (hvn::hv_own_q() != 9) r += 64;
    if (hv_tf(1) != 9) r += 128;
    return r;
}
