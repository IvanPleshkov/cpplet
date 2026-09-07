// TU 2 of the #1242 two-TU test: a FILE-STATIC `f` that the primary TU's
// `::f(1)` must never see (#798 TU-local filtering stays on for a
// global-qualified name — the walk is rooted at the global namespace,
// the TU is the use site's).
static int f(int x) { return x + 1000; }
int use_a() { return f(1); }
