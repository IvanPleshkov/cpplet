// volatile-qualified member vs not on a volatile object
struct A { int g(int) volatile { return 10; } int g(unsigned) { return 11; } };
int main() { volatile A a; long x = 1; return a.g(x); }
