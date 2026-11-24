#include <math.h>
#include <stdio.h>
volatile double zz = 0.0;
int main(){
  float zf = (float)zz; double zd = zz; long double zl = zz;
  printf("ilogbf %d %d %d %d\n", ilogbf(zf), ilogbf(-zf), ilogbf(zf/zf), ilogbf(1/zf));
  printf("ilogb %d %d %d %d\n", ilogb(zd), ilogb(-zd), ilogb(zd/zd), ilogb(-1/zd));
  printf("ilogbl %d %d %d %d\n", ilogbl(zl), ilogbl(-zl), ilogbl(zl/zl), ilogbl(1/zl));
#ifdef F128
  _Float128 zq = zz;
  printf("ilogbf128 %d %d %d %d\n", ilogbf128(zq), ilogbf128(-zq), ilogbf128(zq/zq), ilogbf128(1/zq));
#endif
  printf("FP_ILOGB0 %d FP_ILOGBNAN %d\n", FP_ILOGB0, FP_ILOGBNAN);
}
