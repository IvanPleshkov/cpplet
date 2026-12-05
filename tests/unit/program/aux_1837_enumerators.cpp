// #1837 aux TU for program/enumerators_tu_local_two_tu: its own `RED` and
// `n::GREEN`, same names as the main TU's, different values.
static enum { RED = 5, BLUE } e2;
namespace n { enum { GREEN = 9 }; }
int tu2() { e2 = BLUE; return (int)e2; }
int tu2_red() { return RED; }
int tu2_green() { return n::GREEN; }
