#include "base.h"
#include <iostream>
void out(long a, long b) { std::cout << a << ' ' << b << '\n'; }
int main() {
  std::ptrdiff_t w[2];
  PA pf = &A::f, ph = &A::h, pg = &A::g;
  raw(pf, w); out(w[0], w[1]);
  raw(ph, w); out(w[0], w[1]);
  raw(pg, w); out(w[0] != 0, w[1]);
  PD df = pf, dh = ph, dg = pg;
  raw(df, w); out(w[0], w[1]);
  raw(dh, w); out(w[0], w[1]);
  raw(dg, w); out(w[0] != 0, w[1]);
  D d;
  int r1 = (d.*df)(), r2 = (d.*dh)(), r3 = (d.*dg)(); out(r1 * 100 + r2, r3);
  PA back = static_cast<PA>(df);
  bool e1 = back == pf, e2 = back == ph, e3 = df == dh, e4 = pf != nullptr; out(e1 * 10 + e2, e3 * 10 + e4);
  PA n1 = forge<PA>(0, 2), n2 = nullptr;
  bool e5 = n1 == n2, e6 = n1 == nullptr; out(e5, e6);
  raw(pf, w); PA rt = forge<PA>(w[0], w[1]);
  A a0; bool e7 = rt == pf; int r4 = (a0.*rt)(); out(e7, r4);
  raw(dg, w); PD rt2 = forge<PD>(w[0], w[1]);
  bool e8 = rt2 == dg; int r5 = (d.*rt2)(); out(e8, r5);
  raw(pg, w); PA a1 = forge<PA>(w[0], 0); PA a2 = forge<PA>(w[0], 16);
  bool e9 = a1 == a2; out(e9, 0);
  typedef int (P::*PP)();
  PP pp = reinterpret_cast<PP>(pf); PA back2 = reinterpret_cast<PA>(pp);
  bool e10 = back2 == pf; int r6 = (a0.*back2)(); out(e10, r6);
  // derived adj on a virtual mfp then call via D
  PD dk = &D::dk; int r7 = (d.*dk)(); PA ak = static_cast<PA>(static_cast<int (D::*)()>(&A::k)); int r8 = (a0.*ak)(); out(r7, r8);
  return 42;
}
