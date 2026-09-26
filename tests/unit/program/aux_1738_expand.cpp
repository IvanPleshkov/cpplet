static struct { char v; } dummy;
#define FIELD double v;
#define VAR s2
#include "aux_1738_cfg.h"
#include "aux_1738_mac.h"
ANON(double, b)
MKE(x3, short)
int tu2_cfg() { dummy.v = 'b'; s2.v = 1.5; return (int)sizeof(s2) + (int)(s2.v * 2); }
int tu2_mac() { b.v = 2.5; return (int)sizeof(b) + (int)(b.v * 2) + 100 * (int)sizeof(x3); }
