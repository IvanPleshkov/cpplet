// inline member body calls a namespace function; namespace overload declared after the class
int f(int) { return 10; }
struct S { int m() { long x = 1; return f(x); } };
int f(unsigned) { return 11; }
int main() { return S().m(); }
