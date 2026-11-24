// static data member later in class
int f(int) { return 10; }
int f(long) { return 11; }
struct S { static int m() { return f(x); } static constexpr long x = 1; };
int main() { return S::m(); }
