// local extern declaration hides, then a NEW outer overload after main
int f(int) { return 10; }
int main() { int f(int); long x = 1; return f(x); }
int f(unsigned) { return 11; }
