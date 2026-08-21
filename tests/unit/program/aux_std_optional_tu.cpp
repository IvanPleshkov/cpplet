// #799: the other half of the pair — a TU that reaches <functional>
// (via <optional>) and therefore used to carry a second, differing
// definition of `unwrap_ref_decay`.
#include <optional>

int one() { return 1; }
