// overloads forward-declared before the call, defined after
int f(int);
int f(long);
int main() { int x = 1; return f(x); }
int f(int) { return 10; }
int f(long) { return 11; }
