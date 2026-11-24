// const object: only the const overload viable
struct A { int g(int) const & { return 10; } int g(double) && { return 11; } };
int main() { const A a{}; long x = 1; return a.g(x); }
