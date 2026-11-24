// using-directive: names appear in nearest enclosing ns; two from different ns; arg exact for one
namespace a { int f(int) { return 10; } }
namespace b { int f(unsigned) { return 11; } }
using namespace a;
int h() { long x = 1; using b::f; return f(x); }
int main() { return h(); }
