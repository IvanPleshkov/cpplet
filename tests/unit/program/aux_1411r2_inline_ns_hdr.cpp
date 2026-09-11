// TU 1 of `inline_ns_fn_in_shared_header` (#1411 round 2). Both TUs
// spell the SAME `inline` out-of-line namespace-scope definition — the
// shape a header included by both produces. The ProgramMerger must
// read the two as ONE entity, and `validate_redefinitions` (whose
// signature key now judges qualified declarators) must stay silent,
// because "redefinition" is a per-TU rule under `--program`.
namespace ns { inline int f(int); }
inline int ns::f(int v) { return v + 1; }

int tu1() { return ns::f(41); }
