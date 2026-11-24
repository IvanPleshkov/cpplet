// r2 with double: f(double) declared after
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
int f(double) { return 11; }
int main() { return h(); }
