template <auto V> int nt() { static int c = 0; return ++c; }
template <auto V> constexpr bool is_f() { return false; }
int main() {
  if (nt<1.0f>() != 1) return 50;
  if (nt<1.0>() != 1) return 51;   // double 1.0: a different template argument
  if (nt<1.0f32>() != 1) return 52;
  if (nt<1.0f64>() != 1) return 53;
  if (nt<1>() != 1) return 54;
  return 42;
}
