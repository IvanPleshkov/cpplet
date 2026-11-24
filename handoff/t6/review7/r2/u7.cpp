// using-declaration in a namespace: ambiguous (both visible) -> must be rejected
namespace a { int f(int) { return 10; } int f(unsigned) { return 11; } }
namespace b { using a::f; int h() { long x = 1; return f(x); } }
int main() { return b::h(); }
