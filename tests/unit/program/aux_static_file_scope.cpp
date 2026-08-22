// First TU of program/static_file_scope_per_tu (#798). `static` at
// namespace scope is internal linkage: this `helper` and this `seed`
// belong to this TU alone, and the .in TU's same-named ones are
// different entities. Merged into one Root they became siblings in one
// scope — validate_redefinitions reported two bogus `redefinition`
// errors, and the surviving calls bound across the TU boundary.
static int helper(int a, int b) { return a * b; }
static int seed = 5;

int tu1_static_result() { return helper(3, 4) + seed; }
