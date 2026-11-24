// member function: overload declared after - class scope is complete-class context so BOTH visible -> g++ ambiguous
struct A { int m() { long x = 1; return g(x); } int g(int) { return 10; } int g(unsigned) { return 11; } };
int main() { return A().m(); }
