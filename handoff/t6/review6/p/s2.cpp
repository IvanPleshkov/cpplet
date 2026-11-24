#include "pr.h"
#include <cmath>
#include <cstring>
typedef unsigned long long u64;
const char* cases[] = {"", "0", "1", "0x", "0x1", "0X1f", "x1", "010", "08", "0x123456789abcdef", "0x1ffffffffffffffff",
  "0x123456789abcdef0123", "18446744073709551615", "18446744073709551616", "18446744073709551617", "36893488147419103232",
  "99999999999999999999999", " 5", "5 ", "+5", "-5", "abc", "12abc", "0x7fffff", "0x400000", "0x800001", "0xfffffffffffff",
  "0x8000000000000", "0x10000000000001", "077777777777777777777777", "0777", "0b11", "1e3", "0x-1", "00x1", "0x0x1", "0xg",
  "4294967296", "0xffffffff", "0x8000000000000000", "9223372036854775808"};
int main() {
  char buf[64];
  for (const char* c : cases) {
    std::strcpy(buf, c);   // built at run time
    volatile float f = std::nanf(buf); volatile double d = std::nan(buf); volatile long double l = std::nanl(buf);
    float ff = f; double dd = d; long double ll = l;
    unsigned fb; u64 db; u64 lb[2] = {0, 0};
    std::memcpy(&fb, &ff, 4); std::memcpy(&db, &dd, 8); std::memcpy(lb, &ll, __LDBL_MANT_DIG__ == 64 ? 10 : sizeof(long double));
    PS("["); PS(buf); PS("]"); PH(fb); PH(db); PH(lb[1] & (sizeof(long double) == 16 && __LDBL_MANT_DIG__ == 113 ? ~0ull : 0xffffull)); PH(lb[0]); PE();
  }
  return 0;
}
