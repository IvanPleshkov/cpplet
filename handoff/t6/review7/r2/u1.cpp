// using-declaration AFTER the call; a::f(unsigned) declared before the call but not in scope yet
namespace a { int f(int) { return 20; } int f(unsigned) { return 21; } }
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
using a::f;
int main() { return h(); }
