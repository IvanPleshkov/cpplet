// only later declarations, none before (cpplet KeepAll extension): g++ rejects (undeclared)
int main() { long x = 1; return f(x); }
int f(int) { return 10; }
int f(unsigned) { return 11; }
