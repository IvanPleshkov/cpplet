// TU 1 of the D7 conflict measurement (dups.md item 7): the same alias
// NAME for a DIFFERENT type than TU 2 gives it. Valid C++: a typedef-name
// has no linkage, so each TU's `QT` is its own (see
// alias_conflicting_types_two_tu.in).
#include "aux_d7_alias_shared.h"

using QT = int;

int tu1_size() {
    Box<QT> b;
    b.v = 0;
    if (sizeof(b.v) != 4) return 0;  // this TU's Box<QT> is Box<int>
    return static_cast<int>(sizeof(QT));
}
