// using-directive AFTER the call
namespace a { int f(unsigned) { return 21; } }
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
using namespace a;
int main() { return h(); }
