// #2879 — TU 1 of typedef_const_internal_linkage_two_tu.in.
typedef const int CI;
using CL = const long;
typedef CI CI2;                  // an alias of an alias keeps the const
typedef const int CA[2];         // an array of const
typedef const volatile int CVI;  // const volatile: EXTERNAL linkage
namespace an {
typedef const short CS;
namespace inner { CS IS = 5; }   // the alias of the enclosing namespace
}
typedef const int Hid;
namespace hn {
struct Hid { int v; };
Hid HH{11};                      // hn::Hid hides ::Hid: not const, external
}
CI TC = 2;
CL TL = 3;
CI2 T2 = 4;
CA TA = {6, 7};
CVI TV = 8;
const int* tc1() { return &TC; }
int sum1() { return TC + int(TL) + T2 + TA[0] + TA[1] + an::inner::IS; }
