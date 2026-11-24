// ref-qualifier: only g(unsigned)& viable on an lvalue
struct A { int g(int) && { return 10; } int g(unsigned) & { return 11; } };
int main() { A a; long x = 1; return a.g(x); }
