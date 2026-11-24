// using-directive before, overload added to a after the call
namespace a { int f(int) { return 10; } }
using namespace a;
int h() { long x = 1; return f(x); }
namespace a { int f(unsigned) { return 11; } }
int main() { return h(); }
