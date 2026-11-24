// same, via unqualified member call
struct S { int m() { long x = 1; return g(x); } int g(int) { return 10; } int g(unsigned) { return 11; } };
int main() { return S().m(); }
