template <class T> struct S { T v; };
template <class T> T id(T x) { return x; }
int main() { S<_Float32> a; S<float> b; S<__bf16> c; S<_Float128> d; S<__float128> e; S<_Float64> f; S<_Float16> g;
  id(1.0f32); id(1.0f); id(1.0f16); id(1.0bf16); id(1.0f128); id((__float128)1); return 0; }
