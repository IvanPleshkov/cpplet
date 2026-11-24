#include <cstddef>
#include <cstring>
struct A { virtual int f() { return 7; } int g() { return 9; } };
int main() {
    int (A::*p)() = nullptr;
    std::ptrdiff_t w[2] = {1, 0};   // ARM form: a NON-virtual pointer whose code address is 1 (adj even)
    std::memcpy(&p, w, sizeof w);
    A a;
    return (a.*p)();   // UB: no function at address 1; must trap, never call A::f
}
