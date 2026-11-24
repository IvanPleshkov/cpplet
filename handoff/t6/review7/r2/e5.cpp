// later global var shadowing nothing: earlier global int named
int f(int) { return 10; }
int f(unsigned) { return 11; }
namespace n { int x = 1; int h() { return f(x); } long x2; }
int main() { return n::h(); }
