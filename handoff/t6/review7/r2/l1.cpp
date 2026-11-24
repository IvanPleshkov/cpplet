// lambda body, overload declared after the lambda
int f(int) { return 10; }
auto l = [] { long x = 1; return f(x); };
int f(unsigned) { return 11; }
int main() { return l(); }
