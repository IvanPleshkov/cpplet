// using-declaration only brings declarations visible at ITS point
namespace a { int f(int) { return 10; } }
using a::f;
int h() { long x = 1; return f(x); }
namespace a { int f(unsigned) { return 11; } }
int main() { return h(); }
