// using-declaration brings a later-redeclared? a::f(unsigned) declared after using but before call: NOT visible via using
namespace a { int f(int) { return 10; } }
using a::f;
namespace a { int f(unsigned) { return 11; } }
int main() { long x = 1; return f(x); }
