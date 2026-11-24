#include <compare>
struct S { _Float32 x; _Float128 y; auto operator<=>(const S&) const = default; };
template <class A, class B> struct is_same_t { static constexpr bool value = false; };
template <class A> struct is_same_t<A, A> { static constexpr bool value = true; };
int main() {
  _Float32 a = 1, b = __builtin_nanf("");
  _Float128 q = 2;
  if (!is_same_t<decltype(a <=> a), std::partial_ordering>::value) return 50;
  if (!is_same_t<decltype(q <=> q), std::partial_ordering>::value) return 51;
  if ((a <=> b) != std::partial_ordering::unordered) return 52;
  if (!is_same_t<decltype(S{} <=> S{}), std::partial_ordering>::value) return 53;
  S s1{1, 2}, s2{1, 3};
  if (!(s1 < s2)) return 54;
  if ((q <=> (_Float128)1) != std::partial_ordering::greater) return 55;
  return 42;
}
