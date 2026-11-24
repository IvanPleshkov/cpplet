int f(float) { return 10; }
int f(double) { return 11; }
int f(long double) { return 12; }
int main() { float x = 1; int i = 1; return f(x) + f(i) * 0; }
