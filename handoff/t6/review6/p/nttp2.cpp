template <auto V> auto get() { return V; }
template <auto V> int nt() { static int c = 0; return ++c; }
int main() {
  if (nt<1.0L>() != 1) return 50;
  if (nt<1.0L + 0x1p-60L>() != 1) return 51;        // different value
  if (get<1.0L + 0x1p-60L>() != 1.0L + 0x1p-60L) return 52;
  if (nt<1.0f128>() != 1) return 53;
  if (nt<1.0f128 + 0x1p-100f128>() != 1) return 54;
  if (get<1.0f128 + 0x1p-100f128>() != 1.0f128 + 0x1p-100f128) return 55;
  return 42;
}
