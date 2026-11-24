#include <cstddef>
int f(void*) { return 10; }
int f(long) { return 11; }
int main() { return f(nullptr); }
