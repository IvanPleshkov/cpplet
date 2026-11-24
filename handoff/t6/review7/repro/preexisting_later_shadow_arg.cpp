// the argument names the global int; the block's later long is not yet declared
int f(int) { return 10; }
int f(unsigned) { return 11; }
int x = 1;
int main() { int r = f(x); long x = 2; return r + (int)x - 2; }
