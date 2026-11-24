// friend redeclared at namespace scope AFTER the call
struct A { friend int f(unsigned) { return 11; } };
int f(int) { return 10; }
int h() { long x = 1; return f(x); }
int f(unsigned);
int main() { return h(); }
