// TU 1 of `local_class_static_per_tu` (#1311). Its `g_count` is a
// namespace-scope `static`, so it is TU-LOCAL (#798): the local class's
// destructor here must see THIS `g_count`, never TU 2's same-named one.
static int g_count = 100;

int tu1_bump() {
    struct G { ~G() { g_count += 1; } };
    { G g; }
    return g_count;
}

int tu1_peek() { return g_count; }
