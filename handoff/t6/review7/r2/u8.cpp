// namespace-scope using-declaration AFTER the call brings an exact match: not visible at the call
namespace a { int f(long) { return 21; } }
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
using a::f;
int main() { return h(); }
