#include <sizes.h>
int main() { return sizeof(long) + 10 * sizeof(void*) + (int)lib_size(); }
