// requires-clause on a member of a class template (template excluded) - plain non-template via constexpr if
struct A { int g(int) { return 10; } int g(unsigned) = delete; };
int main() { A a; int x = 1; return a.g(x); }
