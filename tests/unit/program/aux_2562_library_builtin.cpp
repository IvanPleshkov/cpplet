// #2562 — the second TU of library_builtin_two_tu.
int get(const int* p) { int v; __builtin_memcpy(&v, p, sizeof v); return v; }
