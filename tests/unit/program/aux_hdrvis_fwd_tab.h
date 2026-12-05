// The definition of HvFwdTab: its member names HvFwdInner, which only
// this header (through aux_hdrvis_fwd_inner.h) declares.
#pragma once
#include "aux_hdrvis_fwd_inner.h"
class HvFwdTab {
public:
    int get(HvFwdInner i) { return i.v + 1; }
};
