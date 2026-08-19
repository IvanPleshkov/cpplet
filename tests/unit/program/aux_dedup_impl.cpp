// First TU of shared_header_dedup (--program, #711): includes the same
// header as the .in TU and exercises all three shared entities.
// Returns Acc(twice(3)).bump(pick_second(1, 4)) = 6 + 4 = 10.
#include "aux_dedup_shared.h"

int from_impl() {
    Acc a(twice(3));
    return a.bump(pick_second(1, 4));
}
