// TU 1 of tests/unit/program/anon_ns_closure_alias_three_tu.in (#1312).
template <class F>
struct Box {
    F f;
    int run(int x) { return f(x); }
};

namespace {
using L = decltype([](int x) { return x + 1; });
// A DIFFERENTLY spelled alias in the same shared unnamed-namespace
// bucket: the control half, which already worked.
using LOnly1 = decltype([](int x) { return x + 11; });
}  // namespace

int fromTu1() {
    Box<L> b{};
    return b.run(41);
}

int onlyTu1() {
    Box<LOnly1> b{};
    return b.run(31);
}
