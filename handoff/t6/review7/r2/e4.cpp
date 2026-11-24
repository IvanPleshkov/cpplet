// local variable x declared later in the SAME block, outer x is long; ambiguous set -> outer x long -> ambiguous
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
int main() { int r = f(x); int x = 2; return r + x; }
