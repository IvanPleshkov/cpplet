// Included by header_names_invisible_to_non_including_tu{,_flipped}.in and
// aux_hdrvis_inc.cpp, NOT by aux_hdrvis_own.cpp. The program merger keeps
// ONE copy of each entity below and drops the other including TU's; the
// kept copy declares these names in the including TUs only.
#pragma once
enum { HV_RED = 3, HV_GREEN = 4 };
inline int hv_f() { return 3; }
inline int hv_v = 3;
struct HvS { int x = 3; };
typedef char HvT;
inline int hv_h(int) { return 3; }
namespace hvn { inline int hv_q() { return 3; } }
template <class T> int hv_tf(T) { return 3; }
int hv_ext();  // defined by aux_hdrvis_own.cpp, which never includes this
