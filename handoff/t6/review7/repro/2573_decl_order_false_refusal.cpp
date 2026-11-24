// declaration order: f(unsigned) not visible at the call
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
int f(unsigned) { return 11; }
int main() { return h(); }
