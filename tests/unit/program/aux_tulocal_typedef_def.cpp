// Defines the header class's member through the header's typedef-name —
// THIS TU's `TlTd`, not the first TU's own one.
#include "aux_tulocal_typedef.h"
int TlTd::g() { return v + 1; }
int tl_td_def() {
    TlTd t{3};
    return t.g();  // 4
}
