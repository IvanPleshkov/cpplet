// function parameter of enclosing function shadows global long
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
int h(int x) { return f(x); }
int main() { return h(1); }
