// #1734 — TU 2 of c_linkage_decl_and_def_other_namespace: the ONE
// definition of the C-linkage function, in a different namespace from
// the declaration TU 1 calls through ([dcl.link]/6).
namespace impl {
extern "C" int c1734_get(int x) { return x + 40; }
}
