// block-scope using-declaration after the call in the same block
namespace a { int f(unsigned) { return 21; } }
int f(int) { return 10; }
int main() { long x = 1; int r = f(x); using a::f; return r; }
