// member call: rvalue object picks g(int)&& only
struct A { int g(int) & { return 10; } int g(unsigned) && { return 11; } };
int main() { long x = 1; return A().g(x); }
