// #1501 — TU 2 of fwd_decl_other_tu_vs_anon_ns_class: this TU's OWN
// `Q` lives in its unnamed namespace and is complete here; TU 1's
// namespace-scope `struct Q;` is a declaration this TU never made.
namespace {
struct Q { int v; };
}

int tu2() {
    Q q{3};
    return q.v == 3 ? 42 : 60;
}
