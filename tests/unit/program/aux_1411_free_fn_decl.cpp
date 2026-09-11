// TU 1 of `free_fn_declared_tu1_defined_tu2` (#1411): declares the
// functions this TU calls; TU 2 (the .in) defines them. The
// declaration-side CALL is the half that must link to the other TU's
// body — the reverse direction (definition first) already worked.
struct A {
    int x;
};

int g(A&);

namespace ns {
int qualified(int);
}

int tu1_calls_g() {
    A a;
    a.x = 41;
    return g(a);
}

int tu1_calls_qualified() { return ns::qualified(20); }
