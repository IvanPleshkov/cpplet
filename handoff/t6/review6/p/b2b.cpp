#include "pr.h"
#include <cstring>
unsigned fb(float x) { unsigned b; std::memcpy(&b, &x, 4); return b; }
unsigned long long db(double x) { unsigned long long b; std::memcpy(&b, &x, 8); return b; }
template <class T> unsigned long long qhi(T x) { unsigned long long b[2] = {0,0}; std::memcpy(b, &x, sizeof(T) > 16 ? 16 : sizeof(T)); return sizeof(T) == 16 ? b[1] : b[0]; }
int main() {
  volatile float fq; unsigned fqb = 0x7fc00005; std::memcpy((void*)&fq, &fqb, 4);
  volatile float fs; unsigned fsb = 0x7f800009; std::memcpy((void*)&fs, &fsb, 4);
  volatile double dq; unsigned long long dqb = 0x7ff8000000000007ull; std::memcpy((void*)&dq, &dqb, 8);
  volatile double ds; unsigned long long dsb = 0x7ff0000000000003ull; std::memcpy((void*)&ds, &dsb, 8);
  PS("fd"); PH(db(fq + dq)); PH(db(dq + fq)); PH(db(fq * dq)); PH(db(dq * fq)); PH(db(fs + dq)); PH(db(dq + fs)); PH(db(fq - dq)); PH(db(dq - fq)); PE();
  PS("fds"); PH(db(fq + ds)); PH(db(ds + fq)); PH(db(fs * ds)); PH(db(ds * fs)); PE();
  _Float128 q = dq; volatile _Float128 vq = q;
  PS("qd"); PH(qhi((_Float128)(vq + fq))); PH(qhi((_Float128)(fq + vq))); PH(qhi((_Float128)(vq * dq))); PH(qhi((_Float128)(ds * vq))); PE();
  return 0;
}
