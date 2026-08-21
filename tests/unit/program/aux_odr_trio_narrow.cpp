// #800 aux TU: takes `Sample` from the shared header, exactly as the
// `.in` TUs of the odr_conflict_once / dedup_identical_trio pairs do.
// Its copy of the class must dedup against theirs and never be the
// second report of the one conflict with aux_odr_trio_wide.cpp.
#include "aux_odr_trio_shared.h"

int narrow_probe() {
    Sample s;
    s.a = 3;
    return sample_sum(s);
}
