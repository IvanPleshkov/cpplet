// TU 1 of tests/unit/program/anon_ns_closure_alias_same_name.in (#1312).
// Its unnamed-namespace alias is deliberately named `L`, exactly like
// TU 2's: the unnamed namespaces of every TU share ONE Scope, so both
// `L`s land in one bucket and the IR lowerer's alias chase used to take
// whichever was registered FIRST — this one.
template <class F>
struct Box {
    F f;
    int run(int x) { return f(x); }
};

namespace {
using L = decltype([](int x) { return x + 1; });
}  // namespace

int fromA() {
    Box<L> b{};
    return b.run(41);
}
