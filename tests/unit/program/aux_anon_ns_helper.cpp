// First TU of program/anon_ns_helper_per_tu (#798). Its unnamed
// namespace declares `helper` with exactly the signature the .in TU's
// unnamed namespace declares — and a different body. [namespace.unnamed]
// makes each of them TU-local, so neither call may ever reach the other
// body. Under `--program` the two TUs' children become one Root, which
// used to put both `helper`s into ONE shared unnamed namespace: the
// definition merged first won both calls, silently.
namespace {
int helper(int a, int b) { return a * b; }
}

int tu1_helper_result() { return helper(3, 4); }
