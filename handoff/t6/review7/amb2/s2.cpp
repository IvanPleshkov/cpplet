int f(int, int = 0) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; return f(x, 1); }
