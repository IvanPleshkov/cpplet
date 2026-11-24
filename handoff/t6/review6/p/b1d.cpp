#include "pr.h"
template <class A, class B> struct is_same_t { static constexpr bool value = false; };
template <class A> struct is_same_t<A, A> { static constexpr bool value = true; };
template <class T> int id(T) { return 0; }
template <> int id(float) { return 1; }
template <> int id(double) { return 2; }
template <> int id(long double) { return 3; }
template <> int id(_Float32) { return 4; }
template <> int id(_Float64) { return 5; }
template <> int id(_Float128) { return 6; }
#ifdef __x86_64__
template <> int id(__float128) { return 9; }
#endif
int f(float) { return 1; }
int f(_Float32) { return 4; }
int main() {
  _Float32 a = 1.5f32; _Float64 b = 2.5f64; _Float128 q = 1; float c = 1.0f; double d = 2.0; long double l = 1;
  PS("ids"); PI(id(a + c)); PI(id(c + a)); PI(id(b + d)); PI(id(b + c)); PI(id(a + b)); PI(id(a * 1)); PI(id(-a)); PI(id(a + d)); PI(id(q + l)); PI(id(l + q)); PI(id(q + d)); PI(id(b + l)); PE();
  PS("f"); PI(f(a + c)); PI(f(a * 2)); PI(f(-a)); PE();
  // value: _Float128 + long double must be computed in _Float128 on x86 (binary128 > x87)
  _Float128 big = 1 + 0x1p-100f128;
  long double one = 1.0L;
  auto s = big + one - one; // exactness lost if computed in long double
  PS("prec"); PI(s == (_Float128)0x1p-100f128 + 1 - 1 + 0); PI(s != 1); PE();
  _Float128 r = (big + one) - 2;
  PS("prec2"); PI(r == 0x1p-100f128); PE();
#ifdef __x86_64__
  __float128 g = (__float128)1 + (__float128)0x1p-100f128;
  __float128 rg = (g + one) - 2;
  PS("prec3"); PI(rg == (__float128)0x1p-100f128); PI(id(g + one)); PI(id(g + q)); PE();
#endif
  // compound
  a += c; b *= d;
  PS("ok"); PE();
  return 42;
}
