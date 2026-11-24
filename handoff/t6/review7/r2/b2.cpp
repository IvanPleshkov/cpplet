int f(long) { return 10; }
int f(bool) { return 11; }
int main() { int x = 1; return f(x * 2); }
