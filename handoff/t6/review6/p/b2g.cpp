#include "pr.h"
#include <cmath>
#include <cstring>
template<class T> unsigned short bits(T x) { unsigned short b; std::memcpy(&b, &x, 2); return b; }
template<class T> T mk(unsigned short b) { T x; std::memcpy(&x, &b, 2); return x; }
int main() {
  volatile _Float16 s = mk<_Float16>(0x7c03), q = mk<_Float16>(0xfe02), one = (_Float16)1;
  PS("sqrt"); PH(bits((_Float16)std::sqrt((float)s))); PH(bits((_Float16)std::sqrt((double)-one))); PE();
  PS("fmax"); PH(bits((_Float16)std::fmax((float)s, (float)q))); PH(bits((_Float16)std::fmin((double)q, 1.0))); PE();
  PS("fabs"); PH(bits((_Float16)std::fabs((float)q))); PE();
  PS("pow"); PH(bits((_Float16)std::pow((double)s, (float)q))); PE();
  return 0;
}
