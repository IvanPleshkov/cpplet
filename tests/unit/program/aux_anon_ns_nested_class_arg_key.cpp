// TU 1 of program/anon_ns_nested_class_arg_key (#1026 round 2, gap 2).
// `Tok` is nested in a TU-local CLASS, so its own Declaration carries no
// `tu_local_index` — it lives in `Outer`'s per-TU class scope, where the
// #798 visibility filter has nothing to separate. The KEY still must,
// or both TUs' `Vec<Outer::Tok>` collapse into one instance.
#include "aux_anon_ns_targ_shared.h"

namespace {
struct Outer {
    struct Tok {
        int a;
        int b;
        int c;
    };
};
}  // namespace

int side() {
    Vec<Outer::Tok> v;
    v.d[0].a = 1;
    v.d[0].c = 7;
    return v[0].c;
}
