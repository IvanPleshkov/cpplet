// friend declared in class, then redeclared at namespace scope BEFORE the call: visible
struct A { friend int f(unsigned); };
int f(unsigned) { return 11; }
int f(int) { return 10; }
int main() { unsigned short x = 1; return f(x); }
