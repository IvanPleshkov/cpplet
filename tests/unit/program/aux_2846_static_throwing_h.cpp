// TU 1 of concept_compound_noexcept_internal_linkage_two_tu (#2846):
// an internal-linkage THROWING h that TU 2
// never sees — it must not decide TU 2's `{ h() } noexcept`.
static void h() {}
int tu1() { h(); return 0; }
