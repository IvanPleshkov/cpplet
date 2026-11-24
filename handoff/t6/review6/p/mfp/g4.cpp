#include "base.h"
struct N { int f() { return 7; } };
int main() { N v; return (v.*forge<int (N::*)()>(0, 1))(); }
