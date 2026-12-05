// The second TU that includes aux_tulocal_hdr.h. Its `TlT` is its own
// (a typedef-name has no linkage): the main TU's `TlT` is `int`.
#include "aux_tulocal_hdr.h"
using TlT = long long;
static_assert(sizeof(TlT) == 8);
const int* tl_inc_k() { return &TL_K; }  // THIS TU's TL_K
const int* tl_inc_i() { return &TL_I; }  // the one TL_I
int tl_inc() {
    // 3 + 4 + 6 + 7 + 8 + 10 + 12 + 11 + 8 = 69
    return TL_K + TL_C + TL_A[1] + TL_P.v + tln::TL_N + TL_I + TL_E
           + tlz::z + (int)sizeof(TlT);
}
