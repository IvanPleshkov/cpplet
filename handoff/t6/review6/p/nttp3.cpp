template <auto V> int nt() { static int c = 0; return ++c; }
int main() {
  if (nt<1.0L>() != 1) return 50;
  if (nt<1.0f128>() != 1) return 51;
  if (nt<1.0>() != 1) return 52;
  if (nt<1.0f16>() != 1) return 53;
  if (nt<1.0bf16>() != 1) return 54;
  if (nt<1.0f>() != 1) return 55;
  return 42;
}
