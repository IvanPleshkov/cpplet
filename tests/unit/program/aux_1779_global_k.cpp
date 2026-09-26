// #1779 — TU 3 of tu_local_names_beat_other_tu_global{,_flipped}: the
// GLOBAL `k` and `S` that neither other TU declares.
int k() { return 3; }
struct S { int v = 9; };
int d3() { S s; return k() + s.v; }
