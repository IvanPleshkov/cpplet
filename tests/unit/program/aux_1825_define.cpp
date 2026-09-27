// #1825 — TU 2 of elaborated_specifier_declares_class_across_tus: the
// definition of the class TU 1 declared only by `struct Wp1825*`.
struct Wp1825 { int v; };
Wp1825* make_wp1825(int v) { static Wp1825 w; w.v = v; return &w; }
int read_wp1825(Wp1825* w) { return w->v; }
