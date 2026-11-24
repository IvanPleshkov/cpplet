// complete-class context: later member overload is the exact match -> valid, 11
struct S { int m() { long x = 1; return g(x); } int g(int) { return 10; } int g(long) { return 11; } };
int main() { return S().m(); }
