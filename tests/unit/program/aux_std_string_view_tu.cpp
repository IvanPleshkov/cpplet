// #799: a TU whose deepest std/ reach is <type_traits> (via
// <string_view> → <string>), i.e. it sees the unwrap_reference family
// but never <functional>. Paired with a <optional> TU (which does
// reach <functional>), the two used to collide at the link merge with
// `redefinition of 'unwrap_ref_decay'` in one argv order only.
#include <string_view>

int one() { return 1; }
