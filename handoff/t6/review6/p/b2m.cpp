#include <cstring>
int main() {
  volatile float fq; unsigned fqb = 0x7fc00005; std::memcpy((void*)&fq, &fqb, 4);
  volatile double dq; unsigned long long dqb = 0x7ff8000000000007ull; std::memcpy((void*)&dq, &dqb, 8);
  double r = dq + fq; unsigned long long rb; std::memcpy(&rb, &r, 8);
  return rb == 0x7ff80000a0000000ull ? 42 : rb == 0x7ff8000000000007ull ? 50 : 51;
}
