#include <iostream>
#include <iomanip>
#include <cstring>
template<class T> unsigned short bits(T x) { unsigned short b; std::memcpy(&b, &x, 2); return b; }
template<class T> T mk(unsigned short b) { T x; std::memcpy(&x, &b, 2); return x; }
template<class T> void run(const char* n, unsigned short qn1, unsigned short qn2, unsigned short sn1, unsigned short sn2, unsigned short inf) {
  volatile T a = mk<T>(qn1), b = mk<T>(qn2), s = mk<T>(sn1), s2 = mk<T>(sn2), i = mk<T>(inf), one = (T)1.0f;
  std::cout << n << std::hex;
  T r[] = {a + b, b + a, a * b, s + a, a + s, s + s2, s2 + s, i - i, -(i - i), one / (one - one), (one-one)/(one-one), a - one, one - s, s * one, (T)(i * (one - one))};
  for (T x : r) std::cout << ' ' << bits(x);
  std::cout << ' ' << bits(-a) << ' ' << bits((T)(float)s) << ' ' << bits((T)(double)s) << std::dec << '\n';
}
int main() {
  run<_Float16>("f16", 0x7e01, 0xfe02, 0x7c03, 0xfc04, 0x7c00);
  run<__bf16>("bf16", 0x7fc1, 0xffc2, 0x7f83, 0xff84, 0x7f80);
  return 0;
}
