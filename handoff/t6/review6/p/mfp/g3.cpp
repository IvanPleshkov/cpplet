#include "base.h"
struct V { virtual ~V() {} virtual int f() { return 7; } };
int main() { V v; return (v.*forge<int (V::*)()>(0, 1))(); }
