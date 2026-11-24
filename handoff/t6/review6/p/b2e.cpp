#include "pr.h"
#include <cstring>
typedef unsigned long long u64;
template<class T> u64 hi(T x) { u64 b[2] = {0, 0}; std::memcpy(b, &x, sizeof(T)); return sizeof(T) == 16 ? b[1] : b[0]; }
template<class T> T mk(u64 v) { T x; u64 b[2] = {0, v}; if (sizeof(T) < 16) b[0] = v; std::memcpy(&x, sizeof(T) < 16 ? (void*)&b[0] : (void*)b, sizeof(T)); return x; }
template<class T> void run(const char* n, u64 p, u64 q) {
  T a = mk<T>(p), b = mk<T>(q);          // plain locals
  volatile T va = a, vb = b;
  T arr[2] = {a, b};
  PS(n); PH(hi(a + b)); PH(hi(b + a)); PH(hi(a * b)); PH(hi(b * a));
  PH(hi(va + b)); PH(hi(b + va)); PH(hi(a + vb)); PH(hi(vb + a));
  PH(hi(arr[0] + arr[1])); PH(hi(arr[1] + arr[0]));
  PH(hi(a + b + 0)); PE();
}
int main() {
  run<float>("f", 0x7fc00001, 0x7fc00002);
  run<double>("d", 0x7ff8000000000001ull, 0x7ff8000000000002ull);
  run<_Float128>("q", 0x7fff800000000001ull, 0x7fff800000000002ull);
  run<_Float16>("h", 0x7e01, 0x7e02);
  return 0;
}
