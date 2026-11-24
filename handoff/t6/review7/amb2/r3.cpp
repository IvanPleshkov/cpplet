// block-scope declaration hides the namespace overloads
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { int f(int); long x = 1; return f(x); }
