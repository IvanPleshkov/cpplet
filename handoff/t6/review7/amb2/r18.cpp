// later block-scope extern decl
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; { int x = 2; return f(x); } }
