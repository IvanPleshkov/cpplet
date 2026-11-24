// init-capture shadows an outer long
int f(int) { return 10; }
int f(double) { return 11; }
int main() { long y = 1; auto l = [y = 1.0] { return f(y); }; return l(); }
