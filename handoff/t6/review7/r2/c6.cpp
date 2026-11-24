// inline member body: member variable declared after body used as arg (complete-class)
int f(int) { return 10; }
int f(long) { return 11; }
struct S { int m() { return f(x); } long x = 1; };
int main() { return S().m(); }
