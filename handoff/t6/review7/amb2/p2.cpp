// pre-existing shape of r2: equal same-sign conversions, second overload declared after the call
int f(long) { return 10; }
int h() { int x = 1; return f(x); }
int f(long long) { return 11; }
int main() { return h(); }
