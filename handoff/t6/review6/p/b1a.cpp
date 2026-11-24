#include "pr.h"
template <class A, class B> struct is_same_t { static constexpr bool value = false; };
template <class A> struct is_same_t<A, A> { static constexpr bool value = true; };
template <class T> struct S { static int id() { return 0; } };
template <> struct S<double> { static int id() { return 1; } };
template <> struct S<_Float64> { static int id() { return 2; } };
template <> struct S<float> { static int id() { return 3; } };
template <> struct S<_Float32> { static int id() { return 4; } };
template <class T> constexpr int vt = 10;
template <> constexpr int vt<_Float32> = 11;
template <> constexpr int vt<float> = 12;
int g(float) { return 1; }
int g(double) { return 2; }
int h(_Float32) { return 1; }
int h(double) { return 2; }
int k(_Float64) { return 1; }
int k(long double) { return 2; }
template <auto V> int nt() { static int c = 0; return ++c; }
template <class T> int ct() { static int c = 0; return ++c; }
int main() {
  PS("S"); PI(S<double>::id()); PI(S<_Float64>::id()); PI(S<float>::id()); PI(S<_Float32>::id()); PE();
  PS("vt"); PI(vt<_Float32>); PI(vt<float>); PI(vt<_Float64>); PE();
  _Float32 a = 1.5f32; _Float64 b = 2.5f64; float c = 1.0f; double d = 2.0;
  PS("a+c float"); PI((is_same_t<decltype(a + c), float>::value)); PI((is_same_t<decltype(a + c), _Float32>::value)); PE();
  PS("b+d double"); PI((is_same_t<decltype(b + d), double>::value)); PI((is_same_t<decltype(b + d), _Float64>::value)); PE();
  PS("a+d double"); PI((is_same_t<decltype(a + d), double>::value)); PE();
  PS("b+c f64"); PI((is_same_t<decltype(b + c), _Float64>::value)); PE();
  PS("a+b f64"); PI((is_same_t<decltype(a + b), _Float64>::value)); PE();
  PS("a*1 f32"); PI((is_same_t<decltype(a * 1), _Float32>::value)); PE();
  auto x = 1.0f32; auto y = 1.0f64; auto z = 1.0f128;
  PS("auto"); PI((is_same_t<decltype(x), _Float32>::value)); PI((is_same_t<decltype(y), _Float64>::value)); PI((is_same_t<decltype(z), _Float128>::value)); PE();
  PS("g"); PI(g(a)); PI(g(b)); PE();
  PS("h"); PI(h(c)); PI(h(b)); PE();
  PS("k"); PI(k(d)); PE();
  PS("nt"); PI(nt<1.0f>()); PI(nt<1.0f32>()); PI(nt<1.0>()); PI(nt<1.0f64>()); PE();
  PS("ct"); PI(ct<decltype(a+c)>()); PI(ct<_Float32>()); PI(ct<float>()); PE();
  PS("-a +a"); PI((is_same_t<decltype(-a), _Float32>::value)); PI((is_same_t<decltype(+a), _Float32>::value)); PE();
  PS("?:"); PI((is_same_t<decltype(true ? a : c), float>::value)); PI((is_same_t<decltype(true ? a : c), _Float32>::value)); PE();
  PS("sizeof"); PI(sizeof(_Float32)); PI(sizeof(_Float64)); PI(sizeof(_Float128)); PE();
  PS("val"); PD(a + c); PD(b * c); PD(a / 4); PE();
  return 42;
}
