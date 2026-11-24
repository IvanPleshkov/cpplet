// enum-typed variable named like... enum underlying fixed
int f(int) { return 10; }
int f(unsigned) { return 11; }
enum E : long { e1 = 1 };
int main() { E x = e1; return f(x); }
