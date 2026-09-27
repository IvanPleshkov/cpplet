// #1828 — the second TU of static_unnamed_class_var_tu_local.
#include "aux_1828_hdr.h"
static struct { int b; } sv;        // token-identical to TU 1
static struct { double d; } sv2;   // TU 1's is { char c; }
static enum { EA, EB } ev;
int tu2_sv() { return sv.b; }
int tu2_sv2() { return static_cast<int>(sv2.d); }
int tu2_hsv() { return hsv1828.h; }
int tu2_hev() { return static_cast<int>(hev1828); }
int tu2_ev() { return static_cast<int>(ev); }
int tu2_write() { sv.b = 7; sv2.d = 8.0; hsv1828.h = 11; return 0; }
