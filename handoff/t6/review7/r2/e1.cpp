// local extern declaration hides outer overloads
int f(int) { return 10; }
int f(unsigned) { return 11; }
int main() { extern int f(int); long x = 1; return f(x); }
