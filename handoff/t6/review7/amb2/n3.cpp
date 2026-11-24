// function declared in a later namespace block, never visible at the call
namespace n { int f(int) { return 10; } int h() { long x = 1; return f(x); } }
namespace n { int f(unsigned) { return 11; } }
int main() { return n::h(); }
