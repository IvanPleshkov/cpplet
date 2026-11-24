#include "base.h"
int main() {
  PA a = forge<PA>((std::ptrdiff_t)0x8000000000000000ull, 0);
  PA b = forge<PA>((std::ptrdiff_t)0x8000000000000010ull, 0);
  PA c = forge<PA>((std::ptrdiff_t)0x4000000000000000ull, 0);
  bool e1 = a == b; bool e2 = a == c;
  if (e1) return 50;
  if (e2) return 51;
  return 42;
}
