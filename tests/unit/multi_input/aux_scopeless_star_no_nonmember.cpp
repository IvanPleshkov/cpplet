// Aux input (first in argv) for scopeless_operator_memo_per_compilation.in: a small program
// that reaches the scope-less `*` fallback with NO non-member operator* declared (#2136 w118 r8).
template<class A, class B> struct same { static constexpr bool value = false; };
template<class A> struct same<A, A> { static constexpr bool value = true; };
template<class T> T&& dv();
namespace A { struct X { int v; int operator*() const { return v; } }; }
template<class I> using ref_t = decltype(*dv<I&>());
int main() {
    constexpr bool b = same<ref_t<A::X>, int>::value; (void)b;
    return 0;
}
