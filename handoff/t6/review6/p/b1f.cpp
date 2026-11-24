struct E { operator float() const { return 1; } operator _Float32() const { return 2; }
           operator _Float64() const { return 3; } operator double() const { return 4; }
           operator _Float128() const { return 5; } operator long double() const { return 6; } };
struct F { operator _Float16() const { return 7; } operator __bf16() const { return 8; } };
template <class T> T conv(const E& e) { return e.operator T(); }
int main() {
  E e;
  float a = e; _Float32 b = e; _Float64 c = e; double d = e; _Float128 q = e; long double l = e;
  if (a != 1 || b != 2 || c != 3 || d != 4 || q != 5 || l != 6) return 50;
  if (e.operator _Float32() != 2 || e.operator float() != 1) return 51;
  if (conv<_Float64>(e) != 3 || conv<double>(e) != 4) return 52;
  if ((_Float32)e != 2 || static_cast<double>(e) != 4) return 53;
  F f; _Float16 h = f; __bf16 g = f;
  if (h != 7 || g != 8) return 54;
  return 42;
}
