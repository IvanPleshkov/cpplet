// default argument: lookup at the declaration
long x = 1;
int f(int) { return 10; }
int g(int a = f(x)) { return a; }
int f(unsigned) { return 11; }
int main() { return g(); }
