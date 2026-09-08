// TU 2 of tests/unit/program/anon_ns_closure_alias_three_tu.in (#1312):
// a THIRD `L` in the shared unnamed-namespace bucket, so the fix is
// tested past "take the second one" as well as past "take the first".
template <class F>
struct Box {
    F f;
    int run(int x) { return f(x); }
};

namespace {
using L = decltype([](int x) { return x + 3; });
}  // namespace

int fromTu2() {
    Box<L> b{};
    return b.run(39);
}
