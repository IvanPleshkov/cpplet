// First TU of program/anon_ns_class_per_tu (#798) — the shape that hit
// the compiler's own sources: src/semantics/validate_pointer_init.cpp
// and validate_const_correctness.cpp each define `struct Checker` in
// their unnamed namespace, and each has its own `sole` (a free 3-arg
// helper here, a 2-arg MEMBER in the other TU). Merged, scope_builder's
// forward-decl coalescing (`struct X;` then `struct X { … }`) treated
// the second TU's class as a redeclaration of this one, so both member
// sets shared one class scope: this TU's `sole(1, 2, 3)` then resolved
// to the OTHER TU's two-parameter member and the run died with
// `too many arguments`.
namespace {

int sole(int a, int b, int c) { return a + b + c; }

struct Checker {
    int run() { return sole(1, 2, 3); }
};

}  // namespace

int tu1_check_result() {
    Checker c;
    return c.run();
}
