// TU 1 of the D7 conflict measurement (dups.md item 7): the same alias
// NAME for a DIFFERENT type than TU 2 gives it.  Ill-formed C++ (ODR),
// and neither dedup diagnoses it (#1194): merge_program's Opaque bucket
// "never diagnoses a mismatch" by construction, and scope_builder's
// #1024 structural check `break`s out and keeps the second Declaration.
#include "aux_d7_alias_shared.h"

using QT = int;

int tu1_size() {
    Box<QT> b;
    b.v = 0;
    return static_cast<int>(sizeof(QT));
}
