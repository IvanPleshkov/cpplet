// TU 2 of the #1498 two-TU test: a FILE-SCOPE namespace alias with the
// same NAME the primary TU declares inside its unnamed namespace. Under
// `--program` the global scope is shared, so this declaration sits in
// the global bucket the primary TU's lookups also walk — and #798 makes
// it invisible to them. The primary's own alias must still be found.
namespace deep {
struct Cell { int v; };
Cell twice(int x);
}  // namespace deep

namespace cell = deep;

int aux_use() { return cell::twice(10).v; }
