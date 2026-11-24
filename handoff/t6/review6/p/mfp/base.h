#include <cstddef>
#include <cstring>
struct A { int x = 5; virtual int f() { return 7; } virtual int h() { return 8; } int g() { return 9; } int k() { return x; } };
struct P { int pad[3] = {0,0,0}; virtual int pv() { return 3; } };
struct D : P, A { int y = 6; int dk() { return y; } int f() override { return 17; } };
typedef int (A::*PA)();
typedef int (D::*PD)();
template <class M> M forge(std::ptrdiff_t ptr, std::ptrdiff_t adj) { M p; std::ptrdiff_t w[2] = {ptr, adj}; std::memcpy(&p, w, sizeof w); return p; }
template <class M> void raw(M p, std::ptrdiff_t* w) { std::memcpy(w, &p, sizeof p); }
