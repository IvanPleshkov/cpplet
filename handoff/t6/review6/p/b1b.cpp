#include "pr.h"
struct A { operator _Float32() const { return 1.5f32; } };
struct B { operator _Float64() const { return 2.25f64; } };
struct C { operator _Float128() const { return 3.125f128; } };
struct D { operator float() const { return 0.5f; } };
int main() {
  A a; B b; C c; D d;
  _Float32 r1 = a + 1.0f32;
  _Float64 r2 = b + 1.0f64;
  _Float128 r3 = c + 1.0f128;
  double r4 = a + 1.0;
  float r5 = d + 1.0f32;
  PD(r1); PD(r2); PD(r3); PD(r4); PD(r5); PE();
  PI(a < 2.0f32); PI(c > 3.0f128); PE();
  _Float32 m = -a;
  PD(m); PE();
  return 42;
}
