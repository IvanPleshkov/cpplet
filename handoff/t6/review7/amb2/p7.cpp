struct A { int g(long) volatile { return 10; } int g(long long) { return 11; } };
int main() { volatile A a; int x = 1; return a.g(x); }
