// static member function: not seen as overloaded against member
struct A { static int g(int) { return 10; } int g(unsigned) const { return 11; } };
int main() { A a; long x = 1; (void)x; return 0; }
