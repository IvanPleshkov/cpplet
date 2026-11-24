struct B { operator int() const { return 1; } };
int f(long) { return 10; }
int f(B) { return 11; }
int main() { int x = 1; return f(x); }
