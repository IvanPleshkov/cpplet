// TU 1 of tests/unit/program/anon_ns_alias_named_class_same_name.in (#1325):
// an unnamed-namespace alias `L` to a TU-LOCAL NAMED class, the alias
// spelled exactly like TU 2's.
namespace {
struct SA { int get(int x) { return x + 1; } };
using L = SA;
}
template <class F>
struct Box {
    F f;
    int run(int x) { return f.get(x); }
};
int run_a(int x) { Box<L> b; return b.run(x); }
