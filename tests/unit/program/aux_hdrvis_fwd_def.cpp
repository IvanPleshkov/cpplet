// TU 2 of class_defined_after_forward_decl_in_other_tu: the first TU to
// hold the definition of HvFwdTab, so the merger keeps this copy and drops
// the main TU's.
#include "aux_hdrvis_fwd_tab.h"
int hv_fwd_other() { HvFwdTab t; return t.get(HvFwdInner{}); }
