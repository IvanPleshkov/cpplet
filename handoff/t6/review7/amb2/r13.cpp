// for-range variable shadows outer long
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { long x = 1; int a[1] = {1}; int r = 0; for (int x : a) r = f(x); return r; }
