// same through obj.
struct S { int m(); int g(int) { return 10; } };
struct T { int m() { long x = 1; return t.g(x); } struct U { int g(int) { return 10; } int g(long) { return 11; } } t; };
int main() { return T().m(); }
