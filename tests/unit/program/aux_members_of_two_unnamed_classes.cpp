#include "aux_members_of_two_unnamed_classes.h"
namespace {
struct SA {
    static int d;
    static const int e = 4;
    static int f() { return d; }
    static int s(int x) { return x + 1; }
    virtual int v(int x) { return x + 1; }
    virtual ~SA() {}
    int g(int x) { return x + 1; }
};
int SA::d = 22;
using L = SA;
}
int there() {
    if (get<SA>() != 224) return 60;
    if (SA::f() != 22 || SA::d != 22) return 61;
    Box<L> b;
    return b.run(10) == 33 ? 0 : 62;
}
