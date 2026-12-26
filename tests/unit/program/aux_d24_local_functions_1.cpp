#include "aux_d24_local_functions.h"
namespace {
void walk(Tab& t, Nod&, const Nod*) { t.n = 1; }
void operator<<(Tab& t, int) { t.n = 1; }
int in_template(Tab&) { return 1; }
template <class T> int same_text(T& t) { return in_template(t); }
struct First { int v; };
int hook(First f) { return f.v; }
}
static int better(Tab&, int) { return 1; }
static int operator+(Tab&, int) { return 1; }
static Tab* begin(Tab& t) { return &t; }
static Tab* end(Tab& t) { return &t + 1; }
template <class T> static int same_static_text(T& t) { return in_template(t); }
static int constant(int) { return 1; }
static int at_start = constant(1);
static int by_default(Tab, int k = constant(1)) { return k; }

int first(int form) {
    Tab t{0};
    Nod n{};
    switch (form) {
        case 0: walk(t, n, nullptr); return t.n;
        case 1: t << 1; return t.n;
        case 2: return same_text(t);
        case 3: return same_static_text(t);
        case 4: return better(t, 1);
        case 5: return t + 1;
        case 6: for (Tab& x : t) x.n += 1; return t.n;
        case 7: return at_start;
        case 8: return call([&](auto) { return better(t, 1); });
        case 9: return hooked(First{1});
        case 10: return twice(Tab{1}) - 1;
        default: return 1;
    }
}
