// default argument with both visible -> ambiguous
long x = 1;
int f(int) { return 10; }
int f(unsigned) { return 11; }
int g(int a = f(x)) { return a; }
int main() { return g(); }
