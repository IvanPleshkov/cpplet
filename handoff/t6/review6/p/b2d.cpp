#include "pr.h"
#include <cstring>
typedef unsigned long long u64;
void pr(_Float128 x) { u64 b[2]; std::memcpy(b, &x, 16); PH(b[1]); PH(b[0]); }
int main() {
  volatile float fq; unsigned fqb = 0x7fc00005; std::memcpy((void*)&fq, &fqb, 4);
  volatile double dq; u64 dqb = 0x7ff8000000000007ull; std::memcpy((void*)&dq, &dqb, 8);
  _Float128 q = dq; volatile _Float128 vq = q; _Float128 f = fq;
  PS("conv"); pr(q); pr(f); PE();
  PS("a"); pr(vq + fq); pr(vq + f); pr(fq + vq); pr(f + vq); PE();
  PS("m"); pr(vq * fq); pr(vq * f); pr(vq - fq); pr(vq - f); PE();
  return 0;
}
