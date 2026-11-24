// forward-declared ambiguous: must reject
int f(int);
int f(unsigned);
int main() { long x = 1; return f(x); }
int f(int) { return 10; }
int f(unsigned) { return 11; }
