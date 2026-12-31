int f(int a, int b = 30);
int same(int a, int b = 5);
static int own(int x = 8) { return x; }
int there() { return f(5) + same(2) + own(); }
int f(int a, int b) { return a + b; }
int same(int a, int b) { return a + b; }
