#include <cmath>
#include <cstring>
#include <iostream>
int main() {
  long double a = std::nanl("5"), b = std::nan(""), c = std::numeric_limits<long double>::quiet_NaN();
  long double d = std::nanl("0x123456789abcdef0123");
  unsigned long long w[2] = {0,0};
  for (long double x : {a, c, d}) { std::memcpy(w, &x, 16); std::cout << std::hex << w[1] << ':' << w[0] << '\n'; }
  return 0;
}
