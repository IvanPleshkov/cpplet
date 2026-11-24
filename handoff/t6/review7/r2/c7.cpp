// member variable declared later, ambiguous set: must reject
int f(int) { return 10; }
int f(unsigned) { return 11; }
struct S { int m() { return f(x); } long x = 1; };
int main() { return S().m(); }
