// Included by tulocal_names_per_tu{,_flipped}.in and aux_tulocal_inc.cpp,
// NOT by aux_tulocal_own.cpp. Every const / constexpr variable below has
// INTERNAL linkage ([basic.link]/3.2): each including TU has its own
// object, and aux_tulocal_own.cpp's same-named variables are not
// redefinitions. `inline const` and `extern const` keep EXTERNAL linkage:
// one object program-wide. The namespace alias `tlz` is a declaration of
// the including TUs only; aux_tulocal_own.cpp opens a real `tlz`.
#pragma once
const int TL_K = 3;
constexpr int TL_C = 4;
const int TL_A[2] = {5, 6};
struct TlP { int v; };
const TlP TL_P{7};
namespace tln { const int TL_N = 8; }
inline const int TL_I = 10;
extern const int TL_E;  // defined by aux_tulocal_own.cpp
namespace tlq { inline int z = 11; }
namespace tlz = tlq;
const int* tl_inc_k();
const int* tl_inc_i();
const int* tl_own_e();
int tl_inc();
int tl_own();
