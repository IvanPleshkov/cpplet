// lambda parameter shadows an outer long
int f(int) { return 10; }
int f(double) { return 11; }
int main() { long y = 1; auto l = [](double y) { return f(y); }; return l(2.0); }
