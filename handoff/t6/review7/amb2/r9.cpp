// later declaration in the SAME namespace reached via using-declaration
namespace n { int f(int) { return 10; } }
using n::f;
int h() { long x = 1; return f(x); }
namespace n { int f(unsigned) { return 11; } }
int main() { return h(); }
