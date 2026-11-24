#include "pr.h"
#include <cstring>
typedef unsigned long long u64;
_Float128 mk(u64 hi, u64 lo) { u64 b[2] = {lo, hi}; _Float128 x; std::memcpy(&x, b, 16); return x; }
void pr(_Float128 x) { u64 b[2]; std::memcpy(b, &x, 16); PH(b[1]); PH(b[0]); }
int main() {
  volatile _Float128 a = mk(0x7fff800000000000ull, 7), b = mk(0x7fff80000a000000ull, 0), c = mk(0x7fff000000000001ull, 0);
  PS("ab"); pr(a + b); pr(b + a); pr(a * b); pr(b * a); pr(a - b); pr(b - a); pr(a / b); pr(b / a); PE();
  PS("ac"); pr(a + c); pr(c + a); PE();
  return 0;
}
