// hidden friend (no ADL for arithmetic args): not a candidate
struct A { friend int f(unsigned) { return 11; } };
int f(int) { return 10; }
int main() { long x = 1; return f(x); }
