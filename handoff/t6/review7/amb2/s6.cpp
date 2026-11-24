int f(const int&) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; return f((int)x); }
