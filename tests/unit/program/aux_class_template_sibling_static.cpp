// Second TU of class_template_sibling_static_two_tu.in: the same class
// template, folded from this TU too.
template <class T> struct R {
    using b = T;
    static constexpr bool a = sizeof(b) == 4;
    static constexpr int value = a ? 41 : 0;
};
template <int N> struct K { static constexpr int v = N; };
int from_aux() { return K<R<int>::value>::v; }
