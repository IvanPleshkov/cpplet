// ::f(x) global-qualified
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; return ::f(x); }
