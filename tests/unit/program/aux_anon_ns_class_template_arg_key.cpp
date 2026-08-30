// First TU of program/anon_ns_class_template_arg_key (#1026). Its
// unnamed namespace declares `Tok` with a DIFFERENT layout from the
// .in TU's same-named unnamed-namespace `Tok`, and both TUs use
// `Vec<Tok>`. [namespace.unnamed] makes each `Tok` TU-local, so the two
// `Vec<Tok>` instances are distinct types; #989 qualifies a class
// ARGUMENT's key with its enclosing NAMED namespaces only, so before
// the fix an unnamed namespace contributed nothing and the two
// instances collided on the single key `Vec<Tok>` — the second TU's
// member access then hit `member is not a data field`.
#include "aux_anon_ns_targ_shared.h"

namespace {
struct Tok {
    const char* payload;
    int kind;
};
}  // namespace

static int g(Vec<Tok>& v) { return v[0].kind; }

int side() {
    Vec<Tok> v;
    v.d[0].payload = "x";
    v.d[0].kind = 3;
    return g(v);
}
