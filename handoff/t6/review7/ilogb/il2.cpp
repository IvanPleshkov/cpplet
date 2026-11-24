#include <cmath>
#include <iostream>
#include <limits>
volatile int sel = 0;
template<class T> void row(const char* n) {
  using L = std::numeric_limits<T>;
  T z = T(sel), one = T(sel + 1);
  T vals[] = { z, -z, L::quiet_NaN(), -L::quiet_NaN(), L::signaling_NaN(), L::infinity(), -L::infinity(),
               L::denorm_min(), -L::denorm_min(), L::min(), L::max(), one, T(0.75) * one, T(1e30) * one };
  std::cout << n << ":";
  for (T v : vals) std::cout << " " << std::ilogb(v);
  std::cout << "\n";
}
int main() {
  row<float>("float"); row<double>("double"); row<long double>("ldouble");
  return 0;
}
