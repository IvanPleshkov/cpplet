// class member variable named x vs global long x, inside member function
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
struct S { int x = 1; int m() { return f(x); } };
int main() { S s; return s.m(); }
