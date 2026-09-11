// TU 1 of `qualified_fn_addr_defined_other_tu` (#1447). This TU only
// DECLARES `ns::g`; TU 2 defines it out of line. Taking the QUALIFIED
// address here used to Placeholder with "qualified-name: unresolved" —
// the merged program holds one declaration per TU beside the
// definition, so the resolver reads `ns::g` as ambiguous and pins
// nothing, and `lower_qualified_name` had no [over.over] / CB-167
// route to fall back on. The UNQUALIFIED spelling got one in #1411.

namespace ns {
int g(int);
int h(int);
double h(double);
}

int tu1_takes_qualified_pointer() {
    int (*p)(int) = &ns::g;
    return p(41);
}

int tu1_picks_overload_by_target() {
    // [over.over] through the qualified spelling, across the merge.
    double (*p)(double) = &ns::h;
    return static_cast<int>(p(40.0));
}
