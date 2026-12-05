// #1734 r2 — the non-main TU of the c_linkage_defaults_two_tu pair:
// `q` declared in `other` with default 1, defined in `impl` (one
// function with api::q, [dcl.link]/6).
namespace other { extern "C" int q(int x = 1); }
namespace impl { extern "C" int q(int x) { return x; } }
int use_other() { return other::q(); }
