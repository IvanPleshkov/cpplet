#include "pr.h"
#include <cstring>
template<class T> unsigned short bits(T x) { unsigned short b; std::memcpy(&b, &x, 2); return b; }
template<class T> T mk(unsigned short b) { T x; std::memcpy(&x, &b, 2); return x; }
unsigned fb(float x) { unsigned b; std::memcpy(&b, &x, 4); return b; }
unsigned long long db(double x) { unsigned long long b; std::memcpy(&b, &x, 8); return b; }
template<class T> __attribute__((noinline)) T add(T a, T b) { return a + b; }
template<class T> __attribute__((noinline)) T mul(T a, T b) { return a * b; }
template<class T> __attribute__((noinline)) T sub(T a, T b) { return a - b; }
template<class T> __attribute__((noinline)) T dv(T a, T b) { return a / b; }
template<class T> void run(const char* n, unsigned short qn1, unsigned short qn2, unsigned short sn1, unsigned short sn2) {
  volatile T a = mk<T>(qn1), b = mk<T>(qn2), s = mk<T>(sn1), s2 = mk<T>(sn2);
  volatile float f = 0, fq; unsigned fqb = 0x7fc00005; std::memcpy((void*)&fq, &fqb, 4);
  volatile double dq; unsigned long long dqb = 0x7ff8000000000007ull; std::memcpy((void*)&dq, &dqb, 8);
  PS(n);
  T x;
  x = a; x += b; PH(bits(x));
  x = b; x += a; PH(bits(x));
  x = a; x *= s; PH(bits(x));
  x = s; x -= a; PH(bits(x));
  x = s2; x /= s; PH(bits(x));
  PS("fn"); PH(bits(add<T>(a, b))); PH(bits(add<T>(s, a))); PH(bits(mul<T>(a, s2))); PH(bits(sub<T>(a, b))); PH(bits(dv<T>(s, s2))); PH(bits(dv<T>(b,a)));
  PS("mix"); PH(fb(a + fq)); PH(fb(fq + a)); PH(fb(s * fq)); PH(fb(fq * s)); PH(fb(fq - a)); PH(fb(a / fq));
  PS("mixd"); PH(db(a + dq)); PH(db(dq + a)); PH(db(dq * s)); PH(db(dq - s));
  PS("mix2"); PH(fb(a + f)); PH(fb(f + s));
  PS("cv"); PH(fb((float)s)); PH(db((double)s)); PH(bits((T)fq));
  PS("ch"); PH(bits((T)(a + b + s)));
  PE();
}
int main() {
  run<_Float16>("f16", 0x7e01, 0xfe02, 0x7c03, 0xfc04);
  run<__bf16>("bf16", 0x7fc1, 0xffc2, 0x7f83, 0xff84);
  return 0;
}
