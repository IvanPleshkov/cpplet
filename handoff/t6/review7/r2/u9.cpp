// using-directive AFTER the call brings an exact match
namespace a { int f(long) { return 21; } }
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
using namespace a;
int main() { return h(); }
