#include <cmath>
#include <iostream>
template<class T> void run(const char* n) {
  volatile T vals[] = {(T)NAN, -(T)NAN, (T)INFINITY, -(T)INFINITY, (T)0x1p63, (T)0x1p63 - (T)0.5, (T)0x1.fffffffffffffp62, -(T)0x1p63,
     -(T)0x1p63 - (T)0.5, -(T)0x1p63 - (T)1, -(T)0x1p63 - (T)2048, (T)1e30, -(T)1e30, (T)0x1p31, (T)0x1p31 - (T)0.5, -(T)0x1p31 - (T)0.5, -(T)0x1p31 - (T)1,
     (T)0x1p32, (T)2.5, (T)-2.5, (T)0x1p64, (T)9223372036854775807.5L, (T)4294967295.5L};
  for (auto v : vals) {
    T x = v;
    std::cout << n << ' ' << std::lrint(x) << ' ' << std::llrint(x) << ' ' << std::lround(x) << ' ' << std::llround(x) << '\n';
  }
}
int main() { run<float>("f"); run<double>("d"); run<long double>("ld"); return 0; }
