// #800 aux TU: a second consumer of the shared header, so the
// dedup_identical_trio pair has THREE TUs spelling `Sample` identically
// — the merge must stay silent and drop the repeats, in either order.
#include "aux_odr_trio_shared.h"

int user_probe() {
    Sample s;
    s.a = 4;
    return sample_sum(s) * 10;
}
