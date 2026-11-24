// generic lambda: call resolved at instantiation, but f is non-dependent
int f(int) { return 10; }
auto l = [](auto) { long x = 1; return f(x); };
int f(unsigned) { return 11; }
int main() { return l(0); }
