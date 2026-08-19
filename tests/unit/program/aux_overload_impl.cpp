// First TU of overload_addition (--program, #711): includes the shared
// header and ADDS ITS OWN overload of the header's inline `twice`. The
// overload's identity key (name + parameter spelling) differs, so the
// merge must keep it alongside the shared definition, not confuse the
// two. impl_val() = (int)twice(5L) = 20.
#include "aux_dedup_shared.h"

long twice(long x) { return x * 4; }

int impl_val() { return (int)twice(5L); }
