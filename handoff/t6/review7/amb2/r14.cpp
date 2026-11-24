// if-init variable shadowing
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; if (int x = 3; x) return f(x); return 0; }
