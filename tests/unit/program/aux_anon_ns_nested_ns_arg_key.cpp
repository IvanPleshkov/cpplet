// TU 1 of program/anon_ns_nested_ns_arg_key (#1026 round 2, gap 1). A
// NAMED namespace nested inside an unnamed one: `inner` is re-opened by
// every TU into ONE merged scope (scope_builder.cpp), yet everything in
// it is TU-local by [namespace.unnamed]/1. #798 tagged only the
// IMMEDIATE members of the unnamed namespace, so `inner::Tok` carried no
// tag at all and both TUs keyed one `Vec<inner::Tok>`.
#include "aux_anon_ns_targ_shared.h"

namespace {
namespace inner {
struct Tok {
    int a;
    int b;
    int c;
};
}  // namespace inner
}  // namespace

int side() {
    Vec<inner::Tok> v;
    v.d[0].a = 1;
    v.d[0].c = 7;
    return v[0].c;
}
