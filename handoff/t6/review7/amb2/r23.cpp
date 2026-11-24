// overloads in different scopes: inner namespace declaration hides outer
int f(unsigned) { return 11; }
namespace n { int f(int) { return 10; } int h() { long x = 1; return f(x); } }
int main() { return n::h(); }
