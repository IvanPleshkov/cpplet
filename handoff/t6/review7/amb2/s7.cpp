int f(int*) { return 10; }
int f(bool) { return 11; }
int main() { int x = 0; return f(&x); }
