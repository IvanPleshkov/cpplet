// #1779 — TU 1 of tu_local_names_beat_other_tu_global{,_flipped}: an
// internal-linkage `k` of its own.
static int k() { return 1; }
int d1() { return k(); }
