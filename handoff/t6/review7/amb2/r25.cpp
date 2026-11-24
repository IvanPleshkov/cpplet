// x is a function parameter, arg in default argument? no: x declared in lambda body later
int f(int) { return 10; }
int f(unsigned) { return 11; }
int x = 1;
int main() { auto l = [] { int r = f(x); long x = 3; return r + (int)x - 3; }; return l(); }
