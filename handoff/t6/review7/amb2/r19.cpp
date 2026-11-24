// local class member function, global long x, local class member int x
int f(int) { return 10; }
int f(unsigned) { return 11; }
long x = 1;
int main() { struct L { int x = 1; int m() { return f(x); } }; return L().m(); }
