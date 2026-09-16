// TU 1 of tests/unit/program/anon_ns_alias_same_class_name.in (#1325):
// the unnamed-namespace class has the SAME name in both TUs (`SA`), and
// so does the alias (`L`) — #1459 family.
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
