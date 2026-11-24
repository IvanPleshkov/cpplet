// complete-class context: member overload declared after the inline body -> both visible -> ambiguous
struct S { int m() { long x = 1; return this->g(x); } int g(int) { return 10; } int g(unsigned) { return 11; } };
int main() { return S().m(); }
