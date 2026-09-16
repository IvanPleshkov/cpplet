// TU 1 of tests/unit/program/anon_ns_alias_member_call_no_template.in
// (#1325): no template anywhere — a plain member call on a variable
// whose type is an unnamed-namespace alias to a TU-local class.
namespace {
struct S { int get(int x) { return x + 1; } };
using L = S;
}
int run_a(int x) { L s; return s.get(x); }
