// The other file: its own classes `S` and `Fn`, also without a name for the linker.
namespace {
struct Fn { int operator()(int a) const { return a - 1; } };
struct S { int v = 1; static int other() { return 3; } static Fn sfn; int n; };
Fn S::sfn;
}
int other_file() { return S{}.v + S::other() + S::sfn(39); }
