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
template <> int id(_Float16) { return 7; }
struct H { operator _Float16() const { return 1.5f16; } };
struct Q { operator _Float128() const { return 1 + 0x1p-100f128; } };
struct T32 { operator _Float32() const { return 0.25f32; } };
int main() {
  H h; Q q; T32 t;
  PS("H"); PI(id(h + 1.0)); PI(id(h + 1.0f)); PI(id(h * h)); PI(id(-h)); PI(h < 2); PD(h + 1.0); PE();
  PS("Q"); PI(id(q + 1.0L)); PI(id(q + 1.0)); PI(id(q - 1)); PE();
  _Float128 r = (q - 1) * 0x1p100f128;
  PS("Qv"); PD(r); PE();
  PS("T"); PI(id(t + 1.0f)); PI(id(t + t)); PD(t * 2); PE();
  return 42;
}
