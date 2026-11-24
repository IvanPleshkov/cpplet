// x declared later in the same class scope (complete-class context: member is fine)
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
struct S { int m() { return f(x); } int x = 1; };
int main() { return S().m(); }
