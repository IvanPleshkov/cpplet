// lambda parameter used as argument, init-capture of a long
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long y = 1; auto l = [y = 1](int) { return f(y); }; return l(0); }
