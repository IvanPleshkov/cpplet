// First TU of program/namespace_alias_per_tu (#798). A namespace alias
// is a declaration of the TU that writes it — `fs` here names `ta` in
// THIS TU only. Merged into one scope tree, this alias used to be
// visible to every other TU: `fs::` then resolved in TUs that never
// declared it (which also made their genuine "undeclared identifier"
// diagnostics disappear), and a TU with its own `fs` could bind to this
// one's target instead.
namespace ta {
int val() { return 11; }
}

namespace fs = ta;

int tu1_alias_result() { return fs::val(); }
