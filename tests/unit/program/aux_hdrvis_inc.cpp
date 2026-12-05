// The second TU that includes aux_hdrvis_hdr.h: its copy of every header
// entity is either kept or dropped by the merger, and must stay visible
// here either way.
#include "aux_hdrvis_hdr.h"
int hv_inc() {
    HvS s;
    return HV_GREEN + hv_f() + hv_v + s.x + (int)sizeof(HvT) + hv_h(1)
           + hvn::hv_q() + hv_tf(1) + hv_ext();  // 4+3+3+3+1+3+3+3+7 = 30
}
