// variable named by a member of an anonymous union at namespace scope
int f(int) { return 10; }
int f(unsigned) { return 11; }
static union { int x; long y; };
int main() { x = 1; return f(x); }
