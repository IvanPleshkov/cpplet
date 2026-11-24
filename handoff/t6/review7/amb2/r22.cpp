// friend defined in class, found only by ADL -> not in ordinary set
struct A { friend int f(A, unsigned) { return 11; } };
int f(A, int) { return 10; }
int main() { long x = 1; return 0; }
