// block-scope declaration in an inner block hides; outer call ambiguous? no: outer call has f(int)/f(unsigned) -> ambiguous
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; { int f(unsigned); return f(x); } }
